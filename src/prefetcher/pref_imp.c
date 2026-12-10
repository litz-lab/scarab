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
 * File         : prefetcher/pref_imp.c
 * Description  : Indirect Memory Prefetcher (Yu et al., MICRO 2015), A[B[i]] only.
 *
 *   ADDR(A[B[i]]) = (B[i] << shift) + base                          (paper Eq. 2)
 *
 *   1. Stream: a load PC that reads B one element at a time (PREF_IMP_STREAM_THRESH
 *      consecutive +size accesses) is an index stream. One PT entry per load PC.
 *   2. IPD: record two index values B[i], B[i+1] and the L1 misses (from any PC) that
 *      follow each. On the next index access, a base = miss - (B[k] << shift) shared by
 *      both (same shift) is the pattern; on failure, retry with the next two values.
 *   3. Prefetch: on each index access B[i], prefetch (B[i+dist] << shift) + base.
 *
 *   Index values: Scarab's caches hold no data. B[i] is the loaded value, sent by Pin with
 *   the load (ld_data). B[i+dist] is read from application memory (imp_read_mem,
 *   scarab_in_pin only).
 *   B[i+dist] is used only once its line is in the L1, as in hardware. IMP never fetches
 *   index lines: other prefetchers (e.g., stream) or demand accesses bring them. Until
 *   then the A prefetch waits in a small pending table that is retried on every L1
 *   access. A prefetch that does not fit in the queue (at most PREF_INSERT_PER_CYCLE per
 *   cycle) stays pending and is retried on a later access.
 *
 *   Simplified for an out-of-order core (the paper assumes in-order): a miss is paired
 *   with every recorded index value, since misses may arrive out of program order.
 *
 *   Confidence (paper: hit cnt): an L1 access to base + (B[k] << shift) for one of the
 *   last IMP_CONF_WINDOW index values counts up; an index value pushed out without it
 *   counts down. IMP prefetches only at hit_cnt >= IMP_CONF_THRESH. The window (instead
 *   of the paper's single index) is needed out of order, where later index loads run
 *   ahead of A[B[i]].
 *   Differences from the paper: confidence window, no IPD back-off, and every load PC
 *   (not only streams) allocates a PT entry.
 *
 *   Levels (--pref_imp_levels, 1 = A[B[i]], 2 = A[B[C[i]]], ...): each PT entry has one
 *   pattern per level. The input of the next level is the value read at this level's address.
 *   Every level is learned the same way and may be a pointer (shift 0, base 0).
 *
 *   Values are used only when hardware has them: the value of a load that hit the L1, and
 *   memory whose line is in the L1. A load that missed has no value yet, so IMP learns
 *   nothing from it.
 *
 *   Like the stride prefetcher, all cores share one prefetcher instance.
 ***************************************************************************************/

#include "prefetcher/pref_imp.h"

#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "debug/debug.param.h"
#include "debug/debug_macros.h"

#include "general.param.h"
#include "memory/memory.param.h"
#include "prefetcher/pref.param.h"

#include "frontend/frontend_intf.h"
#include "libs/cache_lib.h"
#include "memory/memory.h"

#include "cmp_model.h"
#include "ctype_pin_inst.h"
#include "statistics.h"

#define DEBUG(proc_id, args...) _DEBUG(proc_id, DEBUG_PREF, ##args)

#define IMP_NSHIFT 4      // paper: {2, 3, 4, -3}; -3 (bit vectors) not modeled; 0 = pointer
#define IMP_IPD_MISSES 8  // misses recorded per index value
#define IMP_PENDING 64
#define IMP_DIST_INIT 4  // adaptive distance (--pref_imp_dist 0): start, limit, graded accesses per step
#define IMP_DIST_MAX 128
#define IMP_DIST_WINDOW 64
#define IMP_LEVEL2_MAX_LINES 64  // level 2: lines prefetched per range at most (a long list would flush the L1)

#define IMP_CONF_WINDOW 8  // recent index values awaiting their A[B[i]] (OoO: may arrive late)
#define IMP_CONF_THRESH 4  // confirmations needed before prefetching

static const uns imp_shift[IMP_NSHIFT] = {3, 2, 4, 0};

typedef struct Imp_Entry_struct {
  Addr pc;
  Counter last_use;  // LRU
  Addr last_va;      // stream
  uns stream_hits;
  Flag found;  // pattern
  uns shift;
  Addr base;
  uns nidx;  // IPD: index values B[i], B[i+1] and the misses after each
  uns64 idx[2];
  uns nmiss[2];
  Addr miss[2][IMP_IPD_MISSES];
  uns hit_cnt;                         // confidence: +1 correct prediction, -1 wrong (0..7)
  uns64 pred_idx[IMP_CONF_WINDOW];     // predictions: index value B[i] -> expect A[B[i]] soon
  Flag pred_pending[IMP_CONF_WINDOW];  // TRUE: prediction not graded yet
  uns pred_next;                       // next slot to write (round robin)
  Flag pred_bound[IMP_CONF_WINDOW];    // TRUE: the next element, A[B[i]+1], was read too
  uns bounds_cnt;                      // range: +1 next element read too, -1 not (0..7)
  uns size;                            // bytes of the element A[B[i]] (from the load that reads it)
  uns dist, adapt_n, adapt_miss;       // adaptive distance: current, graded accesses and late ones in this window
} Imp_Entry;

typedef struct {
  Addr idx_va;    // address of B[i+dist]: its line must be in the L1 before the value is used
  uns64 idx_val;  // value of B[i+dist] (came with the load)
  uns shift;
  Addr base;
  uns level2_lines;  // level 2: lines left to prefetch at idx_val, an address made from the prefetched line idx_va
  Imp_Entry* next;   // pattern of the next level (NULL: none)
} Imp_Pending;       // idx_va == 0: empty

/* Prefetch Table, fully associative with LRU (paper: 16 entries); NULL when IMP is off.
 * Levels: entry ii + k * PREF_IMP_PT_ENTRIES holds the pattern of level k + 1 of entry ii. Its
 * input is the value read at the address of the level before; it is learned the same way. */
static Imp_Entry* imp_pt;

/* The pattern of the next level (NULL: e is the last level, --pref_imp_levels) */
static Imp_Entry* imp_next_level(Imp_Entry* e) {
  Imp_Entry* next = e + PREF_IMP_PT_ENTRIES;
  return next < imp_pt + PREF_IMP_LEVELS * PREF_IMP_PT_ENTRIES ? next : NULL;
}
static HWP_Info* imp_hwp_info;
static HWP_Type imp_dest;

static Imp_Pending imp_pend[IMP_PENDING];  // A prefetches waiting for their index line
static uns imp_pend_next;

/* Reads application memory (pin/pin_lib/decoder.cc). Only scarab_in_pin has it: the other
 * builds get an empty one so that they still link, and pref_imp_init() stops them. */
#ifdef SCARAB_IN_PIN
uns64 imp_read_mem(uns64 va, uns size);
#else
static uns64 imp_read_mem(uns64 va, uns size) {
  return 0;
}
#endif

/* Adaptive distance (--pref_imp_dist 0): start at IMP_DIST_INIT; whenever 1/4 of the last
 * IMP_DIST_WINDOW predicted A[B[i]] accesses came before their prefetch (late), double it.
 * late: missed the L1 and the line is not in the MLC either. A line that is in the MLC was
 * prefetched and has already left the L1: too early, a longer distance would not help. */
static void imp_adapt_dist(Imp_Entry* e, Flag late) {
  e->adapt_miss += late;
  if (++e->adapt_n < IMP_DIST_WINDOW)
    return;

  if (e->adapt_miss > IMP_DIST_WINDOW / 4 && e->dist < IMP_DIST_MAX)
    e->dist *= 2;

  e->adapt_n = e->adapt_miss = 0;
}

/* A wrong index or pointer value can give an address outside the address space: do not prefetch it */
static inline Flag imp_addr_ok(uns8 proc_id, Addr addr) {
  return addr == convert_to_cmp_addr(proc_id, addr & N_BIT_MASK(NUM_ADDR_NON_SIGN_EXTEND_BITS));
}

/* Prefetch A[B[i+dist]]; the caller made sure the index line is in the L1.
 * Returns FALSE only if the prefetch queue is full (retry later). */
static Flag imp_issue(uns8 proc_id, Imp_Pending* pp) {
  /* Range lines: one line per call to the queue; the entry keeps what is left for a retry.
   * After the last one the code below prefetches one more line, the line after the range. */
  for (; pp->level2_lines; pp->level2_lines--, pp->idx_val += DCACHE_LINE_SIZE) {
    if (!pref_addto_dest_req_queue(proc_id, imp_dest, pp->idx_val >> LOG2(DCACHE_LINE_SIZE), imp_hwp_info->id))
      return FALSE;
    STAT_EVENT(proc_id, PREF_IMP_PREF_ISSUED);
  }

  const Imp_Pending p = *pp;
  const Addr target = p.base + (p.idx_val << p.shift);
  if (!imp_addr_ok(proc_id, target))
    return TRUE;  // bad target: drop it

  if (!pref_addto_dest_req_queue(proc_id, imp_dest, target >> LOG2(DCACHE_LINE_SIZE), imp_hwp_info->id))
    return FALSE;

  STAT_EVENT(proc_id, PREF_IMP_PREF_ISSUED);

  /* Next level (--pref_imp_levels): the value v at A[B[i]] gives the next address with the
   * next pattern, base + (v << shift); a pointer is base 0, shift 0. Range: if the program
   * also reads A[B[i]+1] (e.g., CSR offsets[u], offsets[u+1]), prefetch the lines up to its
   * address; else only one line. The request waits in the pending table, like any index
   * line, until the line of A[B[i]] is in the L1. */
  Imp_Entry* e2 = p.next;

  if (e2 && e2->found && e2->hit_cnt >= IMP_CONF_THRESH) {
    const Imp_Entry* e1 = e2 - PREF_IMP_PT_ENTRIES;  // this level
    const uns size = MIN2(e1->size, 8);
    const Flag range = e1->bounds_cnt >= IMP_CONF_THRESH;
    const uns64 v = imp_read_mem(target, size);
    const Addr ptr = e2->base + (v << e2->shift);
    const Addr end = range ? e2->base + (imp_read_mem(target + size, size) << e2->shift) : ptr + 1;

    if (ptr < end && imp_addr_ok(proc_id, ptr)) {
      const uns64 lines = ((end - 1) >> LOG2(DCACHE_LINE_SIZE)) - (ptr >> LOG2(DCACHE_LINE_SIZE)) + 1;
      const Imp_Pending p2 = {target, ptr, 0, 0, (uns)MIN2(lines, IMP_LEVEL2_MAX_LINES)};
      imp_pend[imp_pend_next++ % IMP_PENDING] = p2;

      /* a level after that (--pref_imp_levels > 2): the same request one level deeper. v is to
       * e2 what B[i] is to level 1, so it takes this path again with e3 as the next pattern. */
      Imp_Entry* e3 = imp_next_level(e2);

      if (e3 && e3->found && e3->hit_cnt >= IMP_CONF_THRESH) {
        const Imp_Pending p3 = {target, v, e2->shift, e2->base, 0, e3};
        imp_pend[imp_pend_next++ % IMP_PENDING] = p3;
      }
    }
  }

  /* A[B[i]] + 1 element in the next line (e.g., CSR bounds offsets[u], offsets[u+1]):
   * prefetch that line too, best effort (dropped if the queue is full) */
  const Addr next = target + (1 << p.shift);

  if ((next >> LOG2(DCACHE_LINE_SIZE)) != (target >> LOG2(DCACHE_LINE_SIZE)) &&
      pref_addto_dest_req_queue(proc_id, imp_dest, next >> LOG2(DCACHE_LINE_SIZE), imp_hwp_info->id))

    STAT_EVENT(proc_id, PREF_IMP_PREF_ISSUED);

  return TRUE;
}

static Flag imp_idx_line_ready(uns8 proc_id, Addr idx_va) {
  Addr line;
  return cache_access(&cmp_model.dcache_stage[proc_id].dcache, idx_va, &line, FALSE) != NULL;
}

/* Issue waiting A prefetches whose index line has reached the L1, until the queue is full */
static void imp_retry_pending(uns8 proc_id) {
  for (uns ii = 0; ii < IMP_PENDING; ii++) {
    Imp_Pending* p = &imp_pend[ii];

    if (!p->idx_va || !imp_idx_line_ready(proc_id, p->idx_va))
      continue;
    /* level 2 also reads the next pointer (end), which may be in the next line */
    if (p->level2_lines && !imp_idx_line_ready(proc_id, p->idx_va + 15))
      continue;

    Imp_Pending q = *p;
    p->idx_va = 0;  // free the slot first: imp_issue() may park a level-2 entry

    if (!imp_issue(proc_id, &q)) {
      *p = q;
      return;  // queue full this cycle: keep the rest for the next access
    }
  }
}

void pref_imp_init(HWP* hwp) {
  if (!pref_hwp_instance_enabled(hwp, PREF_TRAIN_LEVEL_DCACHE))
    return;

  ASSERTM(0, FRONTEND == FE_PIN_EXEC_DRIVEN, "IMP needs load values from Pin: pin_exec only\n");
#ifndef SCARAB_IN_PIN
  ASSERTM(0, FALSE, "IMP needs --scarab_in_pin\n");
#endif

  imp_hwp_info = hwp->hwp_info;
  imp_dest = pref_hwp_instance_dest(hwp, PREF_TRAIN_LEVEL_DCACHE);
  ASSERTM(0, PREF_IMP_LEVELS >= 1, "--pref_imp_levels must be at least 1\n");
  imp_pt = (Imp_Entry*)calloc(PREF_IMP_LEVELS * PREF_IMP_PT_ENTRIES, sizeof(Imp_Entry));  // all levels
  hwp->hwp_info->enabled = TRUE;
}

Flag pref_imp_is(uns8 prefetcher_id) {
  return imp_pt && prefetcher_id == imp_hwp_info->id;
}

/* Base candidate from a miss address and an index value: base = addr - (idx << shift) */
static inline Addr imp_base_of(Addr miss_addr, uns64 idx, uns shift) {
  return miss_addr - (idx << shift);
}

/* IPD: a pattern is found when a miss after idx[0] and a miss after idx[1]
 * are explained by the same (shift, base). */
static Flag imp_ipd_match(Imp_Entry* e) {
  if (e->idx[0] == e->idx[1])
    return FALSE;  // identical indices match under every shift -> meaningless

  Flag found = FALSE;

  for (uns s = 0; s < IMP_NSHIFT; s++) {
    const uns shift = imp_shift[s];

    for (uns a = 0; a < e->nmiss[0]; a++) {
      const Addr base0 = imp_base_of(e->miss[0][a], e->idx[0], shift);

      for (uns b = 0; b < e->nmiss[1]; b++) {
        const Addr base1 = imp_base_of(e->miss[1][b], e->idx[1], shift);

        if (base0 != base1)
          continue;

        /* A[B[i]] and A[B[i]+1] (CSR bounds) both match: keep the lowest base, A[B[i]] */
        if (!found || base0 < e->base)
          e->base = base0;

        e->shift = shift;
        found = TRUE;
      }
    }

    if (found)
      return TRUE;
  }
  return FALSE;
}

/* A new input value of a pattern (level 1: B[i]; level 2: the value read at A[B[i]]) */
static void imp_input(uns8 proc_id, Imp_Entry* e, uns64 ld_val) {
  /* IPD: record B[i], B[i+1]; on the next index access, match */
  if (!e->found) {
    if (e->nidx < 2) {
      e->idx[e->nidx++] = ld_val;
      return;
    }

    e->found = imp_ipd_match(e);

    STAT_EVENT(proc_id, e->found ? PREF_IMP_PATTERN_FOUND : PREF_IMP_PATTERN_FAILED);
    DEBUG(proc_id, "pc:0x%llx pattern %s shift:%u base:0x%llx\n", e->pc, e->found ? "found" : "failed", e->shift,
          e->base);

    /* clear the IPD record.
     * failure: retry with the next two index values.
     * success: nidx = 0 stops recording misses for this entry. */
    e->nidx = e->nmiss[0] = e->nmiss[1] = 0;

    return;
  }

  /* Confidence, predict: B[i] was read (L1 hit), so A[B[i]] should come soon */
  const uns k = e->pred_next;
  e->pred_next = (e->pred_next + 1) % IMP_CONF_WINDOW;

  if (e->pred_pending[k] && e->hit_cnt > 0)
    e->hit_cnt--;  // the old prediction in this slot never came true: wrong

  if (e->pred_bound[k])  // range: was A[B[i]+1] read too?
    e->bounds_cnt += e->bounds_cnt < 7;
  else
    e->bounds_cnt -= e->bounds_cnt > 0;

  e->pred_idx[k] = ld_val;
  e->pred_pending[k] = TRUE;
  e->pred_bound[k] = FALSE;
}

/* ld_val: value this load read (B[i] for an index load). */
void pref_imp_dl0_access(uns8 proc_id, Addr va, uns size, Addr load_PC, Flag hit, uns64 ld_val) {
  if (!imp_pt)
    return;

  imp_retry_pending(proc_id);  // issue waiting A prefetches whose index line has arrived

  /* IPD: a miss may be A[B[k]] for any index value recorded so far */
  if (!hit) {
    for (uns ii = 0; ii < PREF_IMP_LEVELS * PREF_IMP_PT_ENTRIES; ii++) {
      Imp_Entry* c = &imp_pt[ii];

      for (uns k = 0; k < c->nidx; k++) {
        if (c->nmiss[k] >= IMP_IPD_MISSES)
          continue;

        c->miss[k][c->nmiss[k]] = va;
        c->nmiss[k]++;
      }
    }
  }

  /* Confidence, grade: does this access match a pending prediction A[B[i]]? */
  for (uns ii = 0; ii < PREF_IMP_LEVELS * PREF_IMP_PT_ENTRIES; ii++) {
    Imp_Entry* c = &imp_pt[ii];

    if (!c->found)
      continue;

    for (uns k = 0; k < IMP_CONF_WINDOW; k++) {
      if (!c->pred_pending[k])
        continue;  // empty or already graded

      const Addr predicted = c->base + (c->pred_idx[k] << c->shift);
      if (c->size && va == predicted + c->size)
        c->pred_bound[k] = TRUE;  // the next element is read too (range)
      if (va != predicted)
        continue;  // not this one

      c->pred_pending[k] = FALSE;  // correct

      c->size = size;

      /* next level: the value read at A[B[i]] is the input of its pattern */
      if (imp_next_level(c) && hit && size <= 8)
        imp_input(proc_id, imp_next_level(c), ld_val);

      /* grade the distance only where a prefetch was possible: dist elements into the stream */
      if (!PREF_IMP_DIST && c->hit_cnt >= IMP_CONF_THRESH && c->stream_hits >= c->dist) {
        Addr line;
        imp_adapt_dist(c, !hit && !cache_access(&mem->uncores[proc_id].mlc->cache, va, &line, FALSE));
      }
      if (c->hit_cnt < 7)
        c->hit_cnt++;
    }
  }

  /* PT lookup: fully associative, LRU replacement */
  Imp_Entry* e = NULL;
  Imp_Entry* lru = &imp_pt[0];

  for (uns ii = 0; ii < PREF_IMP_PT_ENTRIES && !e; ii++) {
    if (imp_pt[ii].pc == load_PC)
      e = &imp_pt[ii];
    else if (imp_pt[ii].last_use < lru->last_use)
      lru = &imp_pt[ii];
  }

  if (!e) {
    e = lru;
    for (Imp_Entry* l = e; l; l = imp_next_level(l))  // all its levels
      memset(l, 0, sizeof(*l));
    e->pc = load_PC;
  }

  e->last_use = cycle_count;

  /* 1. stream: same PC, next element */
  e->stream_hits = (va == e->last_va + size) ? e->stream_hits + 1 : 0;
  e->last_va = va;

  if ((!e->found && e->stream_hits < PREF_IMP_STREAM_THRESH) || size > 8)
    return;  // the stream check is only needed to find the pattern

  /* 2. IPD and confidence. A load that missed has no value yet. */
  if (hit)
    imp_input(proc_id, e, ld_val);

  if (!e->found || e->hit_cnt < IMP_CONF_THRESH)
    return;  // not confident yet: no prefetch

  /* 3. prefetch A[B[i + dist]] once B[i + dist] is in the L1 */
  if (!e->dist)
    e->dist = PREF_IMP_DIST ? PREF_IMP_DIST : IMP_DIST_INIT;  // 0 = adaptive
  const Addr idx_va = va + e->dist * size;
  Imp_Pending p = {idx_va, imp_read_mem(idx_va, size), e->shift, e->base, 0, imp_next_level(e)};
  const Flag line_ready = imp_idx_line_ready(proc_id, p.idx_va);

  /* Index line in the L1 -> B[i+dist] is usable: prefetch now */
  if (line_ready) {
    const Flag queued = imp_issue(proc_id, &p);
    if (queued)
      return;
  }

  /* Not issued yet (line missing or queue full) -> park it; imp_retry_pending() retries
   * once the index line is in the L1. IMP never fetches index lines itself. */
  imp_pend[imp_pend_next++ % IMP_PENDING] = p;
}