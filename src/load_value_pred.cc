/*
 * Copyright 2025 University of California Santa Cruz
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
 * File         : load_value_pred.cc
 * Author       : Yinyuan Zhao, Litz Lab
 * Date         : 10/2025
 * Description  : Generalized speculative load-result predictor framework.
 *
 *   See load_value_pred.h for the category model.  This file provides:
 *     - the fetch-time recovery marker (load_pred_mark_recovery)
 *     - LoadPredictor       : fetch-time interface for value & address predictors
 *     - concrete predictors : last-value (scaffold), constant/stride address
 *     - a per-core registry holding one active scheme per category
 *
 *   The recovery has no cross-op global state: on a wrong on-path prediction the
 *   frontend marks recover_at_exec on the mispredict's trigger uop; it then recovers
 *   at exec (op_set_exec_cycle -> predicted_load_schedule_recovery, which resolves
 *   the macro EOM via op_inst_eom, fills its recovery_info, and fires
 *   bp_sched_recovery on the EOM).
 ***************************************************************************************/

#include "load_value_pred.h"

extern "C" {
#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "debug/debug_macros.h"
#include "debug/debug_print.h"

#include "core.param.h"
#include "general.param.h"
#include "memory/memory.param.h"

#include "bp/bp.h"
#include "memory/memory.h"

#include "dcache_stage.h"
#include "statistics.h"
}

#include <cmath>
#include <memory>
#include <unordered_map>
#include <vector>

#include "frontend/frontend_intf.h"
#include "isa/isa.h"

#include "ft.h"

/**************************************************************************************/
/* Shared pipeline effect / recovery helpers */

// instructions left without value prediction after a mispredict (LOAD_VALUE_PRED_EVES_PAUSE)
static uns pause_left = 0;
static void value_pred_retire(Op* op);

/*
 * Read one architectural destination value of the load.  Ops carry their
 * destination register values in op->dst_val[], indexed by destination register
 * (0 .. num_dest_regs-1) and populated at uop generation, so they are available
 * by the time predict_ft runs.  Returns FALSE when dst_idx is out of range (e.g.
 * a load form with no destination register), in which case the caller does not
 * speculate on that destination.
 */
static inline Flag load_pred_read_dest_value(Op* op, uns dst_idx, uns64* value) {
  if (dst_idx >= op->uop->num_dest_regs)
    return FALSE;
  *value = op->dst_val[dst_idx];
  return TRUE;
}

// Value-predict only architectural GP integer regs (RAX..R15), never the stack pointer; excludes
// flags, segment, RIP, and vector regs (all outside RAX..R15).
static inline Flag reg_is_value_predictable(uns reg_id) {
  return reg_id >= REG_RAX && reg_id <= REG_R15 && reg_id != REG_RSP;
}

/*
 * Mark a mispredicted (on-path) predicted load so it recovers at exec. The flag
 * lives on the load uop itself (any op may carry it); op_set_exec_cycle() fires
 * the recovery when the load's exec_cycle is set. bp_pred_main is the level
 * selected for on-path non-CF loads.
 */
void load_pred_mark_recovery(Op* op) {
  ASSERT(op->proc_id, !op->off_path);
  STAT_EVENT(op->proc_id, LOAD_VALUE_PREDICT_LOADS_ON_PATH_MISPREDICTED);
  op->load_pred_mispredicted = TRUE;

  op_select_bp_pred_info(op, BP_PRED_MAIN);
  // addr-pred load recovers at operand wake; value/RFP-pred at exec.
  op->bp_pred_info->recovery_point = op->load_addr_predicted ? RECOVER_AT_WAKE : RECOVER_AT_EXEC;
}

/*
 * Fire the mispredicted load's squash at exec (from op_set_exec_cycle). Targets the macro's
 * END-OF-MACRO op (found via op_inst_eom) so bp_sched_recovery squashes the speculatively
 * woken consumers after the macro while the load's own uops survive. recovery_info is a NOT_CF
 * fall-through resteer, so bp_recover_op callers skip it and branch-predictor state is untouched.
 */
void predicted_load_schedule_recovery(Op* op, Counter recovery_cycle) {
  ASSERT(op->proc_id, !op->off_path);
  pause_left = LOAD_VALUE_PRED_EVES_PAUSE;

  Op* eom = op_inst_eom(op);
  ASSERT(op->proc_id, eom);

  // op and eom are uops of the same macro, so all static inst_info (PC, size, cf_type) is read off
  // op; only eom's dynamic fields (op_num, oracle_info) and its role as the recovery target need the
  // sibling lookup.
  ASSERT(op->proc_id, op->uop->cf_type == NOT_CF);
  ASSERT(op->proc_id, eom->oracle_info.npc == ADDR_PLUS_OFFSET(op->inst->instruction_addr, op->inst->size));

  op_select_bp_pred_info(eom, BP_PRED_MAIN);
  eom->pred->recovery_info.proc_id = eom->proc_id;
  eom->pred->recovery_info.op = eom;
  eom->pred->recovery_info.op_num = eom->op_num;
  eom->pred->recovery_info.PC = op->inst->instruction_addr;
  eom->pred->recovery_info.cf_type = NOT_CF;
  eom->pred->recovery_info.oracle_dir = eom->oracle_info.dir;
  eom->pred->recovery_info.new_dir = eom->oracle_info.dir;
  eom->pred->recovery_info.branchTarget = eom->oracle_info.target;
  eom->pred->recovery_info.predict_cycle = cycle_count;

  bp_sched_recovery(bp_recovery_info, eom, recovery_cycle);
}

// At a value-predicted load's exec, count the cycles its value was available early (exec - predicted).
void load_pred_account_saved_cycles(Op* op) {
  Counter vp = op_get_value_predicted_cycle(op);
  Counter ex = op_get_exec_cycle(op);
  if (ex > vp)
    INC_STAT_EVENT(op->proc_id, LOAD_VALUE_PREDICT_SAVED_CYCLES_ON_PATH, ex - vp);
}

/*
 * Retire-time PMUs. Timely = the prediction made the result (value/RFP) or the dcache access
 * (early-AGEN) available before the unpredicted load would have; saved cycles sum that lead.
 */
void load_pred_retire_stats(Op* op) {
  ASSERT(op->proc_id, op->uop->mem_type == MEM_LD && !op->off_path);
  value_pred_retire(op);
  STAT_EVENT(op->proc_id, LOAD_PRED_RETIRED_LOADS);
  if (!op->load_value_predicted && !op->load_addr_predicted)
    return;
  STAT_EVENT(op->proc_id, LOAD_PRED_COVERED);
  if (op->load_pred_mispredicted)
    return;
  STAT_EVENT(op->proc_id, LOAD_PRED_CORRECT);
  Counter pred = op->load_addr_predicted ? op_get_dcache_cycle(op) : op->load_pred_ready_cycle;
  Counter real = op->load_addr_predicted ? op->load_pred_addr_known_cycle : op_get_done_cycle(op);
  if (pred < real) {
    STAT_EVENT(op->proc_id, LOAD_PRED_TIMELY);
    INC_STAT_EVENT(op->proc_id, LOAD_PRED_SAVED_CYCLES, real - pred);
  }
  // realized benefit: the first consumer issued before the load's own result was ready
  Counter first = op->load_pred_first_consumer_issue;
  if (op->load_value_predicted && first && first < real) {
    STAT_EVENT(op->proc_id, LOAD_PRED_CONSUMER_EARLY);
    INC_STAT_EVENT(op->proc_id, LOAD_PRED_CONSUMER_EARLY_CYCLES, real - first);
  }
  if (!op->load_value_predicted)
    return;
  // why the first consumer did (not) issue before the load's own data returned
  if (!first) {
    STAT_EVENT(op->proc_id, LOAD_PRED_CONS_NONE);
    return;
  }
  Counter disp = op->load_pred_cons_disp, rdy = MAX2(op->load_pred_cons_rdy, disp);
  if (op->load_pred_cons_map >= real)
    STAT_EVENT(op->proc_id, LOAD_PRED_CONS_LATE_MAP);
  else if (disp >= real)
    STAT_EVENT(op->proc_id, LOAD_PRED_CONS_LATE_DISPATCH);
  else if (rdy >= real)
    STAT_EVENT(op->proc_id, LOAD_PRED_CONS_OTHER_SRC);
  else if (first >= real)
    STAT_EVENT(op->proc_id, LOAD_PRED_CONS_SCHED);
  STAT_EVENT(op->proc_id, LOAD_PRED_CONS_HAS);
  INC_STAT_EVENT(op->proc_id, LOAD_PRED_CONS_POTENTIAL_CYC, real > pred ? real - pred : 0);
  INC_STAT_EVENT(op->proc_id, LOAD_PRED_CONS_DISPATCH_GAP_CYC, disp > pred ? disp - pred : 0);
  INC_STAT_EVENT(op->proc_id, LOAD_PRED_CONS_SRC_GAP_CYC, rdy - disp);
  INC_STAT_EVENT(op->proc_id, LOAD_PRED_CONS_SCHED_GAP_CYC, first > rdy ? first - rdy : 0);
}

void load_pred_note_rename(Op* op) {
  for (uns i = 0; i < op->num_srcs; i++) {
    Src_Info* src = &op->src_info[i];
    Op* prod = src->op;
    if (src->type == REG_DATA_DEP && prod && prod->unique_num == src->unique_num && prod->lp_chain &&
        prod->lp_chain < 4 && (!op->lp_chain || prod->lp_chain + 1 < op->lp_chain))
      op->lp_chain = prod->lp_chain + 1;
  }
}

void load_pred_retire_chain_stats(Op* op) {
  static const uns base[] = {LP_RET_LOAD, LP_RET_C1, LP_RET_C2, LP_RET_C3};
  Counter to_done = op_get_done_cycle(op) - op_get_fetch_cycle(op), to_ret = cycle_count - op_get_done_cycle(op);
  STAT_EVENT(op->proc_id, LP_RET_ALL);
  if (op_inst_eom(op)->uop->cf_type == CF_REP) {  // a REP string iteration's uop
    STAT_EVENT(op->proc_id, REP_RET_UOPS);
    if (op->uop->cf_type == CF_REP) {
      STAT_EVENT(op->proc_id, REP_RET_ITERS);
      if (op->fetched_instruction)
        STAT_EVENT(op->proc_id, REP_RET_INSTS);
    }
    if (op->uop->mem_type == MEM_LD || op->uop->mem_type == MEM_ST) {
      uns sz = op->uop->mem_size;
      STAT_EVENT(op->proc_id, REP_RET_MEM_UOPS);
      INC_STAT_EVENT(op->proc_id, REP_RET_MEM_BYTES, sz);
      STAT_EVENT(op->proc_id, sz == 1 ? REP_RET_ELEM_1 : sz == 2 ? REP_RET_ELEM_2 : sz == 4 ? REP_RET_ELEM_4 : sz == 8 ? REP_RET_ELEM_8 : REP_RET_ELEM_OTHER);
    }
  }
  INC_STAT_EVENT(op->proc_id, LP_FETCH_TO_DONE_ALL, to_done);
  INC_STAT_EVENT(op->proc_id, LP_DONE_TO_RET_ALL, to_ret);
  INC_STAT_EVENT(op->proc_id, LP_FETCH_TO_MAP_ALL, op_get_map_cycle(op) - op_get_fetch_cycle(op));
  INC_STAT_EVENT(op->proc_id, LP_MAP_TO_DISP_ALL, op_get_dispatch_cycle(op) - op_get_map_cycle(op));
  if (!op->lp_chain)
    return;
  uns s = base[op->lp_chain - 1];
  STAT_EVENT(op->proc_id, s);
  INC_STAT_EVENT(op->proc_id, s + 1, to_done);
  INC_STAT_EVENT(op->proc_id, s + 2, to_ret);
}

void load_pred_note_consumer_issue(Op* op) {
  for (uns i = 0; i < op->num_srcs; i++) {
    Src_Info* src = &op->src_info[i];
    Op* prod = src->op;
    if (src->type == REG_DATA_DEP && prod && prod->unique_num == src->unique_num && prod->load_value_predicted &&
        !prod->load_pred_first_consumer_issue) {
      prod->load_pred_first_consumer_issue = cycle_count;
      prod->load_pred_cons_map = op_get_map_cycle(op);
      prod->load_pred_cons_disp = op_get_dispatch_cycle(op);
      prod->load_pred_cons_rdy = op_get_rdy_cycle(op);
    }
  }
}

/*
 * "Early-result" effect: the load's result is made available to consumers before
 * the load itself finishes, so they may wake early (honored in op_sources_add,
 * which also applies ready_cycle as a wake-time floor).  Used by:
 *   - value prediction: the value is predicted, available immediately
 *     (ready_delay = 0);
 *   - RFP: the value is prefetched L1->register-file, so consumers wake after the
 *     prefetch latency (ready_delay = DCACHE_CYCLES).
 * The load still flows through the pipeline and accesses the dcache normally, so
 * its bandwidth/port contention is modeled; only its consumers are accelerated.
 * The caller decides mispredict and sets up the exec recovery on the macro's EOM.
 */
static inline void load_pred_apply_early_result(Op* op, Counter ready_delay) {
  ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);

  op->load_value_predicted = TRUE;
  op->load_pred_ready_delay = ready_delay;
  if (ready_delay == 0)  // value prediction: value usable to consumers now; stamp for saved-cycles
    op_set_value_predicted_cycle(op, cycle_count);
}

/*
 * "Early-AGEN" effect (address prediction): only the *address* is known early,
 * not the value.  The load is allowed to issue without waiting for its
 * address-operand (REG_DATA_DEP) registers and to access the dcache at the
 * predicted address (op_sources_add honors load_addr_predicted; dcache_stage
 * uses load_pred_addr).  It then incurs the normal hit/miss latency and wakes its
 * consumers at its real completion - unlike wake-now, consumers are NOT resolved
 * at fetch.  Returns whether the predicted address was wrong (recovers at exec,
 * as for value/RFP mispredicts).
 */
static inline Flag load_pred_apply_early_agen(Op* op, Addr pred_addr, Flag is_mispred) {
  ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);

  op->load_addr_predicted = TRUE;
  op->load_pred_addr = pred_addr;
  // Bind bp_pred_info so the operand-wake path can read recover_at_exec through the selected level
  // (mark_recovery sets it only on a mispredict; a correct prediction otherwise leaves it unset).
  op_select_bp_pred_info(op, BP_PRED_MAIN);
  return is_mispred;
}

/*
 * Apply the configured address-prediction effect for a confident prediction.
 * Shared by all address predictor schemes (constant, stride, ...); the algorithm
 * only produces pred_addr, this decides how it acts on the pipeline.  Returns
 * whether the prediction was wrong.
 */
static inline Flag load_pred_apply_addr(Op* op, Addr pred_addr) {
  Flag is_mispred = (pred_addr != op->oracle_info.va);

  if (LOAD_ADDR_PRED_MODE == LOAD_ADDR_PRED_MODE_RFP) {
    // RFP prefetches the value L1->register file. Model it only when the
    // predicted line is L1-resident (bounded prefetch latency); consumers then
    // wake after the L1->RF transfer (now + DCACHE_CYCLES), NOT immediately. The
    // predicted address is verified at AGEN.
    Addr line_addr;
    if (!cache_access(&dc->dcache, pred_addr, &line_addr, FALSE))
      return FALSE;
    load_pred_apply_early_result(op, /*ready_delay=*/DCACHE_CYCLES);
    return is_mispred;
  }
  // EARLY_AGEN: issue early and access the predicted address in the dcache
  // stage, which handles hit and miss (mem req) with normal latency.
  return load_pred_apply_early_agen(op, pred_addr, is_mispred);
}

static void load_pred_collect_predict_stat(Op* op) {
  ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
  if (op->off_path)
    return;

  STAT_EVENT(op->proc_id, LOAD_VALUE_PREDICT_LOADS_ON_PATH);
  if (op->load_value_predicted || op->load_addr_predicted) {
    STAT_EVENT(op->proc_id, LOAD_VALUE_PREDICT_LOADS_ON_PATH_PREDICTED);
  }
}

/**************************************************************************************/
/* Predictor interface */

// Internal linkage: these type names (PredictorEntry, LoadPredictor, ...) are
// generic and collide with identically-named types in other translation units
// (e.g. bp/cbp_tagescl_64k.h). An anonymous namespace keeps them TU-local and
// avoids C++ One-Definition-Rule violations.
namespace {

class PredictorEntry {
 public:
  virtual ~PredictorEntry() = default;
  virtual bool is_found() const = 0;
};

/* Fetch-time predictors that resolve a load early (value & address categories). */
class LoadPredictor {
 public:
  virtual ~LoadPredictor() = default;
  virtual void init(uns8 proc_id) = 0;
  virtual void recover() = 0;

  virtual PredictorEntry* lookup(Op* op) = 0;
  virtual void train(Op* op, PredictorEntry* entry) = 0;
  // Returns TRUE if this predictor speculated and the prediction is wrong.
  virtual Flag infer(Op* op, PredictorEntry* entry) = 0;
  virtual void note_branch(Op* op) {}
  virtual void retire(Op* op) {}
};

/* None predictor (category disabled). */
class NoneLoadPredictor : public LoadPredictor {
 public:
  void init(uns8 proc_id) override { return; }
  void recover() override { return; }
  PredictorEntry* lookup(Op* op) override { return nullptr; }
  void train(Op* op, PredictorEntry* entry) override { return; }
  Flag infer(Op* op, PredictorEntry* entry) override { return FALSE; }
};

/**************************************************************************************/
/* Value predictors
 *
 *   Each architectural destination of a load is predicted separately, keyed per
 *   (PC, destination index).  The load speculates only if EVERY destination has a
 *   confident prediction; a wrong value on any destination makes it a mispredict.
 *   The true value (op->dst_val via load_pred_read_dest_value) trains and verifies.
 */

struct LastValuePredEntry : public PredictorEntry {
  uns64 last_value;
  uns confidence;
  bool found;

  LastValuePredEntry() : last_value(0), confidence(0), found(false) {}
  explicit LastValuePredEntry(uns64 value) : last_value(value), confidence(0), found(true) {}

  bool is_found() const override { return found; }
};

class ValuePredictor : public LoadPredictor {
 protected:
  uns8 proc_id = 0;
  // MAX_DESTS == 8 fits in the low 3 bits.
  static inline uint64_t dest_key(Addr pc, uns dst_idx) { return ((uint64_t)pc << 3) | (dst_idx & 0x7); }

  // Speculate a confident prediction whose value does not match the oracle? Base: yes (may
  // mispredict). PerfectLastValuePredictor overrides to skip it (no mispredicts).
  virtual bool speculate_on_mismatch() const { return true; }

 public:
  // Confident prediction for destination key, or false.
  virtual bool predict(uint64_t key, uns64* value) = 0;
  virtual void update(uint64_t key, uns64 actual) = 0;

  void init(uns8 proc_id) override { this->proc_id = proc_id; }
  void recover() override { return; }

  // The per-destination tables are consulted in infer()/train(); return a non-null
  // sentinel to let predict_op proceed.
  PredictorEntry* lookup(Op* op) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    static LastValuePredEntry sentinel;
    return &sentinel;
  }

  Flag infer(Op* op, PredictorEntry* /*entry*/) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    uns ndest = op->uop->num_dest_regs;
    if (pause_left) {
      STAT_EVENT(op->proc_id, LVP_SKIP_PAUSE);
      return FALSE;
    }
    if (ndest < 1) {
      STAT_EVENT(op->proc_id, LVP_SKIP_NO_DEST);
      return FALSE;
    }

    Flag any_mispred = FALSE;
    for (uns i = 0; i < ndest; i++) {
      if (!reg_is_value_predictable(op->uop->dests[i].id)) {
        STAT_EVENT(op->proc_id, op->uop->dests[i].id == REG_RSP ? LVP_SKIP_RSP : LVP_SKIP_NON_GP);
        return FALSE;  // only architectural GP value regs (no RSP/flags/segment/vector)
      }
      uns64 actual_value = 0;
      if (!load_pred_read_dest_value(op, i, &actual_value))
        return FALSE;  // value unavailable -> do not speculate
      uns64 pred_value;
      if (!predict(dest_key(op->inst->instruction_addr, i), &pred_value)) {
        STAT_EVENT(op->proc_id, LVP_SKIP_NOT_CONFIDENT);
        return FALSE;  // not trained / not confident -> do not speculate
      }
      if (pred_value != actual_value) {
        if (!speculate_on_mismatch()) {
          STAT_EVENT(op->proc_id, LVP_SKIP_FILTERED_WRONG);
          return FALSE;  // e.g. perfect predictor: skip a would-be mispredict
        }
        any_mispred = TRUE;
      }
    }

    // value known now; verified against the real value at load completion.
    load_pred_apply_early_result(op, /*ready_delay=*/0);
    return any_mispred;
  }

  void train(Op* op, PredictorEntry* /*entry*/) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    if (op->off_path)
      return;

    for (uns i = 0; i < op->uop->num_dest_regs; i++) {
      uns64 actual_value = 0;
      if (load_pred_read_dest_value(op, i, &actual_value))
        update(dest_key(op->inst->instruction_addr, i), actual_value);
    }
  }
};

/* Last value: predicts the value the destination got last time. */
class LastValuePredictor : public ValuePredictor {
 private:
  std::unordered_map<uint64_t, LastValuePredEntry> prediction_table;

 public:
  uns threshold = LOAD_VALUE_PRED_THRESHOLD;
  bool predict(uint64_t key, uns64* value) override {
    auto it = prediction_table.find(key);
    if (it == prediction_table.end() || it->second.confidence <= threshold)
      return false;
    *value = it->second.last_value;
    return true;
  }

  void update(uint64_t key, uns64 actual) override {
    auto it = prediction_table.find(key);
    if (it == prediction_table.end()) {
      prediction_table[key] = LastValuePredEntry(actual);
    } else if (it->second.last_value == actual) {
      it->second.confidence++;
    } else {
      it->second.last_value = actual;
      it->second.confidence = 0;
    }
  }
};

/* Perfect last-value predictor: same confidence training, but never speculates a would-be mispredict.
   Same accurate predictions as LastValuePredictor, zero mispredicts -- upside without the flush tax. */
class PerfectLastValuePredictor : public LastValuePredictor {
 protected:
  bool speculate_on_mismatch() const override { return false; }
};

/* Stride value: predicts last value + last stride; stride 0 degenerates to last value. */
class StrideValuePredictor : public ValuePredictor {
 private:
  struct Entry {
    uns64 last_value;
    int64 stride;
    uns confidence;
  };
  std::unordered_map<uint64_t, Entry> prediction_table;

 public:
  uns threshold = LOAD_VALUE_PRED_THRESHOLD;
  bool predict(uint64_t key, uns64* value) override {
    auto it = prediction_table.find(key);
    if (it == prediction_table.end() || it->second.confidence <= threshold)
      return false;
    *value = it->second.last_value + it->second.stride;
    return true;
  }

  void update(uint64_t key, uns64 actual) override {
    auto it = prediction_table.find(key);
    if (it == prediction_table.end()) {
      prediction_table[key] = {actual, 0, 0};
      return;
    }
    int64 observed = (int64)(actual - it->second.last_value);
    if (observed == it->second.stride) {
      it->second.confidence++;
    } else {
      it->second.stride = observed;
      it->second.confidence = 0;
    }
    it->second.last_value = actual;
  }
};

/*
 * EVES (Seznec, CVP-1 2018): E-VTAGE, a last-value base plus tagged tables indexed
 * with increasing branch history, combined with E-Stride. E-VTAGE's longest confident
 * hit is used first, else a confident E-Stride. A wrong VTAGE provider allocates one
 * longer-history entry. Deterministic confidence (> threshold) in place of EVES'
 * probabilistic counters. History: g_bp_data->global_hist (32 bits) by default, or
 * with LOAD_VALUE_PRED_EVES_MAX_HIST a folded on-path path history (2 bits per branch)
 * with geometric lengths up to that many bits.
 */
class EvesPredictor : public ValuePredictor {
 protected:
  bool speculate_on_mismatch() const override { return LOAD_VALUE_PRED_SCHEME != LOAD_VALUE_PRED_SCHEME_PERFECT_EVES; }

 private:
  static constexpr uns NUM_TABLES = 6;
  static constexpr uns LEGACY_HIST_LEN[NUM_TABLES] = {2, 4, 8, 12, 20, 32};
  const uns LOG_ENTRIES = LOAD_VALUE_PRED_EVES_LOG_ENTRIES;
  const uns TAG_BITS = LOAD_VALUE_PRED_EVES_TAG_BITS;
  const uns MAX_HIST = LOAD_VALUE_PRED_EVES_MAX_HIST;
  const Flag UNLIMITED = LOAD_VALUE_PRED_EVES_UNLIMITED;

  struct Entry {
    uns16 tag;
    uns64 value;
    uns confidence;
    Flag useful;
  };
  // TAGE-style circular fold of the newest len history bits into width bits.
  struct Folded {
    uns64 comp = 0;
    uns len = 0, width = 1;
    void update(uns8 in, uns8 out) {
      comp = (comp << 1) | in;
      comp ^= (uns64)out << (len % width);
      comp ^= comp >> width;
      comp &= N_BIT_MASK(width);
    }
  };
  std::vector<Entry> tables[NUM_TABLES];
  std::unordered_map<uint64_t, Entry> utables[NUM_TABLES];
  uns hist_len[NUM_TABLES];
  std::vector<uns8> hbuf;
  uns hpos = 0;
  Folded fidx[NUM_TABLES], ftag1[NUM_TABLES], ftag2[NUM_TABLES], fhash[NUM_TABLES];
  std::unordered_map<Addr, uns> last_latency;
  LastValuePredictor base;
  StrideValuePredictor stride;

  static uns64 fold(uns64 x, uns bits) {
    uns64 r = 0;
    for (; x; x >>= bits)
      r ^= x & N_BIT_MASK(bits);
    return r;
  }
  static uns64 legacy_hist(uns t) {
    ASSERT(0, g_bp_data);
    return LEGACY_HIST_LEN[t] == 32 ? g_bp_data->global_hist : g_bp_data->global_hist >> (32 - LEGACY_HIST_LEN[t]);
  }
  uns64 index(uint64_t key, uns t) const {
    uns64 h = MAX_HIST ? fidx[t].comp : fold(legacy_hist(t), LOG_ENTRIES);
    return (key ^ (key >> LOG_ENTRIES) ^ h) & N_BIT_MASK(LOG_ENTRIES);
  }
  uns16 tag(uint64_t key, uns t) const {
    uns64 h = MAX_HIST ? ftag1[t].comp ^ (ftag2[t].comp << 1) : fold(legacy_hist(t) * 3, TAG_BITS);
    return (key ^ (key >> TAG_BITS) ^ h ^ t) & N_BIT_MASK(TAG_BITS);
  }
  uint64_t ukey(uint64_t key, uns t) const {
    uns64 h = MAX_HIST ? fhash[t].comp : legacy_hist(t);
    return (key * 0x9E3779B97F4A7C15ULL) ^ (h * 0xC2B2AE3D27D4EB4FULL) ^ ((uns64)t << 59);
  }
  // Tagged entry for key in table t, or nullptr.
  Entry* find(uint64_t key, uns t) {
    if (UNLIMITED) {
      auto it = utables[t].find(ukey(key, t));
      return it == utables[t].end() ? nullptr : &it->second;
    }
    Entry& e = tables[t][index(key, t)];
    return e.tag == tag(key, t) ? &e : nullptr;
  }
  // Longest-history tagged hit, or -1.
  int provider(uint64_t key) {
    for (int t = NUM_TABLES - 1; t >= 0; t--)
      if (find(key, t))
        return t;
    return -1;
  }
  uns threshold(uint64_t key) {
    auto it = last_latency.find(key >> 3);
    Flag slow =
        LOAD_VALUE_PRED_EVES_SLOW_LAT && it != last_latency.end() && it->second >= LOAD_VALUE_PRED_EVES_SLOW_LAT;
    return slow ? LOAD_VALUE_PRED_EVES_SLOW_THRESHOLD : LOAD_VALUE_PRED_THRESHOLD;
  }

 public:
  bool predict(uint64_t key, uns64* value) override {
    uns th = threshold(key);
    base.threshold = stride.threshold = th;
    int t = provider(key);
    if (t >= 0) {
      Entry* e = find(key, t);
      if (e->confidence > th) {
        *value = e->value;
        STAT_EVENT(proc_id, LVP_EVES_PRED_VTAGE);
        return true;
      }
    } else if (base.predict(key, value)) {
      STAT_EVENT(proc_id, LVP_EVES_PRED_BASE);
      return true;
    }
    if (!stride.predict(key, value))
      return false;
    STAT_EVENT(proc_id, LVP_EVES_PRED_STRIDE);
    return true;
  }

  void update(uint64_t key, uns64 actual) override {
    stride.update(key, actual);
    int t = provider(key);
    bool correct;
    if (t >= 0) {
      Entry* e = find(key, t);
      correct = e->value == actual;
      e->useful = correct;
      if (correct) {
        e->confidence++;
      } else {
        e->value = actual;
        e->confidence = 0;
      }
    } else {
      uns64 v;
      base.threshold = threshold(key);
      correct = base.predict(key, &v) && v == actual;
    }
    base.update(key, actual);
    if (correct)
      return;
    for (uns u = t + 1; u < NUM_TABLES; u++) {
      if (UNLIMITED) {
        auto [it, fresh] = utables[u].try_emplace(ukey(key, u), Entry{0, actual, 0, FALSE});
        if (fresh || !it->second.useful) {
          it->second = {0, actual, 0, FALSE};
          return;
        }
        continue;
      }
      Entry& e = tables[u][index(key, u)];
      if (!e.useful) {
        e = {tag(key, u), actual, 0, FALSE};
        return;
      }
    }
    for (uns u = t + 1; u < NUM_TABLES; u++) {
      Entry* e = UNLIMITED ? &utables[u][ukey(key, u)] : &tables[u][index(key, u)];
      e->useful = FALSE;
    }
  }

  void note_branch(Op* op) override {
    if (!MAX_HIST)
      return;
    uns8 bits[2] = {(uns8)(op->oracle_info.dir == TAKEN), (uns8)((op->inst->instruction_addr >> 2) & 1)};
    uns mask = hbuf.size() - 1;
    for (uns8 b : bits) {
      hpos = (hpos + 1) & mask;
      hbuf[hpos] = b;
      for (uns t = 0; t < NUM_TABLES; t++) {
        uns8 out = hbuf[(hpos - hist_len[t]) & mask];
        fidx[t].update(b, out);
        ftag1[t].update(b, out);
        ftag2[t].update(b, out);
        fhash[t].update(b, out);
      }
    }
  }

  void retire(Op* op) override {
    last_latency[op->inst->instruction_addr] = op_get_done_cycle(op) - op_get_sched_cycle(op);
  }

  EvesPredictor() {
    ASSERT(0, TAG_BITS <= 16 && TAG_BITS >= 2 && MAX_HIST <= 4096);
    for (auto& tbl : tables)
      tbl.assign(UNLIMITED ? 0 : 1 << LOG_ENTRIES, Entry{(uns16)~0, 0, 0, FALSE});
    uns size = 1;
    while (size <= MAX_HIST)
      size <<= 1;
    hbuf.assign(size, 0);
    for (uns t = 0; t < NUM_TABLES; t++) {
      // geometric from 2 to MAX_HIST
      hist_len[t] = MAX_HIST ? (uns)(2 * pow(MAX_HIST / 2.0, (double)t / (NUM_TABLES - 1)) + 0.5) : LEGACY_HIST_LEN[t];
      fidx[t].len = ftag1[t].len = ftag2[t].len = fhash[t].len = hist_len[t];
      fidx[t].width = LOG_ENTRIES;
      ftag1[t].width = TAG_BITS;
      ftag2[t].width = TAG_BITS - 1;
      fhash[t].width = 63;
    }
  }
};

/**************************************************************************************/
/* Address Predictor: Constant
 *
 *   Accelerates critical instruction chains by resolving loads whose effective
 *   address is constant.  Trains loads that repeatedly use the same address and,
 *   once confident and the line is present in the L1, resolves them at fetch.
 */

struct ConstantLoadAddrPredEntry : public PredictorEntry {
  Addr oracle_address;
  uns confidence;
  bool found;

  ConstantLoadAddrPredEntry() : oracle_address(0), confidence(0), found(false) {}
  explicit ConstantLoadAddrPredEntry(Addr addr) : oracle_address(addr), confidence(0), found(true) {}

  bool is_found() const override { return found; }
};

class ConstantLoadAddrPredictor : public LoadPredictor {
 private:
  uns8 proc_id = 0;
  std::unordered_map<Addr, ConstantLoadAddrPredEntry> prediction_table;

 public:
  void init(uns8 proc_id) override {
    this->proc_id = proc_id;
    prediction_table.clear();
  }
  void recover() override { return; }

  PredictorEntry* lookup(Op* op) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    auto it = prediction_table.find(op->inst->instruction_addr);
    if (it != prediction_table.end()) {
      it->second.found = true;
      return &(it->second);
    }
    static ConstantLoadAddrPredEntry not_found_entry;
    not_found_entry.found = false;
    return &not_found_entry;
  }

  void train(Op* op, PredictorEntry* entry) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    if (op->off_path)
      return;

    Addr pc = op->inst->instruction_addr;
    Addr va = op->oracle_info.va;

    auto* pred_entry = static_cast<ConstantLoadAddrPredEntry*>(entry);
    if (!pred_entry->is_found()) {
      prediction_table[pc] = ConstantLoadAddrPredEntry(va);
      return;
    }
    if (pred_entry->oracle_address == va) {
      pred_entry->confidence++;
    } else {
      pred_entry->oracle_address = va;
      pred_entry->confidence = 0;
    }
  }

  Flag infer(Op* op, PredictorEntry* entry) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    auto* pred_entry = static_cast<ConstantLoadAddrPredEntry*>(entry);
    if (!pred_entry->is_found())
      return FALSE;
    if (pred_entry->confidence <= CONST_LOAD_ADDR_PRED_THRESHOLD)
      return FALSE;

    return load_pred_apply_addr(op, pred_entry->oracle_address);
  }
};

/**************************************************************************************/
/* Address Predictor: Stride
 *
 *   Predicts addr = last_addr + stride for loads that walk memory with a stable
 *   stride.  Confidence is gained when the observed stride repeats and reset when
 *   it changes.  Like the constant predictor, it only resolves early when the
 *   predicted line is present in the L1.
 */

struct StrideLoadAddrPredEntry : public PredictorEntry {
  Addr last_address;
  int64 stride;
  uns confidence;
  bool found;

  StrideLoadAddrPredEntry() : last_address(0), stride(0), confidence(0), found(false) {}
  explicit StrideLoadAddrPredEntry(Addr addr) : last_address(addr), stride(0), confidence(0), found(true) {}

  bool is_found() const override { return found; }
};

class StrideLoadAddrPredictor : public LoadPredictor {
 private:
  uns8 proc_id = 0;
  std::unordered_map<Addr, StrideLoadAddrPredEntry> prediction_table;

 public:
  void init(uns8 proc_id) override {
    this->proc_id = proc_id;
    prediction_table.clear();
  }
  void recover() override { return; }

  PredictorEntry* lookup(Op* op) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    auto it = prediction_table.find(op->inst->instruction_addr);
    if (it != prediction_table.end()) {
      it->second.found = true;
      return &(it->second);
    }
    static StrideLoadAddrPredEntry not_found_entry;
    not_found_entry.found = false;
    return &not_found_entry;
  }

  void train(Op* op, PredictorEntry* entry) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    if (op->off_path)
      return;

    Addr pc = op->inst->instruction_addr;
    Addr va = op->oracle_info.va;

    auto* pred_entry = static_cast<StrideLoadAddrPredEntry*>(entry);
    if (!pred_entry->is_found()) {
      prediction_table[pc] = StrideLoadAddrPredEntry(va);
      return;
    }

    int64 observed_stride = (int64)va - (int64)pred_entry->last_address;
    if (observed_stride == pred_entry->stride) {
      pred_entry->confidence++;
    } else {
      pred_entry->stride = observed_stride;
      pred_entry->confidence = 0;
    }
    pred_entry->last_address = va;
  }

  Flag infer(Op* op, PredictorEntry* entry) override {
    ASSERT(op->proc_id, op->uop->mem_type == MEM_LD);
    auto* pred_entry = static_cast<StrideLoadAddrPredEntry*>(entry);
    if (!pred_entry->is_found())
      return FALSE;
    if (pred_entry->confidence <= LOAD_ADDR_PRED_STRIDE_THRESHOLD)
      return FALSE;

    Addr pred_addr = (Addr)((int64)pred_entry->last_address + pred_entry->stride);
    return load_pred_apply_addr(op, pred_addr);
  }
};

/**************************************************************************************/
/* Per-core registry: one active scheme per category */

struct LoadPredictorSet {
  std::unique_ptr<LoadPredictor> value_pred;
  std::unique_ptr<LoadPredictor> addr_pred;
};

static std::vector<LoadPredictorSet> per_core_predictors;
static LoadPredictorSet* active = nullptr;

static std::unique_ptr<LoadPredictor> make_value_predictor() {
  // Value prediction reads the load's produced value (op->dst_val), which is only supplied by the
  // exec-driven PIN frontend; trace/memtrace frontends do not carry destination register values.
  ASSERTM(0, LOAD_VALUE_PRED_SCHEME == LOAD_VALUE_PRED_SCHEME_NONE || FRONTEND == FE_PIN_EXEC_DRIVEN,
          "LOAD_VALUE_PRED_SCHEME requires --frontend pin_exec_driven (load values unavailable otherwise)\n");
  switch (LOAD_VALUE_PRED_SCHEME) {
    case LOAD_VALUE_PRED_SCHEME_NONE:
      return std::make_unique<NoneLoadPredictor>();
    case LOAD_VALUE_PRED_SCHEME_LAST_VALUE:
      return std::make_unique<LastValuePredictor>();
    case LOAD_VALUE_PRED_SCHEME_PERFECT_LAST_VALUE:
      return std::make_unique<PerfectLastValuePredictor>();
    case LOAD_VALUE_PRED_SCHEME_STRIDE:
      return std::make_unique<StrideValuePredictor>();
    case LOAD_VALUE_PRED_SCHEME_EVES:
    case LOAD_VALUE_PRED_SCHEME_PERFECT_EVES:
      return std::make_unique<EvesPredictor>();
    case LOAD_VALUE_PRED_SCHEME_ORACLE_LOADS:
    case LOAD_VALUE_PRED_SCHEME_ORACLE_ALL:
      return std::make_unique<NoneLoadPredictor>();  // load_pred_oracle_op marks the ops
    default:
      ASSERT(0, 0);
      return std::make_unique<NoneLoadPredictor>();
  }
}

static std::unique_ptr<LoadPredictor> make_addr_predictor() {
  switch (LOAD_ADDR_PRED_SCHEME) {
    case LOAD_ADDR_PRED_SCHEME_NONE:
      return std::make_unique<NoneLoadPredictor>();
    case LOAD_ADDR_PRED_SCHEME_CONST:
      return std::make_unique<ConstantLoadAddrPredictor>();
    case LOAD_ADDR_PRED_SCHEME_STRIDE:
      return std::make_unique<StrideLoadAddrPredictor>();
    default:
      ASSERT(0, 0);
      return std::make_unique<NoneLoadPredictor>();
  }
}

}  // anonymous namespace

/**************************************************************************************/
/* Lifecycle */

void alloc_mem_load_predictors(uns num_cores) {
  ASSERT(0, LOAD_VALUE_PRED_SCHEME >= 0 && LOAD_VALUE_PRED_SCHEME < LOAD_VALUE_PRED_SCHEME_NUM);
  ASSERT(0, LOAD_ADDR_PRED_SCHEME >= 0 && LOAD_ADDR_PRED_SCHEME < LOAD_ADDR_PRED_SCHEME_NUM);

  for (uns ii = 0; ii < num_cores; ii++) {
    LoadPredictorSet set;
    set.value_pred = make_value_predictor();
    set.addr_pred = make_addr_predictor();
    per_core_predictors.push_back(std::move(set));
  }
}

void set_load_predictors(uns8 proc_id) {
  active = &per_core_predictors[proc_id];
}

void init_load_predictors(uns8 proc_id, const char* name) {
  active->value_pred->init(proc_id);
  active->addr_pred->init(proc_id);
}

void recover_load_predictors(void) {
  active->value_pred->recover();
  active->addr_pred->recover();
}

/**************************************************************************************/
/* Pipeline hook */

// Returns TRUE if a category speculated on this load and its prediction is wrong;
// the decoupled frontend then sets up the exec recovery on the macro's EOM.
Flag load_pred_predict_op(Op* op) {
  if (op->uop->mem_type != MEM_LD)
    return FALSE;

  Flag is_mispred = FALSE;

  // Value category: predicts the loaded value.
  PredictorEntry* v_entry = active->value_pred->lookup(op);
  if (v_entry) {
    is_mispred |= active->value_pred->infer(op, v_entry);
    active->value_pred->train(op, v_entry);
  }
  if (op->load_value_predicted)
    op->lp_chain = 1;
  if (LOAD_VALUE_PRED_SHADOW && op->load_value_predicted) {
    ASSERT(op->proc_id, !is_mispred);
    op->load_value_predicted = FALSE;
  }

  // Address category. Always train, but only apply its effect if the value
  // predictor did not already resolve this load (avoid double speculation).
  PredictorEntry* a_entry = active->addr_pred->lookup(op);
  if (a_entry) {
    if (!op->load_value_predicted)
      is_mispred |= active->addr_pred->infer(op, a_entry);
    active->addr_pred->train(op, a_entry);
  }

  load_pred_collect_predict_stat(op);
  return is_mispred;
}

// Oracle schemes: the op's result is known at fetch and produced at rename, like a correct prediction.
void load_pred_oracle_op(Op* op) {
  Flag all = LOAD_VALUE_PRED_SCHEME == LOAD_VALUE_PRED_SCHEME_ORACLE_ALL;
  if (!all && (op->off_path || op->uop->mem_type != MEM_LD))
    return;
  if (op->uop->num_dest_regs) {
    op->load_value_predicted = TRUE;
    op->load_pred_ready_delay = 0;
    op_set_value_predicted_cycle(op, cycle_count);
  }
  if (op->uop->mem_type == MEM_LD)
    load_pred_collect_predict_stat(op);
}

// Every on-path op at prediction: branch history and the post-mispredict pause.
void load_pred_note_op(Op* op) {
  if (op->uop->cf_type)
    active->value_pred->note_branch(op);
  if (op->eom && pause_left)
    pause_left--;
}

static void value_pred_retire(Op* op) {
  active->value_pred->retire(op);
}
