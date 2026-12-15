/* Copyright 2026 Litz Lab
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "bp/bimodal.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bp/cbp_to_scarab.h"

extern "C" {
#include "globals/assert.h"
#include "globals/utils.h"

#include "bp/bp.param.h"
#include "core.param.h"

#include "statistics.h"
}

#define PHT_INIT_VALUE (0x1 << (PHT_CTR_BITS - 1)) /* weakly taken */
#define DEBUG(proc_id, args...) _DEBUG(proc_id, DEBUG_BP_DIR, ##args)

namespace {

struct Bimodal_State {
  std::vector<uns8> pht;
  std::vector<Addr> owner;  // PC that last trained each entry (0 = never trained); stats only
};

std::vector<Bimodal_State> bimodal_state_all_cores;

// L0_HIST_BITS: the L0_HIST_PC_FILE PCs predict from an unbounded table of 3-bit counters indexed by PC and history.
struct Hist_Key {
  Addr pc;
  uns64 hist[2];
  bool operator==(const Hist_Key& o) const { return pc == o.pc && hist[0] == o.hist[0] && hist[1] == o.hist[1]; }
};
struct Hist_Key_Hash {
  size_t operator()(const Hist_Key& k) const {
    return std::hash<uns64>()(k.pc ^ (k.hist[0] * 0x9E3779B97F4A7C15ull) ^ (k.hist[1] * 0xC2B2AE3D27D4EB4Full));
  }
};
std::vector<std::unordered_map<Hist_Key, uns8, Hist_Key_Hash>> hist_tables;

// Null when op's PC does not use the history table.
const Hist_Key* hist_key(const Op* op, Bp_Pred_Level pred_level, Hist_Key* key) {
  static const std::unordered_set<Addr> pcs = [] {
    std::unordered_set<Addr> set;
    if (L0_HIST_BITS) {
      ASSERTM(0, L0_HIST_PC_FILE && L0_HIST_BITS <= 128, "l0_hist_bits needs l0_hist_pc_file and at most 128 bits\n");
      const std::string wl = std::filesystem::current_path().parent_path().filename();
      std::ifstream f(L0_HIST_PC_FILE);
      ASSERTM(0, f.good(), "cannot open l0_hist_pc_file %s\n", L0_HIST_PC_FILE);
      for (std::string w, s; f >> w >> s;)
        if (w == wl)
          set.insert(std::stoull(s, nullptr, 16));
      printf("l0_hist_pc_file: %zu PCs for %s\n", set.size(), wl.c_str());
    }
    return set;
  }();
  if (pred_level != BP_PRED_L0 || !pcs.count(op->inst->instruction_addr))
    return nullptr;
  const uns64* h = op->pred->recovery_info.pred_long_hist;
  key->pc = op->inst->instruction_addr;
  key->hist[0] = L0_HIST_BITS >= 64 ? h[0] : h[0] & N_BIT_MASK(L0_HIST_BITS);
  key->hist[1] = L0_HIST_BITS <= 64 ? 0 : L0_HIST_BITS == 128 ? h[1] : h[1] & N_BIT_MASK(L0_HIST_BITS - 64);
  return key;
}

inline uns32 get_pht_index(const Addr addr) {
  return (addr ^ (addr >> 2)) & (BIMODAL_ENTRIES - 1);
}

inline void update_pht_entry(std::vector<uns8>& pht, const uns32 pht_index, const Flag dir) {
  const uns8 pht_entry = pht[pht_index];
  if (dir) {
    pht[pht_index] = SAT_INC(pht_entry, N_BIT_MASK(PHT_CTR_BITS));
  } else {
    pht[pht_index] = SAT_DEC(pht_entry, 0);
  }
}

}  // namespace

void bp_bimodal_timestamp(Op* op) {
  (void)op;
}

void bp_bimodal_recover(Recovery_Info* info) {
  (void)info;
}

void bp_bimodal_spec_update(Op* op, Bp_Pred_Level pred_level) {
  (void)op;
  (void)pred_level;
}

void bp_bimodal_retire(Op* op) {
  (void)op;
}

uns8 bp_bimodal_full(Bp_Data* bp_data) {
  return 0;
}

void bp_bimodal_init() {
  ASSERTM(0, is_power_of_2(BIMODAL_ENTRIES), "BIMODAL_ENTRIES must be power-of-two\n");
  bimodal_state_all_cores.resize(NUM_CORES);
  for (auto& bimodal_state : bimodal_state_all_cores) {
    bimodal_state.pht.resize(BIMODAL_ENTRIES, PHT_INIT_VALUE);
    bimodal_state.owner.resize(BIMODAL_ENTRIES, 0);
  }
  hist_tables.resize(NUM_CORES);
}

uns8 bp_bimodal_pred(Op* op, Bp_Pred_Level pred_level) {
  const uns proc_id = op->proc_id;
  const auto& bimodal_state = bimodal_state_all_cores.at(proc_id);

  const Addr addr = op->inst->instruction_addr;
  const uns32 pht_index = get_pht_index(addr);
  const uns8 pht_entry = bimodal_state.pht[pht_index];
  uns8 pred = pht_entry >> (PHT_CTR_BITS - 1) & 0x1;

  Hist_Key key;
  if (hist_key(op, pred_level, &key)) {
    const auto& table = hist_tables.at(proc_id);
    const auto it = table.find(key);
    if (it != table.end())
      pred = it->second >> 2;
    if (!op->off_path)
      STAT_EVENT(proc_id, (it == table.end() ? L0_HIST_PRED_COLD_CORRECT : L0_HIST_PRED_CORRECT) +
                              (pred != op->oracle_info.dir));
  }

  if (pred_level == BP_PRED_L0 && !op->off_path) {
    const Addr owner = bimodal_state.owner[pht_index];
    const Stat_Enum base = owner == 0      ? L0_BIMODAL_PRED_COLD_CORRECT
                           : owner == addr ? L0_BIMODAL_PRED_HIT_CORRECT
                                           : L0_BIMODAL_PRED_ALIAS_CORRECT;
    STAT_EVENT(proc_id, base + (pred != op->oracle_info.dir));
  }

  DEBUG(proc_id, "Predicting with bimodal for op_num:%s index:%u\n", unsstr64(op->op_num), pht_index);
  DEBUG(proc_id, "Predicting addr:%s pht:%u pred:%u dir:%u\n", hexstr64s(addr), pht_index, pred, op->oracle_info.dir);

  return pred;
}

void bp_bimodal_update(Op* op, Bp_Pred_Level pred_level) {
  if (op->uop->cf_type != CF_CBR && op->uop->cf_type != CF_REP) {
    // If op is not a conditional branch/REP, we do not interact with bimodal.
    return;
  }

  // Train at resolve stage only.
  if (op->off_path) {
    return;
  }

  const uns proc_id = op->proc_id;
  auto& bimodal_state = bimodal_state_all_cores.at(proc_id);
  const Addr addr = op->inst->instruction_addr;
  const uns32 pht_index = get_pht_index(addr);

  DEBUG(proc_id, "Writing bimodal PHT for op_num:%s index:%u dir:%u\n", unsstr64(op->op_num), pht_index,
        op->oracle_info.dir);

  update_pht_entry(bimodal_state.pht, pht_index, op->oracle_info.dir);
  if (pred_level == BP_PRED_L0) {
    const Addr owner = bimodal_state.owner[pht_index];
    STAT_EVENT(proc_id, owner == 0      ? L0_BIMODAL_TRAIN_COLD
                        : owner == addr ? L0_BIMODAL_TRAIN_HIT
                                        : L0_BIMODAL_TRAIN_STEAL);
  }
  bimodal_state.owner[pht_index] = addr;

  Hist_Key key;
  if (hist_key(op, pred_level, &key)) {
    auto [it, inserted] = hist_tables.at(proc_id).try_emplace(key, 4);  // 3-bit counter, weakly taken
    if (inserted)
      STAT_EVENT(proc_id, L0_HIST_ENTRIES);
    it->second = op->oracle_info.dir ? SAT_INC(it->second, 7) : SAT_DEC(it->second, 0);
  }

  DEBUG(proc_id, "Updating addr:%s pht:%u ent:%u dir:%u\n", hexstr64s(addr), pht_index, bimodal_state.pht[pht_index],
        op->oracle_info.dir);
}
