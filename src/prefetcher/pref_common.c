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
 * File         : pref_common.c
 * Author       : HPS Research Group
 * Date         : 11/30/2004
 * Description  : Common framework for working with prefetchers - less stuff to
 **mess* with
 ***************************************************************************************/

#include <math.h>
#include <strings.h>

#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "debug/debug.param.h"
#include "debug/debug_macros.h"
#include "debug/debug_print.h"

#include "core.param.h"
#include "general.param.h"
#include "memory/memory.param.h"
#include "prefetcher//stream.param.h"
#include "prefetcher/pref.param.h"

#include "libs/cache_lib.h"
#include "libs/hash_lib.h"
#include "libs/list_lib.h"
#include "memory/memory.h"
#include "memory/tlb.h"
#include "prefetcher//pref_stream.h"
#include "prefetcher//pref_stride.h"
#include "prefetcher//pref_stridepc.h"
#include "prefetcher/eip.h"
#include "prefetcher/fdip.h"
#include "prefetcher/l2l1pref.h"
#include "prefetcher/pref_2dc.h"
#include "prefetcher/pref_ghb.h"
#include "prefetcher/pref_markov.h"
#include "prefetcher/pref_phase.h"

#include "cmp_model.h"
#include "dcache_stage.h"
#include "icache_stage.h"
#include "op.h"
#include "statistics.h"
/**************************************************************************************
 * Usage Notes
 *
 *
 **************************************************************************************/

/* Include table of available prefetchers */
#include "prefetcher/pref_table.def"

static int pref_table_size;

/**************************************************************************************/
/* Macros */
#define DEBUG(proc_id, args...) _DEBUG(proc_id, DEBUG_PREF, ##args)

/**************************************************************************************/
/* Global Variables */

extern Memory* mem;
extern Dcache_Stage* dc;

HWP_Common pref;

FILE* PREF_TRACE_OUT;

FILE* PREF_DEGFB_FILE;

static void pref_core_init(HWP_Core* pref_core);
static void pref_polbv_update_on_evict(uns8 pref_proc_id, uns8 evicted_proc_id, Addr evicted_addr);
static void pref_polbv_lookup_on_miss(uns8 proc_id, Addr addr);
static void pref_polbv_update_on_repref(uns8 proc_id, Addr addr);
void pref_feed_back_info_update(uns8 prefetcher_id);
static void pref_parse_level_config(const char* param_name, const char* value, Pref_Train_Level lvl, uns expected_num);

/* Per-(type, training level) instance registry. An instance is declared in a
   --pref_{dcache,mlc,l1}_prefetchers list as a TYPE_<name>,DEST_<level> pair:
   the list fixes which cache level's hits/misses train it, the DEST token
   fixes where its prefetches go. Indexed by hwp_info->id (assigned as the
   pre-sort table index in pref_init; stable across the priority qsort). */
typedef struct Pref_Level_Cfg_struct {
  Flag enabled;
  HWP_Type dest;
} Pref_Level_Cfg;

static Pref_Level_Cfg* pref_level_cfg;  // [pref_table_size][PREF_TRAIN_LEVEL_NUM]

static Pref_Level_Cfg* pref_level_cfg_entry(uns8 id, Pref_Train_Level lvl) {
  return &pref_level_cfg[id * PREF_TRAIN_LEVEL_NUM + lvl];
}
/***************************************************************************************/
/* supporting functions */

int pref_compare_hwp_priority(const void* const a, const void* const b) {
  return (((HWP*)a)->hwp_info->priority - ((HWP*)b)->hwp_info->priority);
}

int pref_compare_prefloadhash(const void* const a, const void* const b) {
  Pref_LoadPCInfo** dataA = (Pref_LoadPCInfo**)a;
  Pref_LoadPCInfo** dataB = (Pref_LoadPCInfo**)b;

  return ((*dataB)->count - (*dataA)->count);
}

void pref_core_init(HWP_Core* pref_core) {
  init_list(&pref_core->dl0req_queue, "PREF DL0", sizeof(Pref_Mem_Req), TRUE);
  init_list(&pref_core->umlc_req_queue, "PREF UMLC", sizeof(Pref_Mem_Req), TRUE);
  init_list(&pref_core->ul1req_queue, "PREF UL1", sizeof(Pref_Mem_Req), TRUE);
}

void pref_init(void) {
  int ii;
  static char* pref_trace_filename = "mem_trace";
  uns8 proc_id;

  if (!PREF_FRAMEWORK_ON)
    return;

  pref.cores_array = (HWP_Core*)calloc(NUM_CORES, sizeof(HWP_Core));
  pref.cores = (HWP_Core**)calloc(NUM_CORES, sizeof(HWP_Core*));
  for (uns proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    pref_core_init(&pref.cores_array[proc_id]);
    pref.cores[proc_id] = &pref.cores_array[PREF_SHARED_QUEUES ? 0 : proc_id];
  }

  // initialize pref_table_size
  pref_table_size = 0;
  while (pref_table[pref_table_size].name != NULL) {
    pref_table_size++;
  }

  for (ii = 0; ii < pref_table_size; ii++) {
    uns8 proc_id;

    pref_table[ii].hwp_info = (HWP_Info*)malloc(sizeof(HWP_Info));
    pref_table[ii].hwp_info->id = ii;

    pref_table[ii].hwp_info->useful_core = (Counter*)calloc(NUM_CORES, sizeof(Counter));
    memset(pref_table[ii].hwp_info->useful_core, 0, sizeof(Counter) * NUM_CORES);
    pref_table[ii].hwp_info->sent_core = (Counter*)calloc(NUM_CORES, sizeof(Counter));
    memset(pref_table[ii].hwp_info->sent_core, 0, sizeof(Counter) * NUM_CORES);
    pref_table[ii].hwp_info->late_core = (Counter*)calloc(NUM_CORES, sizeof(Counter));
    memset(pref_table[ii].hwp_info->late_core, 0, sizeof(Counter) * NUM_CORES);
    pref_table[ii].hwp_info->unused_core = (Counter*)calloc(NUM_CORES, sizeof(Counter));

    pref_table[ii].hwp_info->curr_useful_core = (Counter*)calloc(NUM_CORES, sizeof(Counter));
    memset(pref_table[ii].hwp_info->curr_useful_core, 0, sizeof(Counter) * NUM_CORES);
    pref_table[ii].hwp_info->curr_sent_core = (Counter*)calloc(NUM_CORES, sizeof(Counter));
    memset(pref_table[ii].hwp_info->curr_sent_core, 0, sizeof(Counter) * NUM_CORES);
    pref_table[ii].hwp_info->curr_late_core = (Counter*)calloc(NUM_CORES, sizeof(Counter));
    memset(pref_table[ii].hwp_info->curr_late_core, 0, sizeof(Counter) * NUM_CORES);
    pref_table[ii].hwp_info->curr_unused_core = (Counter*)calloc(NUM_CORES, sizeof(Counter));

    pref_table[ii].hwp_info->dyn_degree_core = (uns*)calloc(NUM_CORES, sizeof(uns));
    for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
      pref_table[ii].hwp_info->dyn_degree_core[proc_id] = 2;
    }

    pref_table[ii].hwp_info->priority = 0;
    pref_table[ii].hwp_info->enabled = FALSE;
  }

  // Parse the per-level instance lists into the registry before any init_func
  // runs: each prefetcher's init queries which of its training levels have an
  // instance and each instance's destination.
  pref_level_cfg = (Pref_Level_Cfg*)calloc(pref_table_size * PREF_TRAIN_LEVEL_NUM, sizeof(Pref_Level_Cfg));
  pref_parse_level_config("pref_dcache_prefetchers", PREF_DCACHE_PREFETCHERS, PREF_TRAIN_LEVEL_DCACHE,
                          PREF_NUM_DCACHE_PREFETCHERS);
  pref_parse_level_config("pref_mlc_prefetchers", PREF_MLC_PREFETCHERS, PREF_TRAIN_LEVEL_UMLC,
                          PREF_NUM_MLC_PREFETCHERS);
  pref_parse_level_config("pref_l1_prefetchers", PREF_L1_PREFETCHERS, PREF_TRAIN_LEVEL_UL1, PREF_NUM_L1_PREFETCHERS);

  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].init_func)
      pref_table[ii].init_func(&pref_table[ii]);
  }
  qsort(pref_table, pref_table_size, sizeof(HWP), pref_compare_hwp_priority);

  if (PREF_TRACE_ON)
    PREF_TRACE_OUT = file_tag_fopen(NULL, pref_trace_filename, "w");

  if (PREF_DEGFB_STATPHASEFILE) {
    PREF_DEGFB_FILE = file_tag_fopen(NULL, "prefdefbstats.out", "w");
  }

  // Feedback directed prefetching

  pref.num_ul1_evicted = 0;

  pref.num_ul1_misses = 0;
  pref.curr_num_ul1_misses = 0;

  if (PREF_POLBV_ON) {
    for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
      pref.cores[proc_id]->pref_polbv_info = (Pref_Polbv_Info*)calloc(PREF_POLBV_SIZE, sizeof(Pref_Polbv_Info));
      memset(pref.cores[proc_id]->pref_polbv_info, 0, sizeof(Pref_Polbv_Info) * PREF_POLBV_SIZE);
    }
  }
  ////////////////////////////////////////

  // Zhuang and Lee's hardware prefetching filter similar to gshare
  if (PREF_HFILTER_ON) {
    for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
      pref.cores[proc_id]->pref_hfilter_pht = (uns8*)malloc(sizeof(uns8) * (0x1 << PREF_HFILTER_INDEX_BITS));
      memset(pref.cores[proc_id]->pref_hfilter_pht, 0, sizeof(uns8) * (0x1 << PREF_HFILTER_INDEX_BITS));
    }
  }

  pref.phase = 0;
}

void pref_per_core_done(uns proc_id) {
  for (uns ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].per_core_done_func) {
      pref_table[ii].per_core_done_func(proc_id);
    }
  }
}

void pref_done(void) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  if (PREF_ANALYZE_LOAD) {
    int ii;
    void** new_array = hash_table_flatten(mem->pref_loadPC_hash, NULL);
    FILE* PREF_LOADPC_FILE = file_tag_fopen(NULL, "pref_loadpc", "w");

    qsort(new_array, mem->pref_loadPC_hash->count, sizeof(void*), pref_compare_prefloadhash);
    // Print To File

    for (ii = 0; ii < mem->pref_loadPC_hash->count; ii++) {
      fprintf(PREF_LOADPC_FILE, "%llx\t%d\n", ((Pref_LoadPCInfo*)new_array[ii])->loadPC,
              ((Pref_LoadPCInfo*)new_array[ii])->count);
    }
  }
  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].done_func) {
      pref_table[ii].done_func();
    }
  }
}

// FIXME LATER
void pref_dl0_miss(Addr line_addr, Addr load_PC) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  if (PREF_DL0_MISS_ON) {
    for (ii = 0; ii < pref_table_size; ii++) {
      if (pref_table[ii].hwp_info->enabled && pref_table[ii].dl0_miss_func &&
          pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_DCACHE)) {
        pref_table[ii].dl0_miss_func(line_addr, load_PC);
      }
    }
  }
}

// FIXME LATER
void pref_dl0_hit(Addr line_addr, Addr load_PC) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  if (PREF_DL0_HIT_ON) {
    for (ii = 0; ii < pref_table_size; ii++) {
      if (pref_table[ii].hwp_info->enabled && pref_table[ii].dl0_hit_func &&
          pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_DCACHE)) {
        pref_table[ii].dl0_hit_func(line_addr, load_PC);
      }
    }
  }
}

void pref_dl0_pref_hit(uns8 proc_id, Addr line_addr, Addr load_PC, uns8 prefetcher_id) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  if (prefetcher_id == 0)
    return;

  pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id]++;

  if (PREF_DL0_HIT_ON) {
    for (ii = 0; ii < pref_table_size; ii++) {
      if (pref_table[ii].hwp_info->enabled && pref_table[ii].dl0_pref_hit &&
          pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_DCACHE)) {
        pref_table[ii].dl0_pref_hit(line_addr, load_PC);
      }
    }
  }
}

void pref_umlc_miss(uns8 proc_id, Addr line_addr, Addr load_PC, uns32 global_hist) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  if (!MLC_PRESENT)
    return;

  // IGNORE BELOW
  if (PREF_TRACE_ON)
    fprintf(PREF_TRACE_OUT, "%s \t %s \t %s \t %s\n", hexstr64s(cycle_count), hexstr64s(load_PC), hexstr64s(line_addr),
            "UMLC_MISS");

  // UPDATE prefpolbv reset entry
  if (PREF_POLBV_ON) {
    pref_polbv_lookup_on_miss(proc_id, line_addr);
  }

  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].umlc_miss_func &&
        pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_UMLC)) {
      pref_table[ii].umlc_miss_func(proc_id, line_addr, load_PC, global_hist);
    }
  }
}

void pref_umlc_hit(uns8 proc_id, Addr line_addr, Addr load_PC, uns32 global_hist) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  if (!MLC_PRESENT)
    return;
  if (PREF_TRACE_ON)
    fprintf(PREF_TRACE_OUT, "%s \t %s \t %s \t %s\n", hexstr64s(cycle_count), hexstr64s(0), hexstr64s(line_addr),
            "UMLC_HIT");

  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].umlc_hit_func &&
        pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_UMLC)) {
      pref_table[ii].umlc_hit_func(proc_id, line_addr, load_PC, global_hist);
    }
  }
}

void pref_umlc_pref_hit_late(uns8 proc_id, Addr line_addr, Addr load_PC, uns32 global_hist, uns8 prefetcher_id) {
  if (!PREF_FRAMEWORK_ON)
    return;
  if (!MLC_PRESENT)
    return;
  if (prefetcher_id == 0)
    return;

  pref_table[prefetcher_id].hwp_info->curr_late_core[proc_id]++;
  pref_umlc_pref_hit(proc_id, line_addr, -1, load_PC, global_hist, prefetcher_id);
}

void pref_umlc_pref_hit(uns8 proc_id, Addr line_addr, Addr load_PC, uns32 global_hist, int lru_position,
                        uns8 prefetcher_id) {
  int ii;
  if (prefetcher_id == 0)
    return;

  if (!PREF_FRAMEWORK_ON)
    return;
  if (!MLC_PRESENT)
    return;

  if (PREF_TRACE_ON)
    fprintf(PREF_TRACE_OUT, "%s \t %s \t %s \t %s\n", hexstr64s(cycle_count), hexstr64s(0), hexstr64s(line_addr),
            "UMLC_PREFHIT");

  pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id]++;

  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].umlc_pref_hit &&
        pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_UMLC)) {
      pref_table[ii].umlc_pref_hit(proc_id, line_addr, load_PC, global_hist);
    }
  }
}

void pref_ul1_miss(uns8 proc_id, Addr line_addr, Addr load_PC, uns32 global_hist) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  if (DUMB_CORE_ON && DUMB_CORE == proc_id)
    return;  // dumb core should not trigger prefetches

  pref.curr_num_ul1_misses++;
  pref.cores[proc_id]->curr_ul1_misses++;

  // IGNORE BELOW
  if (PREF_TRACE_ON)
    fprintf(PREF_TRACE_OUT, "%s \t %s \t %s \t %s\n", hexstr64s(cycle_count), hexstr64s(load_PC), hexstr64s(line_addr),
            "UL1_MISS");

  // UPDATE prefpolbv reset entry
  if (PREF_POLBV_ON) {
    pref_polbv_lookup_on_miss(proc_id, line_addr);
  }

  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].ul1_miss_func &&
        pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_UL1)) {
      pref_table[ii].ul1_miss_func(proc_id, line_addr, load_PC, global_hist);
    }
  }
}

void pref_ul1_hit(uns8 proc_id, Addr line_addr, Addr load_PC, uns32 global_hist) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  if (DUMB_CORE_ON && DUMB_CORE == proc_id)
    return;  // dumb core should not trigger prefetches
  if (PREF_TRACE_ON)
    fprintf(PREF_TRACE_OUT, "%s \t %s \t %s \t %s\n", hexstr64s(cycle_count), hexstr64s(0), hexstr64s(line_addr),
            "UL1_HIT");

  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].ul1_hit_func &&
        pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_UL1)) {
      pref_table[ii].ul1_hit_func(proc_id, line_addr, load_PC, global_hist);
    }
  }
}

void pref_ul1_pref_hit_late(uns8 proc_id, Addr line_addr, Addr load_PC, uns32 global_hist, uns8 prefetcher_id) {
  if (!PREF_FRAMEWORK_ON)
    return;
  if (prefetcher_id == 0)
    return;

  pref_table[prefetcher_id].hwp_info->curr_late_core[proc_id]++;
  pref_ul1_pref_hit(proc_id, line_addr, load_PC, global_hist, -1, prefetcher_id);
  if (PREF_REPORT_PREF_MATCH_AS_MISS)
    pref_ul1_miss(proc_id, line_addr, load_PC, global_hist);
  if (PREF_REPORT_PREF_MATCH_AS_HIT)
    pref_ul1_hit(proc_id, line_addr, load_PC, global_hist);
}

void pref_ul1_pref_hit(uns8 proc_id, Addr line_addr, Addr load_PC, uns32 global_hist, int lru_position,
                       uns8 prefetcher_id) {
  int ii;
  if (prefetcher_id == 0)
    return;

  if (!PREF_FRAMEWORK_ON)
    return;

  if (PREF_TRACE_ON)
    fprintf(PREF_TRACE_OUT, "%s \t %s \t %s \t %s\n", hexstr64s(cycle_count), hexstr64s(0), hexstr64s(line_addr),
            "UL1_PREFHIT");

  pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id]++;

  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].ul1_pref_hit &&
        pref_hwp_instance_enabled(&pref_table[ii], PREF_TRAIN_LEVEL_UL1)) {
      pref_table[ii].ul1_pref_hit(proc_id, line_addr, load_PC, global_hist);
    }
  }
}

void pref_ul1_cache_fill(uns8 proc_id, Addr fill_addr, Flag prefetch, Addr evicted_addr, uns32 metadata) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].ul1_cache_fill) {
      pref_table[ii].ul1_cache_fill(proc_id, fill_addr, prefetch, evicted_addr, metadata);
    }
  }
}

void pref_umlc_cache_fill(uns8 proc_id, Addr fill_addr, Flag prefetch, Addr evicted_addr, uns32 metadata) {
  int ii;
  if (!PREF_FRAMEWORK_ON)
    return;
  for (ii = 0; ii < pref_table_size; ii++) {
    if (pref_table[ii].hwp_info->enabled && pref_table[ii].umlc_cache_fill) {
      pref_table[ii].umlc_cache_fill(proc_id, fill_addr, prefetch, evicted_addr, metadata);
    }
  }
}

/* How many prefetcher ids an uns8 prefetcher_id names. */
#define PREF_ID_NUM (UINT8_MAX + 1)

/* Prefetcher instances whose prefetches go to dest; each gets (latency + 1) *
   PREF_QUEUE_PER_CYCLE entries in dest's queue. */
static uns pref_num_to(HWP_Type dest) {
  uns n = 0;
  for (int id = 0; id < pref_table_size; id++)
    for (int lvl = 0; lvl < PREF_TRAIN_LEVEL_NUM; lvl++) {
      Pref_Level_Cfg* cfg = pref_level_cfg_entry(id, lvl);
      n += cfg->enabled && cfg->dest == dest;
    }
  return MAX2(n, 1);
}

/* Appends a candidate to a level's queue, the level's lookup pipeline. A prefetcher inserts
   at most PREF_INSERT_PER_CYCLE a cycle at a level, and the queue holds (latency + 1) *
   PREF_QUEUE_PER_CYCLE entries per prefetcher sending to it (the icache's holds
   PREF_ICACHE_QUEUE_SIZE); further candidates are dropped.
   With PREF_RETRY a blocked head also holds the queue until it drains. */
static Flag pref_queue_add(List* q, HWP_Type dest, uns latency, Pref_Mem_Req* req, Stat_Enum full_stat) {
  /* Per core, level and prefetcher: the cycle of its last insertion and how many it made then. */
  static Counter cand_cycle[MAX_NUM_PROCS][PREF_TO_NUM][PREF_ID_NUM];
  static uns cand_count[MAX_NUM_PROCS][PREF_TO_NUM][PREF_ID_NUM];
  Counter* last = &cand_cycle[req->proc_id][dest][req->prefetcher_id];
  uns* count = &cand_count[req->proc_id][dest][req->prefetcher_id];
  if (*last != cycle_count) {
    *last = cycle_count;
    *count = 0;
  }
  if (*count >= PREF_INSERT_PER_CYCLE) {
    STAT_EVENT_ALL(full_stat);
    return FALSE;
  }
  uns size = dest == PREF_TO_ICACHE ? PREF_ICACHE_QUEUE_SIZE : (latency + 1) * PREF_QUEUE_PER_CYCLE * pref_num_to(dest);
  if (q->count >= (int)size) {
    STAT_EVENT_ALL(full_stat);
    return FALSE;
  }
  (*count)++;
  *(Pref_Mem_Req*)dl_list_add_tail(q) = *req;
  return TRUE;
}

Flag pref_addto_dl0req_queue(uns8 proc_id, Addr line_index, uns8 prefetcher_id) {
  if (!line_index)  // addr = 0
    return TRUE;
  /* Its dcache lookup resolves after the dcache's latency; a miss then only goes down. */
  Pref_Mem_Req req = {.proc_id = proc_id,
                      .line_addr = line_index << LOG2(DCACHE_LINE_SIZE),
                      .line_index = line_index,
                      .prefetcher_id = prefetcher_id,
                      .rdy_cycle = cycle_count + DCACHE_CYCLES};
  return pref_queue_add(&pref.cores[proc_id]->dl0req_queue, PREF_TO_DCACHE, DCACHE_CYCLES, &req,
                        PREF_DL0REQ_QUEUE_FULL);
}

/* An instruction prefetch (FDIP per branch predictor, or EIP) to the icache. It only matches
   the tags, without the data read, so its lookup takes one cycle less than a demand's. */
Flag pref_addto_icache_queue(uns8 proc_id, Addr line_addr, uns8 bp_id, Mem_Req_Type type, Flag off_path,
                             Flag conf_off_path, uns32 ghist) {
  return pref_addto_icache_queue_asid(proc_id, tlb_enabled ? tlb_current_asid(proc_id) : 0, line_addr, bp_id, type,
                                      off_path, conf_off_path, ghist);
}

Flag pref_addto_icache_queue_asid(uns8 proc_id, uns asid, Addr line_addr, uns8 bp_id, Mem_Req_Type type, Flag off_path,
                                  Flag conf_off_path, uns32 ghist) {
  Addr pa = line_addr;
  if (tlb_enabled && !tlb_prefetch_addr(proc_id, asid, TLB_FETCH, line_addr, &pa))
    return TRUE;
  return pref_queue_icache_lines(proc_id, line_addr, pa, bp_id, type, off_path, conf_off_path, ghist);
}

Flag pref_queue_icache_lines(uns8 proc_id, Addr va, Addr pa, uns8 bp_id, Mem_Req_Type type, Flag off_path,
                             Flag conf_off_path, uns32 ghist) {
  Pref_Mem_Req req = {.proc_id = proc_id,
                      .virtual_line = va & ~(Addr)(ICACHE_LINE_SIZE - 1),
                      .line_addr = pa & ~(Addr)(ICACHE_LINE_SIZE - 1),
                      .global_hist = ghist,
                      .prefetcher_id = bp_id,
                      .rdy_cycle = cycle_count + ICACHE_LATENCY - 1,
                      .type = type,
                      .off_path = off_path,
                      .conf_off_path = conf_off_path};
  return pref_queue_add(&cmp_model.icache_stage[proc_id].pref_queue, PREF_TO_ICACHE, ICACHE_LATENCY - 1, &req,
                        PREF_ICREQ_QUEUE_FULL);
}

Flag pref_addto_umlc_req_queue(uns8 proc_id, Addr line_index, uns8 prefetcher_id) {
  if (!line_index)  // addr = 0
    return TRUE;
  /* Its MLC lookup resolves after the MLC's latency, as a demand's does. */
  Pref_Mem_Req req = {.proc_id = proc_id,
                      .line_addr = line_index << LOG2(DCACHE_LINE_SIZE),
                      .line_index = line_index,
                      .prefetcher_id = prefetcher_id,
                      .rdy_cycle = freq_cycle_count(FREQ_DOMAIN_L1) + MLC_CYCLES};
  return pref_queue_add(&pref.cores[proc_id]->umlc_req_queue, PREF_TO_UMLC, MLC_CYCLES, &req, PREF_UMLC_REQ_QUEUE_FULL);
}

Flag pref_addto_ul1req_queue(uns8 proc_id, Addr line_index, uns8 prefetcher_id) {
  return pref_addto_ul1req_queue_set(proc_id, line_index, prefetcher_id, 0, 0, 0, FALSE);
}

Flag pref_addto_ul1req_queue_set(uns8 proc_id, Addr line_index, uns8 prefetcher_id, uns distance, Addr loadPC,
                                 uns32 global_hist, Flag bw) {
  if (!line_index)  // addr = 0
    return TRUE;
  /* Its LLC lookup resolves after the LLC's latency, as a demand's does. */
  Pref_Mem_Req req = {.proc_id = proc_id,
                      .line_addr = line_index << LOG2(DCACHE_LINE_SIZE),
                      .line_index = line_index,
                      .prefetcher_id = prefetcher_id,
                      .distance = distance,
                      .loadPC = loadPC,
                      .global_hist = global_hist,
                      .bw_limited = bw,
                      .rdy_cycle = freq_cycle_count(FREQ_DOMAIN_L1) + L1_CYCLES};
  return pref_queue_add(&pref.cores[proc_id]->ul1req_queue, PREF_TO_UL1, L1_CYCLES, &req, PREF_UL1REQ_QUEUE_FULL);
}

Flag pref_hwp_instance_enabled(const HWP* hwp, Pref_Train_Level lvl) {
  return pref_level_cfg_entry(hwp->hwp_info->id, lvl)->enabled;
}

HWP_Type pref_hwp_instance_dest(const HWP* hwp, Pref_Train_Level lvl) {
  ASSERT(0, pref_hwp_instance_enabled(hwp, lvl));
  return pref_level_cfg_entry(hwp->hwp_info->id, lvl)->dest;
}

Flag pref_hwp_enabled(const HWP* hwp) {
  for (uns lvl = 0; lvl < PREF_TRAIN_LEVEL_NUM; lvl++) {
    if (pref_hwp_instance_enabled(hwp, (Pref_Train_Level)lvl))
      return TRUE;
  }
  return FALSE;
}

static int pref_find_hwp_by_name(const char* name) {
  for (int ii = 0; ii < pref_table_size; ii++) {
    if (!strcasecmp(pref_table[ii].name, name))
      return ii;
  }
  return -1;
}

/* Parse one --pref_<level>_prefetchers list (comma-separated
   TYPE_<name>,DEST_<level> pairs, e.g. "TYPE_STRIDE,DEST_DCACHE,TYPE_STREAM,DEST_L1")
   into the registry for training level `lvl`. Same consumer-tokenized string-param
   idiom as rs_sizes. Asserts on unknown tokens, a duplicate type within the level
   (the static per-level hook APIs allow one instance per type per level), and a
   pair count that contradicts the level's --pref_num_*_prefetchers value. */
static void pref_parse_level_config(const char* param_name, const char* value, Pref_Train_Level lvl, uns expected_num) {
  uns num_pairs = 0;
  // The pref_num_* param is the authority for how many instances this level
  // runs: 0 disables the level outright (its list, e.g. one inherited from an
  // architecture PARAMS file, is ignored), so configs can turn a level off
  // without having to clear the list string.
  if (expected_num == 0)
    return;
  if (value && *value) {
    char* buf = strdup(value);
    char* tok = strtok(buf, ", ");
    while (tok) {
      ASSERTM(0, !strncasecmp(tok, "TYPE_", 5), "%s: expected TYPE_<prefetcher> token, got '%s'\n", param_name, tok);
      int id = pref_find_hwp_by_name(tok + 5);
      ASSERTM(0, id >= 0, "%s: unknown prefetcher type '%s'\n", param_name, tok);
      char* dest_tok = strtok(NULL, ", ");
      ASSERTM(0, dest_tok && !strncasecmp(dest_tok, "DEST_", 5),
              "%s: TYPE_%s must be followed by DEST_DCACHE, DEST_MLC, or DEST_L1\n", param_name, pref_table[id].name);
      HWP_Type dest = PREF_TO_UL1;
      if (!strcasecmp(dest_tok + 5, "DCACHE")) {
        dest = PREF_TO_DCACHE;
      } else if (!strcasecmp(dest_tok + 5, "MLC")) {
        dest = PREF_TO_UMLC;
      } else if (!strcasecmp(dest_tok + 5, "L1")) {
        dest = PREF_TO_UL1;
      } else {
        ASSERTM(0, FALSE, "%s: unknown destination '%s' (use DEST_DCACHE, DEST_MLC, or DEST_L1)\n", param_name,
                dest_tok);
      }
      Pref_Level_Cfg* cfg = pref_level_cfg_entry((uns8)id, lvl);
      ASSERTM(0, !cfg->enabled, "%s: duplicate TYPE_%s (one instance per type per training level)\n", param_name,
              pref_table[id].name);
      cfg->enabled = TRUE;
      cfg->dest = dest;
      num_pairs++;
      tok = strtok(NULL, ", ");
    }
    free(buf);
  }
  ASSERTM(0, num_pairs == expected_num, "%s configures %u prefetcher(s) but the matching pref_num param says %u\n",
          param_name, num_pairs, expected_num);
}

/* Route a prefetch to the destination level named by `dest` -- the single choke
   point that turns a HWP_Type into the matching per-level request queue. The UL1
   path uses the rich _set enqueue so distance/loadPC/global_hist/bw survive; DL0
   and UMLC enqueues do not carry those (unchanged from before). */
Flag pref_addto_dest_req_queue_set(uns8 proc_id, HWP_Type dest, Addr line_index, uns8 prefetcher_id, uns distance,
                                   Addr loadPC, uns32 global_hist, Flag bw) {
  pref_feed_back_info_update(prefetcher_id);
  switch (dest) {
    case PREF_TO_DCACHE:
      return pref_addto_dl0req_queue(proc_id, line_index, prefetcher_id);
    case PREF_TO_UMLC:
      return pref_addto_umlc_req_queue(proc_id, line_index, prefetcher_id);
    case PREF_TO_UL1:
      return pref_addto_ul1req_queue_set(proc_id, line_index, prefetcher_id, distance, loadPC, global_hist, bw);
    default:
      ASSERTM(proc_id, FALSE, "pref_addto_dest_req_queue_set: unhandled destination %d\n", (int)dest);
      return FALSE;
  }
}

Flag pref_addto_dest_req_queue(uns8 proc_id, HWP_Type dest, Addr line_index, uns8 prefetcher_id) {
  return pref_addto_dest_req_queue_set(proc_id, dest, line_index, prefetcher_id, 0, 0, 0, FALSE);
}

/* A prefetch candidate looks its target cache up through a read port of the line's bank,
   after the cache's demands have taken theirs. A bank with no port left, a hit, or no free
   MSHR drops it. */
Pref_Issue_Result pref_issue(uns8 proc_id, Destination dest, Addr line_addr, Mem_Req_Type type, uns line_size,
                             uns delay, Flag (*fill)(Mem_Req*), Pref_Req_Info* info) {
  Flag hit = FALSE;
  /* An icache prefetch's hit refreshes the line, as FDIP's probe of the fetch path always has.
     The icache lookup and the MSHR lookup happen together: with no bank port, a line already in
     the icache's MSHR file (which the icache would have missed) still merges this cycle. */
  if (!mem_pref_probe(proc_id, dest, line_addr, dest == DEST_ICACHE, &hit) &&
      !(dest == DEST_ICACHE && model->mem == MODEL_MEM && mshr_line(mem_core_file(proc_id, type), line_addr)))
    return PREF_ISSUE_BANK_BUSY;
  if (hit)
    return PREF_ISSUE_HIT;
  /* Without a memory model there is nothing to send to. */
  if (model->mem != MODEL_MEM)
    return PREF_ISSUE_NEW;
  switch (new_mem_req(type, proc_id, line_addr, line_size, delay, NULL, fill, unique_count, info)) {
    case SUCCESS_NEW:
      return PREF_ISSUE_NEW;
    case SUCCESS_MERGED:
      return PREF_ISSUE_MERGED;
    default:
      return PREF_ISSUE_NO_MSHR;
  }
}

/* After the level's demands: the head entries whose lookup latency has passed are handled
   in order, each once. One whose bank port is taken, that hits, or that finds no MSHR is
   dropped; a miss becomes a mem_req, born one level down, holding an MSHR at the level
   that missed. Runs in the level's frequency domain, since a bank port is claimed against
   that domain's cycle_count. */
static void pref_drain_queue(uns proc_id, List* q, Destination dest) {
  uns line_size = 0, delay = 0;
  Flag (*fill)(Mem_Req*) = NULL;
  Stat_Enum drop_stat = 0, sent_stat = 0, stall_stat = 0, bank_stat = 0;
  switch (dest) {
    case DEST_ICACHE:
      line_size = ICACHE_LINE_SIZE;
      fill = instr_fill_line;
      drop_stat = PREF_ICREQ_QUEUE_HIT_DROP;
      sent_stat = PREF_ICREQ_QUEUE_SENTREQ;
      stall_stat = PREF_ICREQ_SEND_QUEUE_STALL;
      bank_stat = PREF_ICREQ_BANK_DROP;
      break;
    case DEST_DCACHE:
      line_size = DCACHE_LINE_SIZE;
      delay = 1;
      fill = dcache_fill_line;
      drop_stat = PREF_DL0REQ_QUEUE_HIT_DROP;
      sent_stat = PREF_DL0REQ_QUEUE_SENTREQ;
      stall_stat = PREF_DL0REQ_SEND_QUEUE_STALL;
      bank_stat = PREF_DL0REQ_BANK_DROP;
      break;
    case DEST_MLC:
      line_size = MLC_LINE_SIZE;
      drop_stat = PREF_UMLC_REQ_QUEUE_HIT_DROP;
      sent_stat = PREF_UMLC_REQ_QUEUE_SENTREQ;
      stall_stat = PREF_UMLC_REQ_SEND_QUEUE_STALL;
      bank_stat = PREF_UMLC_REQ_BANK_DROP;
      break;
    case DEST_L1:
      line_size = L1_LINE_SIZE;
      drop_stat = PREF_UL1REQ_QUEUE_HIT_DROP;
      sent_stat = PREF_UL1REQ_QUEUE_SENTREQ;
      stall_stat = PREF_UL1REQ_SEND_QUEUE_STALL;
      bank_stat = PREF_UL1REQ_BANK_DROP;
      break;
    default:
      printf("%s: unexpected destination %d\n", __func__, dest);
      ASSERT(proc_id, FALSE);
  }

  for (List_Entry *e = q->head, *next; e; e = next) {
    next = e->next;
    Pref_Mem_Req* pf = (Pref_Mem_Req*)&e->data;
    /* With PREF_SHARED_QUEUES every core's prefetches are in core 0's queue: serve each from its own core. */
    uns8 pf_proc_id = pf->proc_id;
    ASSERT(proc_id, PREF_SHARED_QUEUES || proc_id == pf_proc_id);
    ASSERT(pf_proc_id, pf_proc_id == pf->line_addr >> 58);
    if (cycle_count < pf->rdy_cycle)
      break;

    Flag icache = dest == DEST_ICACHE;
    Pref_Req_Info info = {0};
    if (icache) {
      /* An instruction prefetch carries its path and history, not data-prefetcher info. */
      info.fdip_off_path = pf->off_path;
      info.fdip_ghist = pf->global_hist;
      info.dest = dest;
      info.probed = TRUE;
    } else {
      info.prefetcher_id = pf->prefetcher_id;
      info.distance = pf->distance;
      info.loadPC = pf->loadPC;
      info.global_hist = pf->global_hist;
      info.bw_limited = pf->bw_limited;
      info.dest = dest;
      info.probed = TRUE;
    }
    Flag blocked = FALSE; /* no bank port or MSHR this cycle */
    Pref_Issue_Result result =
        pref_issue(pf_proc_id, dest, pf->line_addr, icache ? pf->type : MRT_DPRF, line_size, delay, fill, &info);
    switch (result) {
      case PREF_ISSUE_BANK_BUSY:
        STAT_EVENT(pf_proc_id, bank_stat);
        blocked = TRUE;
        break;
      case PREF_ISSUE_HIT:
        STAT_EVENT(pf_proc_id, drop_stat);
        break;
      case PREF_ISSUE_NO_MSHR:
        STAT_EVENT(0, stall_stat);
        blocked = TRUE;
        break;
      default:
        STAT_EVENT(0, sent_stat);
    }
    if (blocked && PREF_RETRY)
      break; /* the head retries next cycle; the rest wait behind it */
    if (icache && pf->prefetcher_id == EIP_PREF_ID)
      eip_pref_issued(pf->line_addr, result == PREF_ISSUE_NEW || result == PREF_ISSUE_MERGED);
    else if (icache)
      fdip_pref_issued(pf_proc_id, pf->prefetcher_id, pf->virtual_line, pf->off_path, pf->conf_off_path, result);
    q->current = e;
    dl_list_remove_current(q);
  }
}

void pref_warmup_drain(uns8 proc_id, void (*ul1_fill)(const Pref_Mem_Req*)) {
  if (!PREF_FRAMEWORK_ON)
    return;
  HWP_Core* core = pref.cores[proc_id]; /* with PREF_SHARED_QUEUES, every core's queues */
  for (List_Entry* e = core->ul1req_queue.head; e; e = e->next)
    ul1_fill((const Pref_Mem_Req*)&e->data);
  clear_list(&core->ul1req_queue);
  clear_list(&core->umlc_req_queue);
  clear_list(&core->dl0req_queue);
}

void pref_warmup_done(void) {
  if (!PREF_FRAMEWORK_ON)
    return;
  pref_stream_warmup_done();
}

/* The icache queue, after the cycle's demand fetch and FDIP walk. */
void pref_update_icache(uns8 proc_id) {
  pref_drain_queue(proc_id, &cmp_model.icache_stage[proc_id].pref_queue, DEST_ICACHE);
}

/* With PREF_ICACHE_FLUSH_ON_RECOVERY a recovery squashes the icache queue's lookups in
   flight, as it does the fetch's. */
void pref_flush_icache(uns8 proc_id) {
  if (!PREF_ICACHE_FLUSH_ON_RECOVERY)
    return;
  List* q = &cmp_model.icache_stage[proc_id].pref_queue;
  INC_STAT_EVENT(proc_id, PREF_ICREQ_RECOVERY_FLUSH, q->count);
  for (List_Entry* e = q->head; e; e = e->next)
    if (((Pref_Mem_Req*)&e->data)->prefetcher_id == EIP_PREF_ID)
      eip_pref_issued(((Pref_Mem_Req*)&e->data)->line_addr, FALSE);
  clear_list(q);
}

/* MLC and LLC queues, after their demand lookups. */
void pref_update_levels(void) {
  if (!PREF_FRAMEWORK_ON)
    return;
  if (PREF_HFILTER_ON && PREF_HFILTER_RESET_ENABLE && cycle_count % PREF_HFILTER_RESET_INTERVAL == 0)
    pref_hfilter_pht_reset();
  for (uns proc_id = 0; proc_id < (PREF_SHARED_QUEUES ? 1 : NUM_CORES); proc_id++) {
    if (MLC_PRESENT)
      pref_drain_queue(proc_id, &pref.cores[proc_id]->umlc_req_queue, DEST_MLC);
    pref_drain_queue(proc_id, &pref.cores[proc_id]->ul1req_queue, DEST_L1);
  }
}

/* The dcache queue, after the dcache stage. */
void pref_update_dcache(void) {
  if (!PREF_FRAMEWORK_ON)
    return;
  for (uns proc_id = 0; proc_id < (PREF_SHARED_QUEUES ? 1 : NUM_CORES); proc_id++)
    pref_drain_queue(proc_id, &pref.cores[proc_id]->dl0req_queue, DEST_DCACHE);
}

// Per-prefetch send bookkeeping shared by the UL1 and UMLC send paths: bump the
// prefetcher's sent counter and, under PREF_DHAL, adjust its dynamic degree from
// the recent useful/sent ratio. Touches only per-prefetcher counters, so it is
// the same regardless of which cache level the prefetch targeted.
static inline void pref_sent_update_degree(uns8 proc_id, uns8 prefetcher_id) {
  pref_table[prefetcher_id].hwp_info->curr_sent_core[proc_id]++;

  // IGNORE PREF_DHAL
  if (pref_table[prefetcher_id].hwp_info->curr_sent_core[proc_id] == PREF_DHAL_SENTTHRESH && PREF_DHAL) {
    if (pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id] > PREF_DHAL_USETHRESH_MAX) {
      // INC
      if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] < PREF_DHAL_MAXDEG)
        pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]++;
    } else if (pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id] < PREF_DHAL_USETHRESH_MIN2) {
      if (pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id] < PREF_DHAL_USETHRESH_MIN1) {
        // FAST DEC
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 8)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] =
              pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] / 2;
        else
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] = 4;
      } else {
        // DEC
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 4)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
      }
    }
    // reset the counts.
    pref_table[prefetcher_id].hwp_info->curr_sent_core[proc_id] = 0;
    pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id] = 0;
  }
}

// A prefetch missed its target cache and went out on the bus. Charge the send
// to the counters for the level it fills (dest), then run the shared sent /
// PREF_DHAL degree update. Prefetches are created targeting DEST_MLC (umlc
// queue) or DEST_L1 (ul1 queue; dl0/dcache prefetches re-issue here on a dcache
// miss). DEST_NONE also reaches here: when a demand matches an in-flight
// prefetch, mem_adjust_matching_request demotes the prefetch's destination via
// MIN2(dest, demand_dest=DEST_NONE) -> DEST_NONE, and the bus-out path still
// sends it as a prefetch (req->demand_match_prefetch). Charge those to L1, the
// level closest to the core (matches the pre-split pref_ul1sent() behavior).
// Any other destination is unexpected; default asserts so a new dest is caught.
void pref_sent(uns8 proc_id, Addr addr, uns8 prefetcher_id, Destination dest) {
  if (!PREF_FRAMEWORK_ON)
    return;
  if (prefetcher_id == 0)
    return;

  if (PREF_POLBV_ON) {
    // UPDATE prefpolbv reset entry
    pref_polbv_update_on_repref(proc_id, addr);
  }

  switch (dest) {
    case DEST_MLC:
      STAT_EVENT_ALL(PREF_MLC_TOTAL_SENT);
      STAT_EVENT(proc_id, CORE_PREF_MLC_SENT);
      break;
    case DEST_DCACHE:
      STAT_EVENT_ALL(PREF_DCACHE_TOTAL_SENT);
      STAT_EVENT(proc_id, CORE_PREF_DCACHE_SENT);
      break;
    case DEST_L1:
    case DEST_NONE:  // demand-matched prefetch demoted to DEST_NONE; count at L1
      STAT_EVENT_ALL(PREF_L1_TOTAL_SENT);
      STAT_EVENT(proc_id, CORE_PREF_L1_SENT);
      break;
    default:  // DEST_ICACHE/MEM never reach the send path; catch new dests
      ASSERTM(proc_id, FALSE, "pref_sent: unhandled prefetch destination %d\n", dest);
      break;
  }

  pref_sent_update_degree(proc_id, prefetcher_id);
}

#define COOK_HIST_BITS(hist, len, untouched) ((uns32)(hist) >> (32 - (len) + (untouched)) << (untouched))
#define COOK_ADDR_BITS(addr, len, shift) (((uns32)(addr) >> (shift)) & (N_BIT_MASK((len))))

inline void pref_evictline_used(uns8 proc_id, Addr addr, Addr loadPC, uns32 global_hist) {
  if (!PREF_FRAMEWORK_ON)
    return;

  if (PREF_HFILTER_ON) {
    uns32 cooked_hist = COOK_HIST_BITS(global_hist, PREF_HFILTER_INDEX_BITS, 0);
    uns32 cooked_addr = PREF_HFILTER_USE_PC ? COOK_ADDR_BITS(loadPC, PREF_HFILTER_INDEX_BITS, 0)
                                            : COOK_ADDR_BITS(addr, PREF_HFILTER_INDEX_BITS, LOG2(L1_LINE_SIZE));
    uns32 pht_index = cooked_hist ^ cooked_addr;

    pref.cores[proc_id]->pref_hfilter_pht[pht_index] = SAT_DEC(pref.cores[proc_id]->pref_hfilter_pht[pht_index], 0);
  }
}

inline void pref_evictline_notused(uns8 proc_id, Addr addr, Addr loadPC, uns32 global_hist, uns8 prefetcher_id) {
  if (!PREF_FRAMEWORK_ON)
    return;
  STAT_EVENT(proc_id, PREF_UNUSED_EVICT);
  if (prefetcher_id)
    pref_table[prefetcher_id].hwp_info->curr_unused_core[proc_id]++;

  if (PREF_HFILTER_ON) {
    uns32 cooked_hist = COOK_HIST_BITS(global_hist, PREF_HFILTER_INDEX_BITS, 0);
    uns32 cooked_addr = PREF_HFILTER_USE_PC ? COOK_ADDR_BITS(loadPC, PREF_HFILTER_INDEX_BITS, 0)
                                            : COOK_ADDR_BITS(addr, PREF_HFILTER_INDEX_BITS, LOG2(L1_LINE_SIZE));
    uns32 pht_index = cooked_hist ^ cooked_addr;

    pref.cores[proc_id]->pref_hfilter_pht[pht_index] = SAT_INC(pref.cores[proc_id]->pref_hfilter_pht[pht_index], 3);
  }
}

inline Flag pref_hfilter_pred_useless(uns8 proc_id, Addr addr, Addr loadPC, uns32 global_hist) {
  if (!PREF_FRAMEWORK_ON)
    return FALSE;

  ASSERT(0, PREF_HFILTER_ON);

  Flag useless;
  uns32 cooked_hist = COOK_HIST_BITS(global_hist, PREF_HFILTER_INDEX_BITS, 0);
  uns32 cooked_addr = PREF_HFILTER_USE_PC ? COOK_ADDR_BITS(loadPC, PREF_HFILTER_INDEX_BITS, 0)
                                          : COOK_ADDR_BITS(addr, PREF_HFILTER_INDEX_BITS, LOG2(L1_LINE_SIZE));
  uns32 pht_index = cooked_hist ^ cooked_addr;

  useless = (pref.cores[proc_id]->pref_hfilter_pht[pht_index] >= PREF_HFILTER_PRED_USELESS_THRES);

  return useless;
}

void pref_hfilter_pht_reset(void) {
  uns8 proc_id;

  for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    memset(pref.cores[proc_id]->pref_hfilter_pht, 0, sizeof(uns8) * (0x1 << PREF_HFILTER_INDEX_BITS));
  }
}

inline void pref_ul1evict(uns8 proc_id, Addr addr) {
  if (!PREF_FRAMEWORK_ON)
    return;

  pref.num_ul1_evicted++;
}

inline void pref_ul1evictOnPF(uns8 pref_proc_id, uns8 evicted_proc_id, Addr addr) {
  if (!PREF_FRAMEWORK_ON)
    return;

  if (PREF_POLBV_ON) {
    pref_polbv_update_on_evict(pref_proc_id, evicted_proc_id, addr);
  }
}

void pref_polbv_update_on_evict(uns8 pref_proc_id, uns8 evicted_proc_id, Addr evicted_addr) {
  Addr line_index;
  uns index;
  ASSERT(pref_proc_id, PREF_POLBV_ON);

  line_index = (evicted_addr >> LOG2(DCACHE_LINE_SIZE));
  index = ((line_index >> LOG2(PREF_POLBV_SIZE)) ^ line_index) & LOG2(PREF_POLBV_SIZE);

  pref.cores[pref_proc_id]->pref_polbv_info[index].proc_id = evicted_proc_id;
  pref.cores[pref_proc_id]->pref_polbv_info[index].pollution = TRUE;
}

void pref_polbv_lookup_on_miss(uns8 proc_id, Addr addr) {
  Addr line_index;
  uns index;
  uns8 proc_id_tmp;

  ASSERT(proc_id, PREF_POLBV_ON);
  line_index = (addr >> LOG2(DCACHE_LINE_SIZE));
  index = ((line_index >> LOG2(PREF_POLBV_SIZE)) ^ line_index) & LOG2(PREF_POLBV_SIZE);

  for (proc_id_tmp = 0; proc_id_tmp < NUM_CORES; proc_id_tmp++) {
    if (pref.cores[proc_id_tmp]->pref_polbv_info[index].proc_id == proc_id) {
      if (pref.cores[proc_id_tmp]->pref_polbv_info[index].pollution == TRUE) {
        pref.cores[proc_id_tmp]->curr_pfpol++;
        pref.cores[proc_id_tmp]->pref_polbv_info[index].pollution = FALSE;
        STAT_EVENT(proc_id_tmp, PREF_PFPOL);
      }
    }
  }
}

void pref_polbv_update_on_repref(uns8 proc_id, Addr addr) {
  Addr line_index;
  uns index;
  uns8 proc_id_tmp;

  ASSERT(proc_id, PREF_POLBV_ON);
  line_index = (addr >> LOG2(DCACHE_LINE_SIZE));
  index = ((line_index >> LOG2(PREF_POLBV_SIZE)) ^ line_index) & LOG2(PREF_POLBV_SIZE);

  for (proc_id_tmp = 0; proc_id_tmp < NUM_CORES; proc_id_tmp++) {
    if (pref.cores[proc_id_tmp]->pref_polbv_info[index].proc_id == proc_id) {
      pref.cores[proc_id_tmp]->pref_polbv_info[index].pollution = FALSE;
    }
  }
}

void pref_feed_back_info_update(uns8 prefetcher_id) {
  static Counter prev_num_ul1_evicted = 0;

  if (PREF_UPDATE_INTERVAL != 0 && (pref.num_ul1_evicted - prev_num_ul1_evicted >= PREF_UPDATE_INTERVAL)) {
    float acc, timely, pol;
    uns8 proc_id;

    prev_num_ul1_evicted = pref.num_ul1_evicted;

    for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
      if (pref_table[prefetcher_id].hwp_info->curr_sent_core[proc_id]) {
        pref_table[prefetcher_id].hwp_info->useful_core[proc_id] =
            (0.5 * pref_table[prefetcher_id].hwp_info->useful_core[proc_id]) +
            (0.5 * pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id]);
        pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id] = 0;

        pref_table[prefetcher_id].hwp_info->sent_core[proc_id] =
            (0.5 * pref_table[prefetcher_id].hwp_info->sent_core[proc_id]) +
            (0.5 * pref_table[prefetcher_id].hwp_info->curr_sent_core[proc_id]);
        pref_table[prefetcher_id].hwp_info->curr_sent_core[proc_id] = 0;

        pref.cores[proc_id]->pfpol = (0.5 * pref.cores[proc_id]->pfpol) + (0.5 * pref.cores[proc_id]->curr_pfpol);
        pref.cores[proc_id]->curr_pfpol = 0;

        pref_table[prefetcher_id].hwp_info->late_core[proc_id] =
            (0.5 * pref_table[prefetcher_id].hwp_info->late_core[proc_id]) +
            (0.5 * pref_table[prefetcher_id].hwp_info->curr_late_core[proc_id]);
        pref_table[prefetcher_id].hwp_info->curr_late_core[proc_id] = 0;

        pref_table[prefetcher_id].hwp_info->unused_core[proc_id] =
            (0.5 * pref_table[prefetcher_id].hwp_info->unused_core[proc_id]) +
            (0.5 * pref_table[prefetcher_id].hwp_info->curr_unused_core[proc_id]);
        pref_table[prefetcher_id].hwp_info->curr_unused_core[proc_id] = 0;

        pref.cores[proc_id]->ul1_misses =
            (0.5 * pref.cores[proc_id]->ul1_misses) + (0.5 * pref.cores[proc_id]->curr_ul1_misses);
        pref.cores[proc_id]->curr_ul1_misses = 0;

        pref.num_ul1_misses = pref.curr_num_ul1_misses;

        pref.cores[proc_id]->update_acc = TRUE;

        acc = pref_get_accuracy(proc_id, prefetcher_id);
        pol = pref_get_ul1pollution(proc_id);
        timely = pref_get_timeliness(proc_id, prefetcher_id);

        if (acc > 0.9) {
          STAT_EVENT(proc_id, PREF_ACC_1);
        } else if (acc > 0.8) {
          STAT_EVENT(proc_id, PREF_ACC_2);
        } else if (acc > 0.7) {
          STAT_EVENT(proc_id, PREF_ACC_3);
        } else if (acc > 0.6) {
          STAT_EVENT(proc_id, PREF_ACC_4);
        } else if (acc > 0.5) {
          STAT_EVENT(proc_id, PREF_ACC_5);
        } else if (acc > 0.4) {
          STAT_EVENT(proc_id, PREF_ACC_6);
        } else if (acc > 0.3) {
          STAT_EVENT(proc_id, PREF_ACC_7);
        } else if (acc > 0.2) {
          STAT_EVENT(proc_id, PREF_ACC_8);
        } else if (acc > 0.1) {
          STAT_EVENT(proc_id, PREF_ACC_9);
        } else {
          STAT_EVENT(proc_id, PREF_ACC_10);
        }

        if (timely > 0.9) {
          STAT_EVENT(proc_id, PREF_TIMELY_1);
        } else if (timely > 0.8) {
          STAT_EVENT(proc_id, PREF_TIMELY_2);
        } else if (timely > 0.7) {
          STAT_EVENT(proc_id, PREF_TIMELY_3);
        } else if (timely > 0.6) {
          STAT_EVENT(proc_id, PREF_TIMELY_4);
        } else if (timely > 0.5) {
          STAT_EVENT(proc_id, PREF_TIMELY_5);
        } else if (timely > 0.4) {
          STAT_EVENT(proc_id, PREF_TIMELY_6);
        } else if (timely > 0.3) {
          STAT_EVENT(proc_id, PREF_TIMELY_7);
        } else if (timely > 0.2) {
          STAT_EVENT(proc_id, PREF_TIMELY_8);
        } else if (timely > 0.1) {
          STAT_EVENT(proc_id, PREF_TIMELY_9);
        } else {
          STAT_EVENT(proc_id, PREF_TIMELY_10);
        }

        if (pol > 0.5) {
          STAT_EVENT(proc_id, PREF_POL_1);
        } else if (pol > 0.40) {
          STAT_EVENT(proc_id, PREF_POL_2);
        } else if (pol > 0.25) {
          STAT_EVENT(proc_id, PREF_POL_3);
        } else if (pol > 0.10) {
          STAT_EVENT(proc_id, PREF_POL_4);
        } else if (pol > 0.05) {
          STAT_EVENT(proc_id, PREF_POL_5);
        } else if (pol > 0.01) {
          STAT_EVENT(proc_id, PREF_POL_6);
        } else if (pol > 0.0075) {
          STAT_EVENT(proc_id, PREF_POL_7);
        } else if (pol > 0.005) {
          STAT_EVENT(proc_id, PREF_POL_8);
        } else if (pol > 0.001) {
          STAT_EVENT(proc_id, PREF_POL_9);
        } else {
          STAT_EVENT(proc_id, PREF_POL_10);
        }
      }
    }
    pref.curr_num_ul1_misses = 0;
  }
}

// This function says whether you want to increase/decrease the degree.
// Use only with UPDATE.
HWP_DynAggr pref_get_degfb(uns8 proc_id, uns8 prefetcher_id) {
  HWP_DynAggr ret = AGGR_STAY;
  if (pref.cores[proc_id]->update_acc) {
    pref.cores[proc_id]->update_acc = FALSE;
    float acc = pref_get_accuracy(proc_id, prefetcher_id);
    float timely = pref_get_timeliness(proc_id, prefetcher_id);
    float pol = pref_get_ul1pollution(proc_id);

    STAT_EVENT(proc_id, PREF_UPDATE_COUNT);

    if (PREF_DEGFB_USEONLYLATE) {
      if (timely > PREF_TIMELY_THRESH) {  // NOT TIMELY
        ret = AGGR_INC;
        STAT_EVENT(proc_id, PREF_ACC1_HT_LP);
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] < PREF_MAX_DEGFB)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]++;
      } else if (timely < PREF_TIMELY_THRESH_2) {  // TOO TIMELY... go down
        ret = AGGR_DEC;
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
      }
    } else if (PREF_DEGFB_USEONLYPOL) {
      if (pol > PREF_POL_THRESH_1) {
        ret = AGGR_DEC;
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
      } else if (pol < PREF_POL_THRESH_2) {
        ret = AGGR_INC;
        STAT_EVENT(proc_id, PREF_ACC1_HT_LP);
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] < PREF_MAX_DEGFB)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]++;
      }
    } else if (acc > PREF_ACC_THRESH_1) {
      if (PREF_DEGFB_USEONLYACC) {
        ret = AGGR_INC;
        STAT_EVENT(proc_id, PREF_ACC1_HT_LP);
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] < PREF_MAX_DEGFB)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]++;
      } else if (timely < PREF_TIMELY_THRESH) {
        if (pol > PREF_POLPF_THRESH) {  // TIMELY WITH HIGH POL
          STAT_EVENT(proc_id, PREF_ACC1_HT_HP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        } else {  // TIMELY WITH LOW POL
          STAT_EVENT(proc_id, PREF_ACC1_HT_LP);
          ret = AGGR_STAY;
        }
      } else {
        if (pol > PREF_POLPF_THRESH) {  // NOT TIMELY WITH HIGH POL
          STAT_EVENT(proc_id, PREF_ACC1_LT_HP);
          ret = AGGR_INC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] < PREF_MAX_DEGFB)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]++;
        } else {  // NOT TIMELY WITH LOW POL
          STAT_EVENT(proc_id, PREF_ACC1_LT_LP);
          ret = AGGR_INC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] < PREF_MAX_DEGFB)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]++;
        }
      }
    } else if (acc > PREF_ACC_THRESH_2) {
      if (PREF_DEGFB_USEONLYACC) {
        ret = AGGR_STAY;
        STAT_EVENT(proc_id, PREF_ACC2_HT_LP);
      } else if (timely < PREF_TIMELY_THRESH) {
        if (pol > PREF_POLPF_THRESH) {  // TIMELY WITH HIGH POL
          STAT_EVENT(proc_id, PREF_ACC2_HT_HP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        } else {  // TIMELY WITH LOW POL
          STAT_EVENT(proc_id, PREF_ACC2_HT_LP);
          ret = AGGR_STAY;
        }
      } else {
        if (pol > PREF_POLPF_THRESH) {  // NOT TIMELY WITH HIGH POL
          STAT_EVENT(proc_id, PREF_ACC2_LT_HP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        } else {  // NOT TIMELY WITH LOW POL
          STAT_EVENT(proc_id, PREF_ACC2_LT_LP);
          ret = AGGR_INC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] < PREF_MAX_DEGFB)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]++;
        }
      }
    } else if (acc > PREF_ACC_THRESH_3) {
      if (PREF_DEGFB_USEONLYACC) {
        STAT_EVENT(proc_id, PREF_ACC3_HT_LP);
        ret = AGGR_DEC;
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
      } else if (timely < PREF_TIMELY_THRESH) {
        if (pol > PREF_POLPF_THRESH) {  // TIMELY WITH HIGH POL
          STAT_EVENT(proc_id, PREF_ACC3_HT_HP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        } else {  // TIMELY WITH LOW POL
          STAT_EVENT(proc_id, PREF_ACC3_HT_LP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;

          // ret = AGGR_STAY; // MAYBE DEC for B/W
        }
      } else {
        if (pol > PREF_POLPF_THRESH) {  // NOT TIMELY WITH HIGH POL
          STAT_EVENT(proc_id, PREF_ACC3_LT_HP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        } else {  // NOT TIMELY WITH LOW POL
          STAT_EVENT(proc_id, PREF_ACC3_LT_LP);
          ret = AGGR_STAY;
        }
      }
    } else {
      if (PREF_DEGFB_USEONLYACC) {
        STAT_EVENT(proc_id, PREF_ACC4_HT_LP);
        ret = AGGR_DEC;
        if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
          pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
      } else if (timely < PREF_TIMELY_THRESH) {
        if (pol > PREF_POLPF_THRESH) {  // TIMELY WITH HIGH POL
          STAT_EVENT(proc_id, PREF_ACC4_HT_HP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        } else {  // TIMELY WITH LOW POL
          STAT_EVENT(proc_id, PREF_ACC4_HT_LP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        }
      } else {
        if (pol > PREF_POLPF_THRESH) {  // NOT TIMELY WITH HIGH POL
          STAT_EVENT(proc_id, PREF_ACC4_LT_HP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        } else {  // NOT TIMELY WITH LOW POL
          STAT_EVENT(proc_id, PREF_ACC4_LT_LP);
          ret = AGGR_DEC;
          if (pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id] > 0)
            pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]--;
        }
      }
    }

    STAT_EVENT(proc_id, PREF_DISTANCE_1 + pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id]);

    pref.phase++;
    if (PREF_DEGFB_STATPHASEFILE) {
      fprintf(PREF_DEGFB_FILE, "%d   %d\n", pref_table[prefetcher_id].hwp_info->dyn_degree_core[proc_id], pref.phase);
    }
  }

  return ret;
}

/* Of the prefetches whose fate is known: used (or late), or evicted unused. Counting
   each when it resolves keeps a window's accuracy free of prefetches still in flight. */
float pref_get_accuracy(uns8 proc_id, uns8 prefetcher_id) {
  HWP_Info* info = pref_table[prefetcher_id].hwp_info;
  Counter useful = PREF_UPDATE_INTERVAL != 0 ? info->useful_core[proc_id] : info->curr_useful_core[proc_id];
  Counter unused = PREF_UPDATE_INTERVAL != 0 ? info->unused_core[proc_id] : info->curr_unused_core[proc_id];
  Counter min_resolved = PREF_UPDATE_INTERVAL != 0 ? 20 : 100;
  return useful + unused > min_resolved ? (float)useful / (float)(useful + unused) : 1.0;
}

float pref_get_timeliness(uns8 proc_id, uns8 prefetcher_id) {
  float timely = 0.0;
  if (PREF_UPDATE_INTERVAL != 0) {
    timely = (pref_table[prefetcher_id].hwp_info->useful_core[proc_id] > 100)
                 ? ((float)pref_table[prefetcher_id].hwp_info->late_core[proc_id] /
                    (float)pref_table[prefetcher_id].hwp_info->useful_core[proc_id])
                 : 1.0;
  } else {
    timely = (pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id] > 100)
                 ? ((float)pref_table[prefetcher_id].hwp_info->curr_late_core[proc_id] /
                    (float)pref_table[prefetcher_id].hwp_info->curr_useful_core[proc_id])
                 : 1.0;
  }
  return timely;
}

float pref_get_ul1pollution(uns8 proc_id) {
  float pol;
  if (PREF_UPDATE_INTERVAL != 0) {
    // CMP I changed this one with unified total num of misses
    pol = (float)pref.cores[proc_id]->pfpol / (float)(pref.num_ul1_misses);
  } else {
    pol = (((pref.cores[proc_id]->curr_ul1_misses) > 1000)
               ? ((float)pref.cores[proc_id]->curr_pfpol / (float)(pref.cores[proc_id]->curr_ul1_misses))
               : 0.0);
  }

  return pol;
}

// BE

void pref_req_drop_process(uns8 proc_id, uns8 prefetcher_id) {
  ASSERT(0, PREF_FRAMEWORK_ON);
  ASSERT(0, prefetcher_id);

  if (pref_table[prefetcher_id].hwp_info->curr_sent_core != 0)
    pref_table[prefetcher_id].hwp_info->curr_sent_core[proc_id]--;
}

void tlb_direct_iprefetch(uns core, Addr va) {
  Addr pa = va;
  if (!tlb_enabled || tlb_prefetch_addr(core, tlb_current_asid(core), TLB_FETCH, va, &pa))
    new_mem_req(MRT_IPRF, core, pa, ICACHE_LINE_SIZE, 0, NULL, instr_fill_line, unique_count, 0);
}
