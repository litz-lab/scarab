/* Copyright 2024 Litz Lab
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
/***************************************************************************************
 * File         : ft.cc
 * Author       : Mingsheng Xu, Yuanpeng Liao
 * Date         :
 * Description  : Fetch Target (FT) class implementation
 ***************************************************************************************/

#include "ft.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <unordered_set>

#include "globals/assert.h"
#include "globals/utils.h"

#include "bp/bp.param.h"
#include "core.param.h"
#include "memory/memory.param.h"

extern "C" {
#include "bp/bp_targ_mech.h"
#include "frontend/frontend.h"

#include "thread.h"
}
#include "frontend/frontend_intf.h"
#include "frontend/pt_memtrace/trace_fe.h"
#include "isa/isa_macros.h"

#include "decoupled_frontend.h"
#include "icache_stage.h"
#include "op_pool.h"
#include "uop_cache.h"

#define DEBUG(proc_id, args...) _DEBUG(proc_id, DEBUG_DECOUPLED_FE, ##args)

uint64_t FT_id_counter = 0;

// L0_PERFECT / L0_PERFECT_PC_FILE: treat L0 as agreeing with main. The file holds "<workload> <hex pc>" lines;
// the workload is the run directory's parent (sci runs in <workload>/<simpoint>).
static bool l0_perfect_pc(Addr pc, uint64_t ftq_fts, uint64_t unstarted, uns since_flush) {
  static const std::unordered_set<Addr> pcs = [] {
    std::unordered_set<Addr> set;
    if (L0_PERFECT_PC_FILE) {
      const std::string wl = std::filesystem::current_path().parent_path().filename();
      std::ifstream f(L0_PERFECT_PC_FILE);
      ASSERTM(0, f.good(), "cannot open l0_perfect_pc_file %s\n", L0_PERFECT_PC_FILE);
      for (std::string w, s; f >> w >> s;)
        if (w == wl)
          set.insert(std::stoull(s, nullptr, 16));
      printf("l0_perfect_pc_file: %zu PCs for %s\n", set.size(), wl.c_str());
    }
    return set;
  }();
  const bool gate = (L0_PERFECT_FTQ_MAX >= 0 && ftq_fts <= (uint64_t)L0_PERFECT_FTQ_MAX) ||
                    (L0_PERFECT_FTQ_UNSTARTED_MAX >= 0 && unstarted <= (uint64_t)L0_PERFECT_FTQ_UNSTARTED_MAX) ||
                    (L0_PERFECT_SINCE_FLUSH_MAX >= 0 && since_flush <= (uns)L0_PERFECT_SINCE_FLUSH_MAX);
  if (L0_PERFECT_AND)
    return gate && pcs.count(pc);
  return L0_PERFECT || gate || pcs.count(pc);
}

static inline const Bp_Pred_Info* ft_active_or_main_bp_pred_info(const Op* op) {
  return op->bp_pred_info ? op->bp_pred_info : &op->pred->bp_pred_main;
}

/* FT member functions */
FT::~FT() {
  release_ops();
}

void FT::release_ops() {
  for (auto ft_op : ops) {
    if (!ft_op->parent_FT_off_path || ft_op->off_path) {
      ft_op->parent_FT = nullptr;
      free_op(ft_op);
    }
    if (ft_op->parent_FT_off_path) {
      ASSERT(proc_id, !ft_op->off_path);
      ASSERT(proc_id, ft_op->parent_FT_off_path == this);
      ft_op->parent_FT_off_path = nullptr;
    }
  }
  ops.clear();
}

FT::FT(uns _proc_id, uns _bp_id) {
  reinit(_proc_id, _bp_id);
}

void FT::reinit(uns _proc_id, uns _bp_id) {
  /* Reset by assigning a default-constructed FT, so every member -- including any added later --
     is reset without this function having to name it. The two things that must survive recycling
     are named explicitly: the ops vector (kept for its capacity; release_ops() already emptied it)
     and the pool link. */
  std::vector<Op*> kept_ops = std::move(ops);
  FT* kept_pool_next = pool_next;

  *this = FT{};

  ops = std::move(kept_ops);
  pool_next = kept_pool_next;
  proc_id = _proc_id;
  bp_id = _bp_id;
  ft_info.dynamic_info.FT_id = FT_id_counter++;
}

static FT* ft_free_list = nullptr;

FT* alloc_ft(uns proc_id, uns bp_id) {
  FT* ft = ft_free_list;
  if (!ft)
    return new FT(proc_id, bp_id);
  ft_free_list = ft->pool_next;
  ft->reinit(proc_id, bp_id);
  return ft;
}

void free_ft(FT* ft) {
  ASSERT(0, ft);
  ASSERT(ft->proc_id, ft->bp_id || !ft->ops.empty());
  ft->release_ops();
  ft->pool_next = ft_free_list;
  ft_free_list = ft;
}

bool FT::can_fetch_op() {
  return op_pos < ops.size();
}

Op* FT::fetch_op() {
  ASSERT(proc_id, can_fetch_op());
  Op* op = ops[op_pos];
  ASSERT(proc_id, op);
  ASSERT(proc_id, op->op_pool_valid);
  ASSERT(proc_id, op->inst);
  op_pos++;

  DEBUG(proc_id, "Fetch op from FT fetch_addr0x:%llx off_path:%i op_num:%llu\n", (Addr)op->inst->instruction_addr,
        op->off_path, op->op_num);
  return op;
}

void FT::add_op(Op* op) {
  ASSERT(proc_id, op);
  ASSERT(proc_id, op->op_pool_valid);
  ASSERT(proc_id, op->inst);
  if (!ops.empty()) {
    ASSERT(proc_id, ops.back());
    ASSERT(proc_id, ops.back()->op_pool_valid);
    ASSERT(proc_id, ops.back()->inst);
    ASSERT(proc_id, ops.back()->unique_num < op->unique_num);
    ASSERT(proc_id, ops.back()->unique_num_per_proc < op->unique_num_per_proc);
    if (op->bom) {
      // assert consecutivity; a REP iteration that repeats is followed by the same instruction
      DEBUG(proc_id, "back addr + size %llx fetch addr %llx\n",
            (Addr)ops.back()->inst->instruction_addr + ops.back()->inst->size, (Addr)op->inst->instruction_addr);
      ASSERT(proc_id, op_rep_repeats(ops.back(), op) ||
                          ops.back()->inst->instruction_addr + ops.back()->inst->size == op->inst->instruction_addr);
    } else {
      // assert all uops of the same inst share the same addr
      ASSERT(proc_id, ops.back()->inst->instruction_addr == op->inst->instruction_addr);
    }
  }
  op->parent_FT = this;
  if (op->bom)
    rep_iters = !ops.empty() && op_rep_repeats(ops.back(), op) ? rep_iters + 1 : 1;

  // Group this uop into its dynamic macro instance: a new instance starts at the bom; the macro's
  // consecutively-added uops all attach to it. Released when its eom uop is freed (see free_op).
  if (op->bom)
    building_dyn_inst = alloc_dyn_inst();
  ASSERT(proc_id, building_dyn_inst);
  dyn_inst_attach(building_dyn_inst, op);

  ops.emplace_back(op);
}

void FT::trim_unread_tail(const std::function<bool(Op*)>& should_remove) {
  ASSERT(proc_id, op_pos <= ops.size());
  ft_info.dynamic_info.ended_by = FT_NOT_ENDED;  // a WPNM_WP_VNOP boundary ended only the flushed path
  while (ops.size() > op_pos) {
    Op* op = ops.back();
    if (!should_remove(op))
      break;
    ops.pop_back();
    op->parent_FT = nullptr;
    op->parent_FT_off_path = nullptr;
    free_op(op);
  }
  // recount the iterations of the REP the last remaining instruction belongs to
  rep_iters = 0;
  for (size_t i = ops.size(); i-- > 0;) {
    if (!ops[i]->bom)
      continue;
    rep_iters++;
    if (i == 0 || !op_rep_repeats(ops[i - 1], ops[i]))
      break;
  }
}

/* remove some pre-built ops after recovery in execution-driven (PIN) mode.
 * in PIN execution-driven mode, after recovery, some ops may have been already saved as
 * recovery FT so we delete those ops and refetch them to rebuild the FT.
 */
void FT::remove_op_after_exec_recover() {
  ASSERT(proc_id, FRONTEND == FE_PIN_EXEC_DRIVEN);
  trim_unread_tail([](Op*) { return true; });
  window_end = 0;  // refetched next cycle
  ASSERT(proc_id,
         get_end_reason() == FT_NOT_ENDED || get_end_reason() == FT_TAKEN_BRANCH || get_end_reason() == FT_REP_LIMIT);
}

FT_Event FT::build(std::function<bool(uns8, uns8)> can_fetch_op_fn, std::function<bool(uns8, uns8, Op*)> fetch_op_fn,
                   bool off_path, bool conf_off_path, std::function<uint64_t()> get_next_op_id_fn, bool collect_stats) {
  FT_Event event = FT_EVENT_NONE;
  do {
    if (FRONTEND != FE_PIN_EXEC_DRIVEN && off_path && !ops.empty() && ext_trace_next_is_vnop(proc_id, bp_id)) {
      ft_info.dynamic_info.ended_by = FT_WP_VNOP_BOUNDARY;  // a WPNM_WP_VNOP op gets an FT of its own
      break;
    }
    if (!can_fetch_op_fn(proc_id, bp_id)) {
      std::cout << "Warning could not fetch inst from frontend" << std::endl;
      free_ft(this);
      return FT_EVENT_BUILD_FAIL;
    }
    Op* op = alloc_op(proc_id);
    fetch_op_fn(proc_id, bp_id, op);
    op_pred_attach(op);
    op->off_path = off_path;
    op->conf_off_path = conf_off_path;
    if (collect_stats)
      collect_op_stats(op);
    op->op_num = get_next_op_id_fn();
    if (op_needs_pred_state(op)) {
      op->pred->bp_pred_main.pred_npc = op->oracle_info.npc;
      op->pred->bp_pred_main.pred = op->oracle_info.dir;  // for prebuilt, pred is same as dir
    }
    add_op(op);
    if (MAP_LOOKAHEAD && bp_id == MAIN_BP && !off_path)
      thread_map_op_lookahead(op);
    if (off_path) {
      bp_predict_btb(g_bp_data, op);
      if (bp_l0_enabled())
        predict_op_ft_event(op, BP_PRED_L0);
      event = predict_op_ft_event(op, BP_PRED_MAIN);
      op_select_bp_pred_info(op, BP_PRED_MAIN);
      bp_btb_post_bp_predict(g_bp_data, op);  // for next BTB access
    }
    if (op->inst->fake_inst == 1) {
      ft_info.dynamic_info.contains_fake_nop = TRUE;
    }
    if ((event == FT_EVENT_MISPREDICT || event == FT_EVENT_FETCH_BARRIER) && off_path) {
      generate_ft_info();
      return event;
    }
    if (collect_stats)
      STAT_EVENT(proc_id, FTQ_FETCHED_INS_ONPATH + off_path);
  } while (get_end_reason() == FT_NOT_ENDED);

  generate_ft_info();

  return event;
}

// will extract ops from 0 to index and form a new FT as off-path FT,
// the original FT have op_pos moved and modify ft_info to truncated version
// returns off_path and original FT
/***************************************************************************************
 * redirect_to_off_path() Cases Documentation
 *
 * This function handles branch misprediction by transitioning to off-path execution.
 * The behavior depends on where the misprediction occurs and the current (off path) FT state.
 *
 *
 * Code Flow:
 * 1. Extract on-path op from current FT at misprediction index as the current (off path) FT
 * 2. Set up recovery FT (either use trailing_ft or build new one)
 * 3. Transition to off-path state and redirect frontend
 * 4. Continue building off-path FT if needed (cases 2)
 *
 * - split_last:      Misprediction occurred at the last operation of the FT
 * - ft_ended:        splitted front part FT was already terminated before misprediction
 * - generate off FT: Need to building/padding the current off-path FT
 * - trailing_ft:     Remaining on-path operations after misprediction point
 *
 *
 * +------+------------+----------+-----------------+----------------------------------+
 * | Case | Split Last | FT Ended | Generate Off FT | Description                      |
 * +------+------------+----------+-----------------+----------------------------------+
 * |  1   |    Yes     |   Yes    |       No        | Mispred branch at end of line    |
 * |      |            |          |                 | - Misprediction at last op       |
 * |      |            |          |                 | - FT already ended               |
 * |      |            |          |                 | - Build New recovery FT          |
 * +------+------------+----------+-----------------+----------------------------------+
 * |  2   |    Yes     |   No     |      Yes        | Last op mispred not-taken        |
 * |      |            |          |                 | - Misprediction at last op       |
 * |      |            |          |                 | - FT not ended (pred not-taken)  |
 * |      |            |          |                 | - Need to pad/continue off-path  |
 * |      |            |          |                 | - Build New recovery FT          |
 * +------+------------+----------+-----------------+----------------------------------+
 * |  3   |    No      |   Yes    |      Yes        | Mispred in middle as taken       |
 * |      |            |          |                 | - Misprediction in middle of FT  |
 * |      |            |          |                 | - FT ends (pred taken branch)    |
 * |      |            |          |                 | - needs new off-path FT          |
 * |      |            |          |                 | - No need to pad off-path        |
 * |      |            |          |                 | - Use trailing_ft for recovery   |
 * +------+------------+----------+-----------------+----------------------------------+
 * |  4   |    No      |   No     |      Yes        | Mispred in middle not taken (btb)|
 * |      |            |          |                 | - btb miss result in mispred     |
 * |      |            |          |                 | - Misprediction in middle of FT  |
 * |      |            |          |                 | - FT not end                     |
 * |      |            |          |                 | - Need to pad off-path           |
 * |      |            |          |                 | - Use trailing_ft for recovery   |
 * +------+------------+----------+-----------------+----------------------------------+
 ***************************************************************************************/

std::pair<FT*, FT*> FT::extract_off_path_ft(uns split_index) {
  uns index_uns = static_cast<uns>(split_index);
  ASSERT(proc_id, index_uns < ops.size() && index_uns >= 0);
  ASSERT(proc_id, get_is_prebuilt());

  // if split at the last op and FT already ended, no need to create new FT, just update end condition
  if (split_index == ops.size() - 1 && get_end_reason() != FT_NOT_ENDED) {
    generate_ft_info();
    return {this, nullptr};
  }
  // Initialize off-path FT that will contain off-path ops after split position
  FT* off_path_ft = alloc_ft(proc_id, bp_id);
  off_path_ft->window_end = window_end;

  bool has_trailing_ops = (index_uns + 1 < ops.size());

  for (uns i = op_pos; i <= split_index; i++) {
    off_path_ft->ops.push_back(ops[i]);
    ops[i]->parent_FT_off_path = off_path_ft;
  }

  ASSERT(proc_id, off_path_ft->ops.size() == index_uns + 1 - op_pos);
  op_pos = index_uns + 1;
  if (has_trailing_ops) {
    // Inline move_over_ft logic
    ASSERT(0, (index_uns + 1 <= ops.size() - 1 && ops.size() - 1 < ops.size() && index_uns + 1 >= 0));

    generate_ft_info();

    ASSERT(proc_id, ft_info.static_info.start && ft_info.static_info.length && ops.size());
    ASSERT(proc_id, ops.size() == (ops.size() - ops.size()) + ops.size());
    ASSERT(proc_id, ft_info.dynamic_info.first_op_off_path == 0);
    ASSERT(proc_id, ft_info.dynamic_info.ended_by != FT_NOT_ENDED);
    ASSERT(proc_id, get_end_reason() != FT_NOT_ENDED);
  } else {
    off_path_ft->is_prebuilt = 1;
    this->is_prebuilt = 0;
  }

  ASSERT(proc_id, this->is_prebuilt || off_path_ft->is_prebuilt);
  ASSERT(proc_id, !(this->is_prebuilt && off_path_ft->is_prebuilt));

  off_path_ft->generate_ft_info();

  return {off_path_ft, this};
}

FT_Event FT::predict_op_ft_event(Op* op, Bp_Pred_Level pred_level) {
  Bp_Pred_Info* bp_pred_info = (pred_level == BP_PRED_L0) ? &op->pred->bp_pred_l0 : &op->pred->bp_pred_main;
  bool trace_mode = false;

  trace_mode |= (FRONTEND == FE_PT || FRONTEND == FE_MEMTRACE);
  if (op->uop->cf_type) {
    ASSERT(proc_id, op->eom);
    bp_predict_op(g_bp_data, op, op->parent_FT->bp_id, 1, op->inst->instruction_addr, pred_level);
    const Addr pc_plus_offset = ADDR_PLUS_OFFSET(op->inst->instruction_addr, op->inst->size);

    DEBUG(proc_id,
          "[DFE%u] Predict CF fetch_addr:%llx true_npc:%llx pred_npc:%llx recover_at_fe:%i btb miss:%i taken:%i "
          "recover_at_decode:%i recover_at_exec:%i, bar_fetch:%i\n",
          bp_id, (Addr)op->inst->instruction_addr, op->oracle_info.npc, bp_pred_info->pred_npc,
          bp_pred_info->recovery_point == RECOVER_AT_FE, btb_pred_miss(op->btb_pred_info), bp_pred_info->pred == TAKEN,
          bp_pred_info->recovery_point == RECOVER_AT_DECODE, bp_pred_info->recovery_point == RECOVER_AT_EXEC,
          op->uop->bar_type & BAR_FETCH);
    if ((op->uop->bar_type & BAR_FETCH) || IS_CALLSYS(op->uop)) {
      bp_pred_info->recovery_point = RECOVER_AT_NONE;
      STAT_EVENT(proc_id, op->off_path ? FTQ_SAW_BAR_FETCH_OFFPATH : FTQ_SAW_BAR_FETCH_ONPATH);
      return FT_EVENT_FETCH_BARRIER;
    }
    if (bp_pred_info->recovery_point != RECOVER_AT_NONE) {
      ASSERT(0,
             !(bp_pred_info->recovery_point == RECOVER_AT_DECODE && bp_pred_info->recovery_point == RECOVER_AT_EXEC));

      if (op->off_path) {
        bp_pred_info->recovery_point = RECOVER_AT_NONE;
      }
      return FT_EVENT_MISPREDICT;
    } else if (trace_mode && op->off_path && bp_pred_info->pred == TAKEN) {
      // in this case, not a misprediction pred is taken so oracle info should be taken
      // and this should be last op in the FT
      // no misprediction, just manually redirect
      if (pc_plus_offset != bp_pred_info->pred_npc)
        ASSERT(proc_id, op->oracle_info.dir == TAKEN || op->oracle_info.dir == DIR_INVALID);
      return FT_EVENT_OFFPATH_TAKEN_REDIRECT;
    }

  } else if (op->uop->bar_type & BAR_FETCH) {
    ASSERT(0, bp_pred_info->recovery_point == RECOVER_AT_NONE);
    return FT_EVENT_FETCH_BARRIER;
  }

  return FT_EVENT_NONE;
}

FT_PredictResult FT::predict_ft() {
  for (size_t idx = op_pos; idx < ops.size(); idx++) {
    Op* op = ops[idx];
    bp_predict_btb(g_bp_data, op);
    FT_Event event = FT_EVENT_NONE;
    if (bp_l0_enabled()) {
      INC_STAT_EVENT(proc_id, DFE_L0_ENABLED_PREDICTIONS, 1);

      const FT_Event l0_event = predict_op_ft_event(op, BP_PRED_L0);
      const uint64_t ftq_fts = bp_id == MAIN_BP ? decoupled_fe_main_ftq_num_fts(proc_id) : UINT64_MAX;
      // FTs the icache has started looking up stay in the FTQ until ft_arbitration pops them.
      const uint64_t lookups = list_get_count(&ic->lookups);
      ASSERT(proc_id, ftq_fts >= lookups);
      const uint64_t unstarted = ftq_fts - lookups;
      const bool cbr_dir_wrong = op->uop->cf_type == CF_CBR && btb_pred_hit_by(op->btb_pred_info, BP_L0_LATENCY) &&
                                 op->pred->bp_pred_l0.pred_orig != op->oracle_info.dir;
      const bool counted = !L0_CBR_DIR_ONLY || cbr_dir_wrong;
      const Flag l0_wrong = op->pred->bp_pred_l0.recovery_point == RECOVER_AT_FE &&
                            !(counted && l0_perfect_pc(op->inst->instruction_addr, ftq_fts, unstarted, decoupled_fe_fts_since_flush(proc_id)));

      const FT_Event main_event = predict_op_ft_event(op, BP_PRED_MAIN);
      const Flag main_wrong = op->pred->bp_pred_main.recovery_point == RECOVER_AT_DECODE ||
                              op->pred->bp_pred_main.recovery_point == RECOVER_AT_EXEC;

      if (l0_wrong && !main_wrong) {
        STAT_EVENT(proc_id, DFE_L0_WRONG_MAIN_CORRECT);
        if (!op->off_path) {
          if (bp_id == MAIN_BP && counted) {
            STAT_EVENT(proc_id, L0_MISP_FTQ_FTS_AT_PRED_0 + MIN2(ftq_fts, (uint64_t)33));
            op->pcprof_recov |= (ftq_fts <= 1 ? 16 : 0) | (ftq_fts == 0 ? 32 : 0) | (ftq_fts <= 2 ? 64 : 0) |
                                (ftq_fts <= 3 ? 128 : 0) | (unstarted == 0 ? 256 : 0) | 512;
            const uns since = decoupled_fe_fts_since_flush(proc_id);
            STAT_EVENT(proc_id, FTS_SINCE_FLUSH_L0_MISP_LE2 + fts_since_flush_bucket(since));
            if (ftq_fts <= 2)
              STAT_EVENT(proc_id, FTS_SINCE_FLUSH_L0_MISP_FTQLE2_LE2 + fts_since_flush_bucket(since));
            op->pcprof_recov |= (since < 8 ? 1024 : 0) | (since < 16 ? 2048 : 0) | (since < 32 ? 4096 : 0) |
                                (since < 16 && ftq_fts <= 2 ? 8192 : 0);
          }
          if (ended_by_exit()) {
            op_select_bp_pred_info(op, BP_PRED_MAIN);
            event = FT_EVENT_NONE;
          } else {
            op_select_bp_pred_info(op, BP_PRED_L0);

            const Counter fetch_cycle = op->pred->bp_pred_main.bp_ready_cycle - BP_MAIN_LATENCY;
            const Flag l0_dir_wrong = op->pred->bp_pred_l0.pred_orig != op->oracle_info.dir;
            uns recovery_latency = l0_dir_wrong ? BP_MAIN_LATENCY : op->pred->bp_pred_main.target_latency;
            // The BTB latency is not the correction time when main's own prediction
            // is: a return takes its target from the return stack, which L0 and main
            // each pop, so L0 can pop a different address than main; and a branch
            // whose target is its fall-through is right under main's not-taken guess
            // while L0's taken guess follows a wrong BTB target. Both showed up only
            // as a BTB latency no later than L0's (or none), so only those wait for main here;
            // every other case keeps its BTB latency and its earlier results.
            if (recovery_latency <= BP_L0_LATENCY || recovery_latency == MAX_UNS) {
              ASSERT(proc_id, op->uop->cf_type == CF_RET || op->uop->cf_type == CF_ICO ||
                                  op->pred->bp_pred_l0.pred_orig != op->pred->bp_pred_main.pred_orig);
              recovery_latency = BP_MAIN_LATENCY;
            }
            ASSERT(proc_id, recovery_latency > BP_L0_LATENCY);
            const Counter recovery_cycle = fetch_cycle + recovery_latency - BP_L0_LATENCY;

            bp_sched_recovery(bp_recovery_info, op, recovery_cycle);
            event = l0_event;
          }
        } else {
          event = main_event;
        }
      } else if (l0_wrong && main_wrong) {
        STAT_EVENT(proc_id, DFE_L0_WRONG_MAIN_WRONG);
        op_select_bp_pred_info(op, BP_PRED_MAIN);
        event = main_event;
      } else if (!l0_wrong && main_wrong) {
        STAT_EVENT(proc_id, DFE_L0_CORRECT_MAIN_WRONG);
        op_select_bp_pred_info(op, BP_PRED_MAIN);
        event = main_event;
      } else {
        STAT_EVENT(proc_id, DFE_L0_CORRECT_MAIN_CORRECT);
        op_select_bp_pred_info(op, BP_PRED_MAIN);
        event = main_event;
      }
    } else {
      event = predict_op_ft_event(op, BP_PRED_MAIN);
      op_select_bp_pred_info(op, BP_PRED_MAIN);
    }
    bp_btb_post_bp_predict(g_bp_data, op);  // for next BTB access
    if (op->uop->cf_type) {
      // Per-CF prediction event: now that main's bp_pred_info is finalized for
      // op (and main's bp_data has just been spec-updated), fire alt-DFE
      // _ON_PREDICTION dispatch. Single-op rollback in trigger_alt_with_rewind
      // works because main's state hasn't advanced past op yet. Off-path
      // predictions (FT::build with off_path=true) intentionally do not fire
      // this; alt _ON_PREDICTION semantics only cover main's on-path/recovery
      // predict_ft pass.
      if (bp_id == MAIN_BP)
        decoupled_fe_on_main_prediction(proc_id, op);
    }

    if (event == FT_EVENT_FETCH_BARRIER) {
      STAT_EVENT(proc_id, op->off_path ? FTQ_SAW_BAR_FETCH_OFFPATH : FTQ_SAW_BAR_FETCH_ONPATH);
    }

    if (event != FT_EVENT_NONE) {
      uint64_t return_idx = (event == FT_EVENT_MISPREDICT) ? (idx) : 0;
      Addr pred_addr = op->bp_pred_info->pred_npc;
      if (!ended_by_exit())
        return {return_idx, event, op, pred_addr};
    }
  }
  return {0, FT_EVENT_NONE, nullptr, 0};
}

FT_Info FT::get_ft_info() const {
  return ft_info;
}

std::vector<Op*>& FT::get_ops() {
  return ops;
}

Op* FT::get_last_op() const {
  return ops.back();
}
Op* FT::get_first_op() const {
  return ops.front();
}

Addr FT::get_start_addr() const {
  return ft_info.static_info.start;
}

bool FT::is_consecutive(const FT& previous_ft) const {
  ASSERT(0, previous_ft.get_last_op());
  Op* last_op = previous_ft.get_last_op();
  if (!last_op)
    return false;
  FT_Ended_By prev_end_type = previous_ft.get_ft_info().dynamic_info.ended_by;
  Addr start_addr = ft_info.static_info.start;
  const Bp_Pred_Info* bp_pred_info = ft_active_or_main_bp_pred_info(last_op);
  Addr pred_npc = bp_pred_info->pred_npc;
  Addr npc = last_op->oracle_info.npc;
  Addr end_addr = (FRONTEND == FE_PIN_EXEC_DRIVEN)
                      ? ADDR_PLUS_OFFSET(last_op->inst->instruction_addr, last_op->inst->size)
                      : last_op->inst->instruction_addr + last_op->inst->size;
  bool matches = false;
  switch (prev_end_type) {
    case FT_TAKEN_BRANCH:
    case FT_REP_LIMIT:
      // Next FT must start at the predicted or actual NPC.
      matches = (pred_npc == start_addr) || (npc == start_addr);
      break;
    case FT_BAR_FETCH:
      // Barrier-fetch allows either fall-through to end_addr or NPC.
      matches = (npc == start_addr) || (end_addr == start_addr);
      break;
    default:
      // Normal fall-through: next start must equal the end of last instruction.
      matches = (end_addr == start_addr);
      break;
  }
  return matches;
}

FT_Ended_By FT::get_end_reason() const {
  if (ft_info.dynamic_info.ended_by == FT_WP_VNOP_BOUNDARY)
    return FT_WP_VNOP_BOUNDARY;
  if (ops.empty()) {
    return FT_NOT_ENDED;
  }

  Op* op = ops.back();  // Get the last op
  ASSERT(proc_id, op);
  ASSERT(proc_id, op->op_pool_valid);
  ASSERT(proc_id, op->inst);
  if (op->eom) {
    const Bp_Pred_Info* bp_pred_info = ft_active_or_main_bp_pred_info(op);
    uns offset = ADDR_PLUS_OFFSET(op->inst->instruction_addr, op->inst->size) -
                 ROUND_DOWN(op->inst->instruction_addr, ICACHE_LINE_SIZE);
    bool end_of_icache_line = offset >= ICACHE_LINE_SIZE;
    bool cf_taken = (op->uop->cf_type && bp_pred_info->pred == TAKEN);
    bool bar_fetch = IS_CALLSYS(op->uop) || op->uop->bar_type & BAR_FETCH;
    // a REP iteration that repeats is followed by the same instruction, so the FT continues up to a bound
    bool rep_repeats = op->uop->cf_type == CF_REP && bp_pred_info->pred_npc == op->inst->instruction_addr;

    if (op->exit) {
      return FT_APP_EXIT;
    } else if (op->inst->fake_inst_reason == WPNM_WP_VNOP) {
      return FT_WP_VNOP_BOUNDARY;
    } else if (bar_fetch) {
      return FT_BAR_FETCH;
    } else if (rep_repeats) {
      return rep_iters < FE_FTQ_REP_MAX_ITERS ? FT_NOT_ENDED : FT_REP_LIMIT;
    } else if (cf_taken) {
      return FT_TAKEN_BRANCH;
    } else if (end_of_icache_line) {
      return FT_ICACHE_LINE_BOUNDARY;
    } else if (window_end && ADDR_PLUS_OFFSET(op->inst->instruction_addr, op->inst->size) >= window_end) {
      return FT_PRED_WINDOW;
    }
  }

  return FT_NOT_ENDED;
}

void FT::generate_ft_info() {
  // first op to be read at op_pos
  auto op = ops[op_pos];
  ASSERT(proc_id, op);
  ASSERT(proc_id, op->op_pool_valid);
  ASSERT(proc_id, op->inst);
  ASSERT(proc_id, get_last_op());
  ASSERT(proc_id, get_last_op()->op_pool_valid);
  ASSERT(proc_id, get_last_op()->inst);
  ASSERT(proc_id, op->bom && get_last_op()->eom);

  ft_info.static_info.start = op->inst->instruction_addr;
  ft_info.dynamic_info.first_op_off_path = op->off_path;
  ft_info.dynamic_info.ended_by = get_end_reason();
  ft_info.static_info.n_uops = ops.size() - op_pos;
  ft_info.static_info.length = ops.back()->inst->instruction_addr + ops.back()->inst->size - ft_info.static_info.start;
  ft_info.dynamic_info.contains_rep_repeat = FALSE;
  for (size_t i = op_pos + 1; i < ops.size(); i++)
    ft_info.dynamic_info.contains_rep_repeat |= op_rep_repeats(ops[i - 1], ops[i]);
  ASSERT(proc_id, ft_info.static_info.start && ft_info.static_info.length && ft_info.static_info.n_uops);
  STAT_EVENT(proc_id, POWER_BTB_READ);
  // the frontend does not know where the branches are, so every FT reads all BTB banks
  for (uns ii = 0; BTB_L0_PRESENT && ii < BTB_L0_BANKS; ii++)
    STAT_EVENT(proc_id, BTB_L0_PRED_BANK_0 + ii);
  for (uns ii = 0; BTB_L1_PRESENT && ii < BTB_L1_BANKS; ii++)
    STAT_EVENT(proc_id, BTB_L1_PRED_BANK_0 + ii);
  for (uns ii = 0; ii < BTB_BANKS; ii++)
    STAT_EVENT(proc_id, BTB_MAIN_PRED_BANK_0 + ii);
}

void FT::clear_recovery_info() {
  for (auto op : ops) {
    op->bp_pred_info->recovery_point = RECOVER_AT_NONE;
  }
}

// generate_uop_cache_data was moved to uop_cache.cc as
// generate_uop_cache_data_from_FT(FT*, std::vector<Uop_Cache_Data>&)
// to keep FT class focused on FT semantics. Implementation lives in
// uop_cache.cc and is declared a friend of FT (see ft.h).

/* FT wrappers */
bool ft_can_fetch_op(FT* ft) {
  return ft->can_fetch_op();
}

Op* ft_fetch_op(FT* ft) {
  return ft->fetch_op();
}

FT_Info ft_get_ft_info(FT* ft) {
  return ft->get_ft_info();
}

Addr ft_last_op_addr(FT* ft) {
  return ft->get_last_op()->inst->instruction_addr;
}

bool ft_is_off_path(FT* ft) {
  return ft->get_ops().back()->off_path;
}

static bool ft_op_recovery_addr_is_consecutive(Op* op, Addr next_start) {
  ASSERT(0, op);

  const Bp_Pred_Info* bp_pred_info = ft_active_or_main_bp_pred_info(op);
  Addr pred_npc = bp_pred_info->pred_npc;
  Addr npc = op->oracle_info.npc;
  Addr end_addr = (FRONTEND == FE_PIN_EXEC_DRIVEN) ? ADDR_PLUS_OFFSET(op->inst->instruction_addr, op->inst->size)
                                                   : op->inst->instruction_addr + op->inst->size;

  return (pred_npc == next_start) || (npc == next_start) || (end_addr == next_start);
}

bool ft_recovery_addr_is_consecutive(FT* ft, Addr next_start) {
  ASSERT(0, ft);
  return ft_op_recovery_addr_is_consecutive(ft->get_last_op(), next_start);
}

void assert_ft_after_recovery(uns8 proc_id, Op* op, Addr recovery_fetch_addr) {
  ASSERT(proc_id, op);
  ASSERT(proc_id, op->parent_FT);
  const bool consecutive = ft_op_recovery_addr_is_consecutive(op, recovery_fetch_addr);
  ASSERT(proc_id, consecutive);
  ASSERT(proc_id, IS_FLUSHING_OP(op));
  ASSERT(proc_id, op->eom);
}

/* retire and flush, free all ops in a FT when last op is freed */
void ft_free_op(Op* op) {
  ASSERT(0, op->parent_FT);
  if (op->parent_FT_off_path && op->parent_FT_off_path->get_last_op() == op)
    free_ft(op->parent_FT_off_path);
  if (!op->parent_FT_off_path && op->parent_FT->get_last_op() == op) {
    FT* ft = op->parent_FT;
    std::vector<Op*>& ft_ops = ft->get_ops();

    Flag has_on_path = FALSE;
    Flag has_off_path = FALSE;
    for (Op* ft_op : ft_ops) {
      has_off_path |= ft_op->off_path;
      has_on_path |= !ft_op->off_path;
      if (has_on_path && has_off_path)
        break;
    }

    // Mixed-path FT: drop all off-path ops so recovery sees a pure on-path FT.
    if (has_on_path && has_off_path) {
      DEBUG(op->proc_id, "[DFE%u] ft_free_op mixed FT cleanup: ft_id:%llu trigger_op:%llu total_ops:%zu\n",
            ft->get_bp_id(), (unsigned long long)ft->get_ft_info().dynamic_info.FT_id, (unsigned long long)op->op_num,
            ft_ops.size());
      while (!ft_ops.empty() && ft_ops.back()->off_path) {
        Op* tail = ft_ops.back();
        DEBUG(op->proc_id, "[DFE%u] ft_free_op removing off-path op_num:%llu addr:0x%llx\n", ft->get_bp_id(),
              (unsigned long long)tail->op_num, (unsigned long long)tail->inst->instruction_addr);
        ft_ops.pop_back();
        free_op(tail);
      }
      // Regenerate ft_info to reflect the on-path-only ops, then mark all as fetched.
      ft->ft_info.dynamic_info.ended_by = FT_NOT_ENDED;
      ft->op_pos = 0;
      ft->generate_ft_info();
      ft->op_pos = ft_ops.size();
      return;
    }

    // Uniform-path FT (all on-path or all off-path): recycle the FT as before.
    free_ft(ft);
  }
}

/* use set to avoid duplicates and keep PC order */
std::set<Addr> FT::get_pcs() {
  std::set<Addr> pc_set;
  for (auto op : ops) {
    if (op && op->inst) {
      pc_set.insert(op->inst->instruction_addr);
    }
  }
  return pc_set;
}
