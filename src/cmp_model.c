/* Copyright 2020 HPS/SAFARI Research Groups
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
 * File         : cmp_model.c
 * Author       : HPS Research Group
 * Date         : 11/27/2006
 * Description  : CMP with runahead
 ***************************************************************************************/

/**************************************************************************************/

#include "cmp_model.h"

#include "globals/assert.h"
#include "globals/global_vars.h"

#include "debug/debug.param.h"
#include "debug/debug_macros.h"
#include "debug/debug_print.h"

#include "bp/bp.param.h"
#include "core.param.h"
#include "dvfs/dvfs.param.h"
#include "general.param.h"
#include "memory/memory.param.h"
#include "prefetcher/pref.param.h"

#include "bp/bp_targ_mech.h"
#include "dvfs/dvfs.h"
#include "dvfs/perf_pred.h"
#include "memory/cache_part.h"
#include "prefetcher/D_JOLT.h"
#include "prefetcher/FNL+MMA.h"
#include "prefetcher/eip.h"
#include "prefetcher/fdip.h"
#include "prefetcher/pref_common.h"

#include "decoupled_frontend.h"
#include "freq.h"
#include "ft.h"
#include "idq_stage.h"
#include "issue_queue.h"
#include "lsq.h"
#include "map_rename.h"
#include "op_pool.h"
#include "pcprof.h"
#include "sim.h"
#include "statistics.h"
#include "topdown.h"
#include "uop_queue_stage.h"

/**************************************************************************************/
/* Global vars */

Cmp_Model cmp_model;
Flag perf_pred_started = FALSE;

/**************************************************************************************/
/* Static prototypes */

static void cmp_recover(void);
static void cmp_redirect(void);
static void cmp_measure_chip_util(void);
static void cmp_istreams(void);
static void cmp_cores(void);
static void warmup_uncore(uns proc_id, Addr addr, Flag write);

/**************************************************************************************/
/* cmp_init */

void cmp_init(uns mode) {
  if (mode == SIMULATION_MODE) {
    /* set repl to LRU for warming up, waiting for partition trigger to switch
     * it back  to REPL_PARTITION */
    if (L1_PART_ON && L1_PART_WARMUP) {
      ASSERT(0, cmp_model.memory.uncores[0].l1->cache.repl_policy == REPL_PARTITION);
      cmp_model.memory.uncores[0].l1->cache.repl_policy = REPL_TRUE_LRU;
    }
    return;
  }

  /*
   * The real initialization is done in warmup (guaranteed to happence once
   * before switch into simulation mode)
   */
  ASSERT(0, mode == WARMUP_MODE);

  uns8 proc_id;
  uns8 bp_id;

  freq_init();
  cmp_init_cmp_model();

  for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    /* initialize the stages */
    cmp_set_all_stages(proc_id);
    cmp_set_all_data(proc_id, 0);

    cmp_init_thread_data(proc_id);

    init_uop_cache_stage(proc_id, "UOP_CACHE");
    init_icache_stage(proc_id, "ICACHE");
    init_decode_stage(proc_id, "DECODE");
    init_uop_queue_stage(proc_id);
    init_idq_stage(proc_id, "IDQ");
    init_map_stage(proc_id, "MAP");
    init_node_stage(proc_id, "NODE");
    init_lsq(proc_id, "LSQ");
    init_exec_stage(proc_id, "EXEC");
    init_exec_ports(proc_id, "EXEC_PORTS");
    init_dcache_stage(proc_id, "DCACHE");

    /* initialize the common data structures */
    // Only one recovery info for all the BPs
    init_bp_recovery_info(proc_id, &cmp_model.bp_recovery_info[proc_id]);
    // The width of the decoupled frontend: NUM_BPS
    // decoupled fe, fdip should scale with NUM_BPS
    for (bp_id = 0; bp_id < NUM_BPS; bp_id++) {
      cmp_set_all_data(proc_id, bp_id);

      init_bp_data(proc_id, bp_id, &cmp_model.bp_data[proc_id][bp_id], &cmp_model.bp_data[proc_id][0]);

      init_decoupled_fe(proc_id, bp_id, &cmp_model.bp_data[proc_id][bp_id]);

      init_fdip(proc_id, bp_id, &cmp_model.icache_stage[proc_id]);
    }
    cmp_set_all_data(proc_id, 0);
    init_icache_ftq_iter(proc_id);
    init_eip(proc_id);
    init_djolt(proc_id);
    init_fnlmma(proc_id);
  }

  cmp_model.window_size = NODE_TABLE_SIZE;

  set_memory(&cmp_model.memory);

  // init_memory will call init_uncores, which setup the partition stuffs
  init_memory();

  if (DVFS_ON)
    dvfs_init();

  cache_part_init();
}

/**************************************************************************************/
/* cmp_reset: */

void cmp_reset() {
  uns8 proc_id;

  for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    cmp_set_all_stages(proc_id);
    reset_decoupled_fe();
    reset_icache_stage();
    reset_decode_stage();
    reset_idq_stage();
    reset_map_stage();
    reset_node_stage();
    reset_exec_stage();
    reset_dcache_stage();
  }
  reset_memory();
}

/**************************************************************************************/
/* cmp_cycle: */

void cmp_cycle() {
  cmp_istreams();

  /* Frequency domain checking is inside this function, since it
   * handles both shared cache and memory */
  update_memory();

  cmp_cores();

  /* The dcache prefetcher drains after the dcache stage, so it can only probe a bank
     no demand load wanted this cycle. The MLC and LLC drains are inside
     update_memory(), after their own demand passes and in their own frequency
     domain. */
  pref_update_dcache();

  if (DVFS_ON)
    dvfs_cycle();
  cache_part_update();
}

void cmp_istreams(void) {
  for (uns proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    if (DUMB_CORE_ON && DUMB_CORE == proc_id)
      continue;
    if (sim_done[proc_id])  // Skip finished cores (all modes)
      continue;

    if (freq_is_ready(FREQ_DOMAIN_CORES[proc_id])) {
      cycle_count = freq_cycle_count(FREQ_DOMAIN_CORES[proc_id]);

      set_bp_recovery_info(&cmp_model.bp_recovery_info[proc_id]);
      set_bp_data(&cmp_model.bp_data[proc_id][0]);
      set_thread_data(&cmp_model.thread_data[proc_id]);
      set_map_data(&td->map_data);
      if (cycle_count >= bp_recovery_info->recovery_cycle)
        cmp_recover();
      if (cycle_count >= bp_recovery_info->redirect_cycle) {
        set_icache_stage(&cmp_model.icache_stage[proc_id]);
        ASSERT(proc_id, proc_id == bp_recovery_info->redirect_op->proc_id);
        ASSERT_PROC_ID_IN_ADDR(proc_id, bp_recovery_info->redirect_op->bp_pred_info->pred_npc);
        cmp_redirect();
      }
    }
  }
}

void cmp_cores(void) {
  for (uns proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    if (DUMB_CORE_ON && DUMB_CORE == proc_id)
      continue;
    if (sim_done[proc_id])  // Skip finished cores (all modes)
      continue;

    if (freq_is_ready(FREQ_DOMAIN_CORES[proc_id])) {
      cycle_count = freq_cycle_count(FREQ_DOMAIN_CORES[proc_id]);

      set_bp_recovery_info(&cmp_model.bp_recovery_info[proc_id]);
      cmp_set_all_stages(proc_id);
      cmp_set_all_data(proc_id, 0);

      if (tlb_enabled)
        tlb_begin_cycle(proc_id, cycle_count);

      /* Back-end pipeline */
      update_dcache_stage(&exec->sd);
      update_exec_stage(&node->sd);
      update_node_stage(map->last_sd);
      update_map_stage(idq_stage_get_stage_data());

      if (UOP_CACHE_ENABLE) {
        /* IDQ stage that bridges the front-end and back-end */
        /* This stage can get uops from the uc->sd, cache queue, or decoder. */
        update_idq_stage(dec->last_sd, &uc->sd, uop_queue_stage_get_latest_sd());

        /* Front-end pipiline */
        update_uop_queue_stage(&uc->sd);
      } else {
        update_idq_stage(dec->last_sd, NULL, NULL);
        update_uop_queue_stage(NULL);
      }
      update_decode_stage(&ic->sd);
      update_icache_stage();
      if (tlb_enabled)
        tlb_end_cycle(proc_id, cycle_count);

      /* Decoupled branch prediction and prefetching */
      for (uns8 bp_id = 0; bp_id < NUM_BPS; bp_id++) {
        cmp_set_all_data(proc_id, bp_id);
        update_decoupled_fe(proc_id, bp_id);
        update_fdip(proc_id, bp_id);
      }
      cmp_set_all_data(proc_id, 0);
      update_eip();
      pref_update_icache(proc_id);

      cmp_measure_chip_util();
    }
  }
}

/**************************************************************************************/
/* cmp_debug: */

void cmp_debug() {
  uns8 proc_id;

  for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    cycle_count = freq_cycle_count(FREQ_DOMAIN_CORES[proc_id]);

    // cmp FIXME print out per core information
    FPRINT_LINE(proc_id, GLOBAL_DEBUG_STREAM);
    cmp_set_all_stages(proc_id);
    debug_decoupled_fe();
    debug_icache_stage();
    debug_decode_stage();
    debug_idq_stage();
    debug_map_stage();
    debug_node_stage();
    debug_exec_stage();
    debug_dcache_stage();

    FPRINT_LINE(proc_id, GLOBAL_DEBUG_STREAM);
  }

  debug_memory();
}

/**************************************************************************************/
/* cmp_done: */

void cmp_done() {
  if (PREF_FRAMEWORK_ON)
    pref_done();
  if (DVFS_ON)
    dvfs_done();

  finalize_memory();
  for (uns core = 0; tlb_enabled && core < NUM_CORES; ++core) {
    destroy_list(&cmp_model.dcache_stage[core].translation_wait);
    if (TLB_SHADOW_L1D)
      cache_release_translation_array(&cmp_model.dcache_stage[core].translation_shadow);
  }
  tlb_done();
  for (uns proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    cmp_set_all_stages(proc_id);
  }

  // FIXME prefetchers What should I do for this
  /*
  if (L2L1PREF_ON)
    l2l1_done();
  */
}

/**************************************************************************************/
/* cmp_done: */

void cmp_per_core_done(uns8 proc_id) {
  topdown_done(proc_id);
  stats_per_core_collect(proc_id);
  if (PREF_FRAMEWORK_ON)
    pref_per_core_done(proc_id);
}
/**************************************************************************************/
/* cmp_wake: */

void cmp_wake(Op* src_op, Op* dep_op, uns rdy_bit) {
  /* Make the op independent, if it is dependent on a BOGUS op */

  // cmp: since this function use node and the issue queue, we need to set them properly
  set_node_stage(&cmp_model.node_stage[src_op->proc_id]);
  set_issue_queue(src_op->proc_id);

  ASSERTM(src_op->proc_id, src_op->proc_id == dep_op->proc_id, "src id: %i, dep id: %i\n", src_op->proc_id,
          dep_op->proc_id);
  ASSERTM(dep_op->proc_id, dep_op->proc_id == node->proc_id, "dep id: %i, node id: %i\n", dep_op->proc_id,
          node->proc_id);

  /* Only wake up ops that are in RS */
  if (dep_op->state != OS_IN_RS) {
    /* However, update the rdy_cycle now so that the dependence is
       maintained when the op enters RS. */
    op_set_rdy_cycle(dep_op, MAX2(op_get_rdy_cycle(dep_op), op_get_wake_cycle(src_op)));
    return;
  }

  map_wakeup_action(src_op, dep_op, rdy_bit);

  if (op_sources_not_rdy_is_clear(dep_op) && cycle_count >= op_get_dispatch_cycle(dep_op) && !dep_op->in_rdy_list) {
    _DEBUG(dep_op->proc_id, DEBUG_NODE_STAGE, "Adding to ready list  op_num:%s\n", unsstr64(dep_op->op_num));
    issue_queue_wakeup(dep_op);
  }
}

/**************************************************************************************/
/* cmp_recover: */

void cmp_recover() {
  _DEBUG(bp_recovery_info->proc_id, DEBUG_BP, "Recovery fired op_num:%s at cycle:%s (scheduled:%s)\n",
         unsstr64(bp_recovery_info->recovery_op_num), unsstr64(cycle_count),
         unsstr64(bp_recovery_info->recovery_cycle));
  ASSERT(bp_recovery_info->proc_id, bp_recovery_info->recovery_cycle != MAX_CTR);
  ASSERT(bp_recovery_info->proc_id, bp_recovery_info->proc_id == g_bp_data->proc_id);
  ASSERT(bp_recovery_info->proc_id, bp_recovery_info->proc_id == map_data->proc_id);
  bp_recovery_info->recovery_cycle = MAX_CTR;
  bp_recovery_info->redirect_cycle = MAX_CTR;
  if (PC_PROFILE) {
    Op* rop = bp_recovery_info->recovery_op;
    if (rop && rop->op_pool_valid && rop->unique_num == bp_recovery_info->recovery_unique_num)
      pcprof_recovery(rop);
  }
  cmp_set_all_stages(bp_recovery_info->proc_id);
  for (int bp_id = NUM_BPS - 1; bp_id >= 0; --bp_id) {
    cmp_set_all_data(bp_recovery_info->proc_id, bp_id);
    recover_decoupled_fe(bp_recovery_info->proc_id, bp_id, bp_recovery_info->recovery_cf_type,
                         &bp_recovery_info->recovery_info);
    recover_fdip(bp_recovery_info->proc_id, bp_id);
  }

  topdown_bp_recovery(bp_recovery_info->proc_id, bp_recovery_info->recovery_op);

  reg_file_recover(bp_recovery_info->recovery_op);
  recover_thread(td, bp_recovery_info->recovery_fetch_addr, bp_recovery_info->recovery_op_num,
                 bp_recovery_info->recovery_inst_uid, FALSE);

  recover_icache_stage();
  recover_decode_stage();
  recover_uop_queue_stage();
  recover_idq_stage();
  recover_map_stage();
  recover_lsq();
  recover_issue_queue();
  recover_exec_stage();
  recover_dcache_stage();
  recover_memory();
  recover_node_stage();
}

/**************************************************************************************/
/* cmp_redirect: */

void cmp_redirect() {
  // Scarab no longer supports redirect and instead recovers on BTB misses
  ASSERT(bp_recovery_info->proc_id, 0);
  _DEBUG(bp_recovery_info->proc_id, DEBUG_BP, "Redirect caused by op_num:%s\n",
         unsstr64(bp_recovery_info->redirect_op_num));
  ASSERT(bp_recovery_info->proc_id, bp_recovery_info->redirect_cycle != MAX_CTR);
  bp_recovery_info->redirect_cycle = MAX_CTR;
  bp_recovery_info->redirect_op->btb_pred_info->btb_miss_resolved = TRUE;
  ASSERT_PROC_ID_IN_ADDR(bp_recovery_info->proc_id, bp_recovery_info->redirect_op->bp_pred_info->pred_npc);
  redirect_icache_stage();
}

/**************************************************************************************/
// cmp_retire_hook:  Called right before the op retires

void cmp_retire_hook(Op* op) {
  ft_free_op(op);
}

void warmup_uncore(uns proc_id, Addr addr, Flag write) {
  Addr dummy_line_addr;
  ASSERTM(0, !MLC_PRESENT, "Warmup for MLC not implemented\n");

  Cache* l1_cache = &(cmp_model.memory.uncores[proc_id].l1->cache);
  L1_Data* l1_data = cache_access(l1_cache, addr, &dummy_line_addr, TRUE);
  if (l1_data) {  // hit
    if (write)
      l1_data->dirty = TRUE;
  } else {  // miss
    Addr repl_line_addr;
    Flag repl_line_valid;
    cache_report_miss(l1_cache, proc_id, addr); /* the LLC reports its misses: see memory.c */
    get_next_repl_line(l1_cache, proc_id, addr, &repl_line_addr, &repl_line_valid);
    STAT_EVENT(proc_id, NORESET_L1_FILL);
    STAT_EVENT(proc_id, NORESET_L1_FILL_NONPREF);
    if (repl_line_valid) {
      uns repl_proc_id = get_proc_id_from_cmp_addr(repl_line_addr);
      STAT_EVENT(repl_proc_id, NORESET_L1_EVICT);
      STAT_EVENT(repl_proc_id, NORESET_L1_EVICT_NONPREF);
    }
    l1_data = (L1_Data*)cache_insert(l1_cache, proc_id, addr, &dummy_line_addr, &repl_line_addr);
    l1_data->proc_id = proc_id;
    l1_data->dirty = write;
  }
  if (L1_PART_SHADOW_WARMUP)
    cache_part_l1_warmup(proc_id, addr);
}

/**************************************************************************************/
/* Warm up select microarchitectural structures: BP, icache, dcache,
 * and L1. No wrong path warmup. */

void cmp_warmup(Op* op) {
  uns proc_id = op->proc_id;
  Addr ia = op->inst->instruction_addr;
  Addr va = op->oracle_info.va;
  Addr dummy_line_addr;
  Addr dummy_line_addr2;
  Icache_Data* line_info = NULL;

  // Set FDIP for this core before calling FDIP functions
  set_fdip(proc_id, 0);

  if (tlb_enabled) {
    if (op->bom)
      tlb_warm(proc_id, op->tlb_asid, TLB_FETCH, ia, op->inst->size, ia);
    if (op->uop->mem_type == MEM_LD || op->uop->mem_type == MEM_ST) {
      tlb_warm(proc_id, op->tlb_asid, op->uop->mem_type == MEM_ST ? TLB_STORE : TLB_LOAD, va, op->oracle_info.mem_size,
               ia);
      va = tlb_cache_addr(proc_id, op->tlb_asid, va);
    }
    ia = tlb_cache_addr(proc_id, op->tlb_asid, ia);
  }
  // Warmup caches for instructions
  Icache_Stage* ic = &(cmp_model.icache_stage[proc_id]);
  Cache* icache = &(ic->icache);
  void* ic_data = cache_access(icache, ia, &dummy_line_addr, TRUE);
  if (WP_COLLECT_STATS)
    line_info = (Icache_Data*)cache_access(&ic->icache_line_info, ia, &dummy_line_addr2, TRUE);

  if (ic_data == NULL) {
    warmup_uncore(proc_id, ia, FALSE);
    Addr repl_line_addr;
    ic_data = cache_insert(icache, proc_id, ia, &dummy_line_addr, &repl_line_addr);
    if (WP_COLLECT_STATS) {
      Addr repl_line_addr2;
      line_info = (Icache_Data*)cache_insert(&ic->icache_line_info, proc_id, ia, &dummy_line_addr2, &repl_line_addr2);
      if (repl_line_addr2 && !line_info->read_count[0])
        inc_cnt_unuseful(proc_id, repl_line_addr2);
      line_info->read_count[0] = 0;
    }
  } else {
    if (WP_COLLECT_STATS && FDIP_ENABLE) {
      ASSERT(proc_id, line_info);
      inc_cnt_useful(proc_id, dummy_line_addr, FALSE);
      line_info->read_count[0] += 1;
    }
  }

  // Warmup caches for data
  Flag is_load = op->uop->mem_type == MEM_LD;
  Flag is_store = op->uop->mem_type == MEM_ST;
  if (is_load || is_store) {
    if (tlb_enabled && TLB_SHADOW_L1D) {
      Cache* shadow = &cmp_model.dcache_stage[proc_id].translation_shadow;
      if (!cache_access(shadow, va, &dummy_line_addr, TRUE))
        cache_insert(shadow, proc_id, va, &dummy_line_addr, &dummy_line_addr2);
    }
    Cache* dcache = &(cmp_model.dcache_stage[proc_id].dcache);
    Dcache_Data* dc_data = cache_access(dcache, va, &dummy_line_addr, TRUE);
    if (dc_data) {
      // set some fields to meet expectations of the simulation mode
      if (is_store)
        dc_data->dirty = TRUE;
      dc_data->read_count[0] += is_load;
      dc_data->write_count[0] += is_store;
    } else {
      warmup_uncore(proc_id, va, FALSE);
      Addr repl_line_addr;
      dc_data = (Dcache_Data*)cache_insert(dcache, proc_id, va, &dummy_line_addr, &repl_line_addr);
      if (dc_data->dirty)
        warmup_uncore(proc_id, repl_line_addr, TRUE);
      dc_data->dirty = is_store;
      dc_data->read_count[0] = is_load;
      dc_data->write_count[0] = is_store;
    }
  }

  // Warmup BP for CF instructions
  if (op->uop->cf_type != NOT_CF) {
    Bp_Data* bp_data = &(cmp_model.bp_data[proc_id][0]);
    op->btb_pred_info = NULL;  // reset so bp_predict_btb() can set it (op may be reused)
    bp_predict_btb(bp_data, op);
    if (bp_l0_enabled())
      bp_predict_op(bp_data, op, MAIN_BP, 1, op->inst->instruction_addr, BP_PRED_L0);
    op_select_bp_pred_info(op, BP_PRED_MAIN);
    bp_predict_op(bp_data, op, MAIN_BP, 1, op->inst->instruction_addr, BP_PRED_MAIN);
    bp_btb_post_bp_predict(bp_data, op);  // for next BTB access
    bp_target_known_op(bp_data, op);
    bp_resolve_op(bp_data, op);
    if (op->bp_pred_info->recovery_point == RECOVER_AT_DECODE || op->bp_pred_info->recovery_point == RECOVER_AT_EXEC) {
      bp_recover_op(bp_data, op->uop->cf_type, &op->pred->recovery_info);
    }
    bp_retire_op(bp_data, op);
  }
}

static void cmp_measure_chip_util() {
  Flag chip_busy =
      exec->fus_busy || mem->uncores[exec->proc_id].num_outstanding_l1_accesses > 0 || dc->idle_cycle > cycle_count;
  perf_pred_core_busy(exec->proc_id, chip_busy);
}

void cmp_warm_pte(uns core, Addr pa) {
  Cache* cache = &cmp_model.dcache_stage[core].dcache;
  Addr base, victim;
  if (cache_access(cache, pa, &base, TRUE))
    return;
  warmup_uncore(core, pa, FALSE);
  Dcache_Data* line = (Dcache_Data*)cache_insert(cache, core, pa, &base, &victim);
  if (line->dirty)
    warmup_uncore(core, victim, TRUE);
  memset(line, 0, sizeof(*line));
}
