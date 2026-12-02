/***************************************************************************************
 * File         : pc_profile.c
 * Description  : Per-load-PC miss profiler (CSE 220 Lab 4, measurement only).
 *
 * For every load PC it counts, after warmup:
 *   - retired on-path executions (the access stream, in program order)
 *   - on-path dcache load misses (same point as the DCACHE_MISS stat)
 *   - demand-load MLC misses (MRT_DFETCH requests entering the MLC MSHR)
 *   - unique byte addresses accessed, unique lines missed at each level
 *   - access-pattern evidence over the access stream:
 *       constant  : delta == 0
 *       next_line : line delta == +1
 *       stride    : the most common non-zero byte delta (Misra-Gries, a lower bound)
 *       indirect  : the address registers carry a value loaded by a different PC
 *       ptr_chase : the address registers carry a value loaded by the same PC
 * Address sources are tracked by register dataflow at rename: each register remembers
 * the nearest load whose value flowed into it (through any number of ALU ops). Only a
 * load within PCP_SRC_WINDOW ops counts, so a base pointer loaded once and then only
 * incremented (p++ over an array) is not mistaken for an indirect access.
 ***************************************************************************************/

#include "pc_profile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "isa/isa_macros.h"
#include "libs/hash_lib.h"

#include "core.param.h"
#include "general.param.h"
#include "memory/memory.param.h"
#include "op.h"
#include "sim.h"

#define PCP_MG_K 16          // Misra-Gries candidates for the most common delta
#define PCP_SRC_WINDOW 512   // max op distance from the producing load (about one ROB)

typedef struct {
  Addr pc;
  Counter acc;
  Counter dc_miss;
  Counter mlc_miss;
  Counter uniq_addr;
  Counter uniq_dc_line;
  Counter uniq_mlc_line;
  Addr last_va;
  Flag has_last;
  Counter n_delta;
  Counter n_const;
  Counter n_next_line;
  Counter n_indirect;
  Counter n_ptr_chase;
  int64 mg_delta[PCP_MG_K];
  Counter mg_count[PCP_MG_K];
  Addr src_pc_cand;  // Boyer-Moore majority vote over the producer load PCs
  Counter src_pc_votes;
} Pcp_Entry;

// Exact set of (pc, addr) pairs, open addressing with linear probing
typedef struct {
  Addr* pc;
  Addr* addr;
  uns64 cap;
  uns64 count;
} Pcp_Set;

static Flag pcp_inited = FALSE;
static Hash_Table pcp_table;
static Pcp_Set set_addr, set_dc_line, set_mlc_line;
static Addr reg_src_pc[NUM_REG_IDS];        // nearest load PC whose value reached this register
static Counter reg_src_op_num[NUM_REG_IDS];  // op_num of that load
static Counter pcp_insts;

static void set_init(Pcp_Set* s) {
  s->cap = 1 << 20;
  s->count = 0;
  s->pc = (Addr*)calloc(s->cap, sizeof(Addr));
  s->addr = (Addr*)calloc(s->cap, sizeof(Addr));
}

static inline uns64 set_hash(Addr pc, Addr addr) {
  uns64 h = (pc * 0x9E3779B97F4A7C15ULL) ^ (addr + 0x632BE59BD9B4E019ULL + (pc << 6) + (pc >> 2));
  h ^= h >> 33;
  h *= 0xFF51AFD7ED558CCDULL;
  h ^= h >> 33;
  return h;
}

static Flag set_insert_raw(Pcp_Set* s, Addr pc, Addr addr) {
  // pc is never 0 for a real load, so pc == 0 marks an empty slot
  uns64 i = set_hash(pc, addr) & (s->cap - 1);
  while (s->pc[i]) {
    if (s->pc[i] == pc && s->addr[i] == addr)
      return FALSE;
    i = (i + 1) & (s->cap - 1);
  }
  s->pc[i] = pc;
  s->addr[i] = addr;
  s->count++;
  return TRUE;
}

static Flag set_insert(Pcp_Set* s, Addr pc, Addr addr) {
  if (2 * (s->count + 1) > s->cap) {
    Pcp_Set old = *s;
    s->cap = old.cap * 2;
    s->count = 0;
    s->pc = (Addr*)calloc(s->cap, sizeof(Addr));
    s->addr = (Addr*)calloc(s->cap, sizeof(Addr));
    for (uns64 i = 0; i < old.cap; i++)
      if (old.pc[i])
        set_insert_raw(s, old.pc[i], old.addr[i]);
    free(old.pc);
    free(old.addr);
  }
  return set_insert_raw(s, pc, addr);
}

static void pcp_init(void) {
  init_hash_table(&pcp_table, "pc_profile", 8191, sizeof(Pcp_Entry));
  set_init(&set_addr);
  set_init(&set_dc_line);
  set_init(&set_mlc_line);
  memset(reg_src_pc, 0, sizeof(reg_src_pc));
  memset(reg_src_op_num, 0, sizeof(reg_src_op_num));
  pcp_insts = 0;
  pcp_inited = TRUE;
}

// Count only what the regular stats count: nothing during warmup
static inline Flag pcp_active(uns8 proc_id) {
  return operating_mode != WARMUP_MODE && (!FULL_WARMUP || warmup_dump_done[proc_id]);
}

static Pcp_Entry* pcp_entry(Addr pc) {
  Flag new_entry;
  Pcp_Entry* e = (Pcp_Entry*)hash_table_access_create(&pcp_table, pc, &new_entry);
  if (new_entry) {
    memset(e, 0, sizeof(Pcp_Entry));
    e->pc = pc;
  }
  return e;
}

static void mg_add(Pcp_Entry* e, int64 delta) {
  uns empty = PCP_MG_K;
  for (uns i = 0; i < PCP_MG_K; i++) {
    if (e->mg_count[i] && e->mg_delta[i] == delta) {
      e->mg_count[i]++;
      return;
    }
    if (!e->mg_count[i] && empty == PCP_MG_K)
      empty = i;
  }
  if (empty < PCP_MG_K) {
    e->mg_delta[empty] = delta;
    e->mg_count[empty] = 1;
    return;
  }
  for (uns i = 0; i < PCP_MG_K; i++)
    e->mg_count[i]--;
}

void pc_profile_map(Op* op) {
  if (!PC_PROFILE || op->off_path)
    return;
  if (!pcp_inited)
    pcp_init();

  // the most recent producing load among the sources
  Addr src_pc = 0;
  Counter src_op_num = 0;
  for (uns ii = 0; ii < op->uop->num_src_regs; ii++) {
    uns id = op->uop->srcs[ii].id;
    if (reg_src_pc[id] && reg_src_op_num[id] >= src_op_num) {
      src_pc = reg_src_pc[id];
      src_op_num = reg_src_op_num[id];
    }
  }

  Flag is_load = op->uop->mem_type == MEM_LD;
  if (is_load)
    op->pcp_addr_src_pc = (src_pc && op->op_num - src_op_num <= PCP_SRC_WINDOW) ? src_pc : 0;

  Addr out_pc = is_load ? op->inst->addr : src_pc;
  Counter out_op_num = is_load ? op->op_num : src_op_num;
  for (uns ii = 0; ii < op->uop->num_dest_regs; ii++) {
    reg_src_pc[op->uop->dests[ii].id] = out_pc;
    reg_src_op_num[op->uop->dests[ii].id] = out_op_num;
  }
}

void pc_profile_retire(Op* op) {
  if (!PC_PROFILE || !pcp_active(op->proc_id))
    return;
  if (!pcp_inited)
    pcp_init();

  if (op->eom)
    pcp_insts++;
  if (op->uop->mem_type != MEM_LD)
    return;

  Addr pc = op->inst->addr;
  Addr va = op->oracle_info.va;
  Pcp_Entry* e = pcp_entry(pc);
  e->acc++;
  if (set_insert(&set_addr, pc, va))
    e->uniq_addr++;

  Addr src_pc = op->pcp_addr_src_pc;
  if (src_pc == pc)
    e->n_ptr_chase++;
  else if (src_pc)
    e->n_indirect++;
  if (src_pc) {
    if (e->src_pc_votes == 0) {
      e->src_pc_cand = src_pc;
      e->src_pc_votes = 1;
    } else if (e->src_pc_cand == src_pc) {
      e->src_pc_votes++;
    } else {
      e->src_pc_votes--;
    }
  }

  if (e->has_last) {
    int64 delta = (int64)(va - e->last_va);
    e->n_delta++;
    if (delta == 0)
      e->n_const++;
    else
      mg_add(e, delta);
    if ((va >> LOG2(DCACHE_LINE_SIZE)) == (e->last_va >> LOG2(DCACHE_LINE_SIZE)) + 1)
      e->n_next_line++;
  }
  e->last_va = va;
  e->has_last = TRUE;
}

void pc_profile_dcache_miss(uns8 proc_id, Addr pc, Addr line_addr) {
  if (!PC_PROFILE || !pcp_active(proc_id))
    return;
  if (!pcp_inited)
    pcp_init();
  Pcp_Entry* e = pcp_entry(pc);
  e->dc_miss++;
  if (set_insert(&set_dc_line, pc, line_addr))
    e->uniq_dc_line++;
}

void pc_profile_mlc_miss(uns8 proc_id, Addr pc, Addr line_addr) {
  if (!PC_PROFILE || !pcp_active(proc_id))
    return;
  if (!pcp_inited)
    pcp_init();
  Pcp_Entry* e = pcp_entry(pc);
  e->mlc_miss++;
  if (set_insert(&set_mlc_line, pc, line_addr))
    e->uniq_mlc_line++;
}

void pc_profile_done(void) {
  if (!PC_PROFILE || !pcp_inited)
    return;

  FILE* f = file_tag_fopen(OUTPUT_DIR, "pc_profile.csv", "w");
  ASSERTM(0, f, "Could not open pc_profile.csv\n");
  fprintf(f, "# insts,%llu\n", (unsigned long long)pcp_insts);
  fprintf(f,
          "pc,acc,dc_miss,mlc_miss,uniq_addr,uniq_dc_line,uniq_mlc_line,n_delta,n_const,n_next_line,"
          "top_stride,top_stride_count,n_indirect,n_ptr_chase,src_pc\n");

  Pcp_Entry** list = (Pcp_Entry**)hash_table_flatten(&pcp_table, NULL);
  for (int i = 0; i < pcp_table.count; i++) {
    Pcp_Entry* e = list[i];
    if (!e->acc && !e->dc_miss && !e->mlc_miss)
      continue;  // every retired load PC, so the source load of an indirect PC can be classified too
    uns best = 0;
    for (uns k = 1; k < PCP_MG_K; k++)
      if (e->mg_count[k] > e->mg_count[best])
        best = k;
    fprintf(f, "0x%llx,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%lld,%llu,%llu,%llu,0x%llx\n",
            (unsigned long long)e->pc, (unsigned long long)e->acc, (unsigned long long)e->dc_miss,
            (unsigned long long)e->mlc_miss, (unsigned long long)e->uniq_addr, (unsigned long long)e->uniq_dc_line,
            (unsigned long long)e->uniq_mlc_line, (unsigned long long)e->n_delta, (unsigned long long)e->n_const,
            (unsigned long long)e->n_next_line, (long long)e->mg_delta[best], (unsigned long long)e->mg_count[best],
            (unsigned long long)e->n_indirect, (unsigned long long)e->n_ptr_chase,
            (unsigned long long)e->src_pc_cand);
  }
  free(list);
  fclose(f);
}
