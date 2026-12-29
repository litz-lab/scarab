/* Copyright 2020 HPS/SAFARI Research Groups
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is furnished to do
 * so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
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
 * File         : memory/mem_warmup.c
 * Description  : functional warmup (--warmup) of the cache hierarchy
 *
 * The timing model moves lines with memory requests through bank ports, MSHRs and
 * writeback files; warmup has no time, so this file applies the same placement rules
 * directly to the caches. Each rule names the code it mirrors -- change them together.
 *
 * Each level is exclusive or not on its own (#749): the MLC of the dcache
 * (mem_exclusive_mlc_dcache), the MLC of the icache (mem_exclusive_mlc_icache) and the LLC
 * of the MLC (mem_exclusive_l1); --exclusive_caches sets all three.
 *
 * Demand miss at L0 (icache/dcache), looked up MLC then LLC:
 *  - A level that is not exclusive inserts the fill (fill_inserts_at_l1/fill_inserts_at_mlc),
 *    LLC first, and an LLC hit fills a non-exclusive MLC too (fill_mlc in
 *    mem_process_l1_hit_access). An exclusive level inserts nothing on the way up
 *    (EXCL_FILL_SKIPPED_LLC/_MLC).
 *  - A hit at an exclusive level takes the line away and its dirty bit moves up, except
 *    that a dirty line going to the icache keeps its lower copy (mem_invalidate_on_promote).
 *  - An exclusive LLC that holds the line keeps it rather than the MLC gaining a copy
 *    (EXCL_FILL_DUP_SKIPPED_MLC in mlc_fill_line): only the kept dirty icache case.
 * L0 victim: the dcache writes back a dirty victim, and a clean one too when the MLC is
 *   exclusive of it (dcache_fill_get_cacheline); the icache demotes a victim only when the
 *   MLC is exclusive of it (icache_demote_victim). Both go to the MLC, or to the LLC
 *   without one (new_mem_dc_wb_req, mem_ic_wb_file).
 * MLC victim: a dirty one, or any one when the LLC is exclusive, goes to the LLC
 *   (mlc_fill_line).
 * LLC victim: leaves the chip; nothing to warm.
 * Writeback arriving at a level: a hit marks the line dirty (mem_process_*_hit_access);
 *   a miss inserts it, unless, with an exclusive LLC, the other uncore level holds it,
 *   which then takes the dirty bit (the dup checks in mlc_fill_line/l1_fill_line).
 *
 * Replacement state: the MLC and LLC count demand misses at lookup (mem_report_miss), as
 *   DRRIP's PSEL needs; inserts there do not count as misses (repl_miss_by_report).
 * Not warmed here: prefetchers, the L1/dcache prefetch caches (they take only prefetch
 * and off-path fills), and write-through levels (asserted off).
 ***************************************************************************************/

#include "memory/mem_warmup.h"

#include <string.h>

#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "memory/memory.param.h"
#include "prefetcher/pref.param.h"

#include "libs/cache_lib.h"
#include "memory/cache_part.h"
#include "memory/memory.h"
#include "prefetcher/pref_common.h"

#include "cmp_model.h"
#include "freq.h"
#include "statistics.h"

typedef enum {
  WARM_MLC,
  WARM_LLC
} Warm_Level;

static inline Cache* warm_cache(uns proc_id, Warm_Level level) {
  return level == WARM_MLC ? &cmp_model.memory.uncores[proc_id].mlc->cache
                           : &cmp_model.memory.uncores[proc_id].l1->cache;
}

/* The level an L0 victim goes down to. */
static inline Warm_Level warm_below_l0(void) {
  return MLC_PRESENT ? WARM_MLC : WARM_LLC;
}

/* Whether a level is exclusive of the level above it for this kind of line. */
static inline Flag warm_exclusive(Warm_Level level, Flag is_inst) {
  if (level == WARM_LLC)
    return mem_exclusive_l1();
  return is_inst ? mem_exclusive_mlc_icache() : mem_exclusive_mlc_dcache();
}

static void warm_writeback(uns proc_id, Warm_Level level, Addr addr, Flag dirty);

/* Insert a line that is not at this level, sending its victim down first. Returns the new line. */
static L1_Data* warm_uncore_insert(uns proc_id, Warm_Level level, Addr addr, Flag dirty, Flag is_pref) {
  Cache* cache = warm_cache(proc_id, level);
  Addr line_addr, repl_line_addr;
  Flag repl_line_valid;
  L1_Data* victim = (L1_Data*)get_next_repl_line(cache, proc_id, addr, &repl_line_addr, &repl_line_valid);
  Flag victim_dirty = repl_line_valid && victim->dirty;
  uns repl_proc_id = repl_line_valid ? get_proc_id_from_cmp_addr(repl_line_addr) : proc_id;
  if (repl_line_valid && level == WARM_LLC) {
    STAT_EVENT(repl_proc_id, NORESET_L1_EVICT);
    if (!victim->prefetch)
      STAT_EVENT(repl_proc_id, NORESET_L1_EVICT_NONPREF);
    else
      STAT_EVENT(repl_proc_id, victim->seen_prefetch ? NORESET_L1_EVICT_PREF_USED : NORESET_L1_EVICT_PREF_UNUSED);
  }
  if (level == WARM_LLC) {
    STAT_EVENT(proc_id, NORESET_L1_FILL);
    STAT_EVENT(proc_id, is_pref ? NORESET_L1_FILL_PREF : NORESET_L1_FILL_NONPREF);
  }
  /* cache_insert evicts the victim chosen above: nothing touched this cache in between. */
  Addr victim_addr = repl_line_addr;
  L1_Data* data = (L1_Data*)cache_insert(cache, proc_id, addr, &line_addr, &repl_line_addr);
  memset(data, 0, sizeof(L1_Data));
  data->proc_id = proc_id;
  data->dirty = dirty;
  data->prefetch = is_pref;
  if (level == WARM_LLC)
    pref_ul1_cache_fill(proc_id, line_addr, is_pref, repl_line_valid ? victim_addr : 0, 0);
  /* Send the MLC victim down only now that it has left the MLC: memory.c queues it as a writeback
     request that reaches the LLC after the fill, and warm_writeback's exclusive duplicate check
     would otherwise find the victim itself still in the MLC and drop it. */
  if (repl_line_valid && level == WARM_MLC && (victim_dirty || mem_exclusive_l1()))
    warm_writeback(repl_proc_id, WARM_LLC, victim_addr, victim_dirty);
  return data;
}

/* A writeback (dirty) or a clean demotion arriving at an uncore level. */
static void warm_writeback(uns proc_id, Warm_Level level, Addr addr, Flag dirty) {
  Addr line_addr;
  if (level == WARM_LLC && L1_PART_SHADOW_WARMUP)
    cache_part_l1_warmup(proc_id, addr);
  L1_Data* line = (L1_Data*)cache_access(warm_cache(proc_id, level), addr, &line_addr, TRUE);
  if (line) {
    line->dirty |= dirty;
    return;
  }
  if (mem_exclusive_l1() && MLC_PRESENT) {
    Warm_Level other = level == WARM_MLC ? WARM_LLC : WARM_MLC;
    L1_Data* dup = (L1_Data*)cache_access(warm_cache(proc_id, other), addr, &line_addr, FALSE);
    if (dup) {
      dup->dirty |= dirty;
      return;
    }
  }
  warm_uncore_insert(proc_id, level, addr, dirty, FALSE);
}

/* A demand hit below L0. Returns the dirty bit the line brings up. */
static Flag warm_promote(uns proc_id, Warm_Level level, L1_Data* line, Addr addr, Flag is_inst) {
  if (!warm_exclusive(level, is_inst) || !EXCLUSIVE_PROMOTE_INVALIDATE)
    return FALSE;
  Flag dirty = line->dirty;
  if (dirty && is_inst)
    return FALSE; /* the icache has nowhere to carry the dirty bit: the lower copy stays */
  Addr line_addr;
  cache_invalidate(warm_cache(proc_id, level), addr, &line_addr);
  return dirty;
}

/* The PC of the demand being warmed: the detailed model gives it to the prefetchers it trains. */
static Addr warm_load_pc;

/* The prefetchers keep time in cycle_count (stream recency, the queues' per-cycle insert limit),
   which warmup leaves at 0. memory.c runs them on the uncore's clock, which warmup does advance
   (one step per instruction), so they run on it here too. */
static Counter warm_saved_cycle_count;
static inline void warm_uncore_clock_on(void) {
  warm_saved_cycle_count = cycle_count;
  cycle_count = freq_cycle_count(FREQ_DOMAIN_L1);
}
static inline void warm_uncore_clock_off(void) {
  cycle_count = warm_saved_cycle_count;
}

/* The data prefetchers train on the demands that reach their level, as memory.c trains them
   (a demand request carries no global history there either). */
static inline Flag warm_trains_pref(Flag is_inst) {
  return PREF_FRAMEWORK_ON && !PREF_ORACLE_TRAIN_ON && (!is_inst || PREF_I_TOGETHER);
}

/* A demand miss at L0 looked up below it. Returns the dirty bit the line brings up. */
static Flag warm_uncore_demand(uns proc_id, Addr addr, Mem_Req_Type type) {
  Addr line_addr;
  Flag is_inst = type == MRT_IFETCH;
  Flag train = type != MRT_PTW && warm_trains_pref(is_inst);
  /* the request's address: the L0 line */
  Addr req_addr = addr & ~(Addr)((is_inst ? ICACHE_LINE_SIZE : DCACHE_LINE_SIZE) - 1);
  if (MLC_PRESENT) {
    L1_Data* mlc_line = (L1_Data*)cache_access(warm_cache(proc_id, WARM_MLC), addr, &line_addr, TRUE);
    if (mlc_line) {
      if (train)
        pref_umlc_hit(proc_id, req_addr, warm_load_pc, 0);
      return warm_promote(proc_id, WARM_MLC, mlc_line, addr, is_inst);
    }
    cache_report_miss(warm_cache(proc_id, WARM_MLC), proc_id, addr);
    if (train)
      pref_umlc_miss(proc_id, req_addr, warm_load_pc, 0);
  }
  if (L1_PART_SHADOW_WARMUP)
    cache_part_l1_warmup(proc_id, addr);
  L1_Data* llc_line = (L1_Data*)cache_access(warm_cache(proc_id, WARM_LLC), addr, &line_addr, TRUE);
  if (llc_line) {
    if (type != MRT_PTW && llc_line->prefetch && !llc_line->seen_prefetch) {
      llc_line->seen_prefetch = TRUE;
      pref_ul1_pref_hit(proc_id, req_addr, llc_line->pref_loadPC, llc_line->global_hist, -1, llc_line->prefetcher_id);
    }
    if (train)
      pref_ul1_hit(proc_id, req_addr, warm_load_pc, 0);
    Flag dirty = warm_promote(proc_id, WARM_LLC, llc_line, addr, is_inst);
    /* A copy the exclusive LLC kept (a dirty line going to the icache) stays the only one below. */
    if (MLC_PRESENT && !warm_exclusive(WARM_MLC, is_inst) &&
        !(mem_exclusive_l1() && cache_access(warm_cache(proc_id, WARM_LLC), addr, &line_addr, FALSE)))
      warm_uncore_insert(proc_id, WARM_MLC, addr, FALSE, FALSE);
    return dirty;
  }
  cache_report_miss(warm_cache(proc_id, WARM_LLC), proc_id, addr);
  if (train)
    pref_ul1_miss(proc_id, req_addr, warm_load_pc, 0);
  if (!warm_exclusive(WARM_LLC, is_inst))
    warm_uncore_insert(proc_id, WARM_LLC, addr, FALSE, FALSE);
  if (MLC_PRESENT && !warm_exclusive(WARM_MLC, is_inst))
    warm_uncore_insert(proc_id, WARM_MLC, addr, FALSE, FALSE);
  return FALSE;
}

/* The prefetches that training queued, filled at once (warmup has no timing). An LLC prefetch
   goes as pref_drain_queue and l1_fill_line take it: one that hits the LLC is dropped without
   touching its recency, one whose line an exclusive LLC finds in the MLC is dropped at the fill,
   and any other goes out on the bus and fills the LLC as a prefetched line. MLC and dcache
   prefetches (no shipped config has them) train their prefetcher but are not filled. */
static void warm_pref_fill(const Pref_Mem_Req* pf) {
  uns proc_id = pf->proc_id;
  Addr line_addr;
  if (cache_access(warm_cache(proc_id, WARM_LLC), pf->line_addr, &line_addr, FALSE))
    return;
  pref_sent(proc_id, pf->line_addr, pf->prefetcher_id, DEST_L1);
  if (mem_exclusive_l1() && MLC_PRESENT &&
      cache_access(warm_cache(proc_id, WARM_MLC), pf->line_addr, &line_addr, FALSE))
    return;
  L1_Data* data = warm_uncore_insert(proc_id, WARM_LLC, pf->line_addr, FALSE, TRUE);
  data->prefetcher_id = pf->prefetcher_id;
  data->pref_distance = pf->distance;
  data->pref_loadPC = pf->loadPC;
  data->global_hist = pf->global_hist;
}

static void mem_warmup_asserts(void) {
  ASSERTM(0, !MLC_WRITE_THROUGH && !L1_WRITE_THROUGH, "WARMUP does not model write-through caches\n");
}

Flag mem_warmup_icache(uns proc_id, Addr ia, Addr* line_addr) {
  mem_warmup_asserts();
  Cache* icache = &cmp_model.icache_stage[proc_id].icache;
  Addr repl_line_addr;
  if (cache_access(icache, ia, line_addr, TRUE))
    return TRUE;

  warm_load_pc = ia;
  warm_uncore_clock_on();
  warm_uncore_demand(proc_id, ia, MRT_IFETCH);
  if (mem_exclusive_mlc_icache()) {
    Flag repl_line_valid;
    get_next_repl_line(icache, proc_id, ia, &repl_line_addr, &repl_line_valid);
    if (repl_line_valid)
      warm_writeback(get_proc_id_from_cmp_addr(repl_line_addr), warm_below_l0(), repl_line_addr, FALSE);
  }
  cache_insert(icache, proc_id, ia, line_addr, &repl_line_addr);
  pref_warmup_drain(proc_id, warm_pref_fill);
  warm_uncore_clock_off();
  return FALSE;
}

/* A PTE uses the data hierarchy, but does not count as an application load or train prefetchers. */
static void warm_dcache(uns proc_id, Addr addr, Mem_Req_Type type, Addr pc) {
  mem_warmup_asserts();
  const Flag is_store = type == MRT_DSTORE;
  const Flag is_load = type == MRT_DFETCH;
  Cache* dcache = &cmp_model.dcache_stage[proc_id].dcache;
  Addr line_addr, repl_line_addr;
  Dcache_Data* data = (Dcache_Data*)cache_access(dcache, addr, &line_addr, TRUE);
  if (data) {
    data->dirty |= is_store;
    data->read_count[0] += is_load;
    data->write_count[0] += is_store;
    return;
  }

  warm_load_pc = pc;
  warm_uncore_clock_on();
  Flag dirty_up = warm_uncore_demand(proc_id, addr, type);
  Flag repl_line_valid;
  Dcache_Data* victim = (Dcache_Data*)get_next_repl_line(dcache, proc_id, addr, &repl_line_addr, &repl_line_valid);
  if (repl_line_valid && (victim->dirty || mem_exclusive_mlc_dcache()))
    warm_writeback(get_proc_id_from_cmp_addr(repl_line_addr), warm_below_l0(), repl_line_addr, victim->dirty);
  data = (Dcache_Data*)cache_insert(dcache, proc_id, addr, &line_addr, &repl_line_addr);
  memset(data, 0, sizeof(Dcache_Data));
  data->dirty = dirty_up || is_store;
  data->read_count[0] = is_load;
  data->write_count[0] = is_store;
  pref_warmup_drain(proc_id, warm_pref_fill);
  warm_uncore_clock_off();
}

void mem_warmup_dcache(uns proc_id, Addr va, Flag is_store, Addr pc) {
  warm_dcache(proc_id, va, is_store ? MRT_DSTORE : MRT_DFETCH, pc);
}

void mem_warmup_pte(uns proc_id, Addr pa) {
  warm_dcache(proc_id, pa, MRT_PTW, 0);
}

/**************************************************************************************/
/* mem_warmup_check */

/* Every valid line of src that is also at dst, other than an icache line whose lower copy
   is dirty (warm_promote keeps those). */
static uns count_shared_lines(Cache* src, Cache* dst, Flag src_is_icache) {
  uns shared = 0;
  for (uns set = 0; set < src->num_sets; set++) {
    for (uns way = 0; way < src->assoc; way++) {
      Cache_Entry* e = &src->entries[set][way];
      if (!e->valid)
        continue;
      Addr line_addr;
      L1_Data* lower = (L1_Data*)cache_access(dst, e->base, &line_addr, FALSE);
      if (lower && !(src_is_icache && lower->dirty))
        shared++;
    }
  }
  return shared;
}

/* The pairs of levels that may not share a line: a level exclusive of the one above, and an
   L0 and the LLC when every level between them is exclusive. A clean MLC victim demoted
   into an exclusive LLC can still sit in a dcache the MLC is not exclusive of
   (EXCL_FILL_DUP_L0_LLC), so that pair is checked only when both levels are exclusive. */
void mem_warmup_check(void) {
  if (!EXCLUSIVE_PROMOTE_INVALIDATE)
    return;
  for (uns proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    Cache* dcache = &cmp_model.dcache_stage[proc_id].dcache;
    Cache* icache = &cmp_model.icache_stage[proc_id].icache;
    Cache* llc = warm_cache(proc_id, WARM_LLC);
    Cache* mlc = MLC_PRESENT ? warm_cache(proc_id, WARM_MLC) : NULL;
    const Flag excl_d = mem_exclusive_mlc_dcache(), excl_i = mem_exclusive_mlc_icache(), excl_l1 = mem_exclusive_l1();
    uns shared = 0;
    if (mlc) {
      if (excl_d)
        shared += count_shared_lines(dcache, mlc, FALSE);
      if (excl_i)
        shared += count_shared_lines(icache, mlc, TRUE);
      if (excl_l1)
        shared += count_shared_lines(mlc, llc, FALSE);
    }
    if (excl_l1 && (!mlc || excl_d))
      shared += count_shared_lines(dcache, llc, FALSE);
    if (excl_l1 && (!mlc || excl_i))
      shared += count_shared_lines(icache, llc, TRUE);
    ASSERTM(proc_id, shared == 0, "Exclusive hierarchy: %u lines at two levels after warmup\n", shared);
  }
}
