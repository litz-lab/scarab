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
 * Description  : Indirect Memory Prefetcher (Yu et al., MICRO 2015): A[B[i]], A[B[C[i]]], ...
 *
 *   ADDR(A[B[i]]) = (B[i] << shift) + base                          (paper Eq. 2)
 *
 *   1. Stream: a load PC that reads B at a fixed stride (PREF_IMP_STREAM_THRESH consecutive
 *      accesses that move by +size, or by the same delta as the one before) is an index
 *      stream: B may be a field of an array of structs (SSSP: WNode.v, 4B every 8B).
 *      One PT entry per load PC.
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
 *   pattern (shift, base) per level. The input of a level is the value read at the address
 *   of the level before; every level is learned, graded and prefetched the same way, and may
 *   be a pointer (shift 0, base 0). Nothing else about the data structure is assumed.
 *
 *   Ways (--pref_imp_ways): one index stream may feed several arrays, A[B[i]] and D[B[i]], with
 *   different element sizes. Each way of a PT entry is its own chain of levels, fed by the same
 *   index values. Way w starts its IPD once the ways before it have a pattern, and skips their
 *   (shift, base), so the shift order of imp_shift[] no longer hides a second pattern.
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

#define IMP_NSHIFT 5
#define IMP_IPD_MISSES 8            // misses recorded per index value
#define IMP_IPD_MISSES_ORACLE 128   // --pref_imp_oracle
#define IMP_ORACLE_LINES 1024       // --pref_imp_oracle: prefetched lines remembered (direct mapped)
#define IMP_PT_ENTRIES_ORACLE 1024  // --pref_imp_oracle
#define IMP_PENDING 64
#define IMP_DIST_INIT 4  // adaptive distance (--pref_imp_dist 0): start, limit, graded accesses per step
#define IMP_DIST_MAX 128
#define IMP_DIST_WINDOW 64

#define IMP_CONF_WINDOW 8           // recent index values awaiting their A[B[i]] (OoO: may arrive late)
#define IMP_CONF_THRESH 4           // confirmations needed before prefetching
#define IMP_CONF_WINDOW_ORACLE 128  // --pref_imp_oracle: no index value is pushed out while its A[B[i]] is in the ROB
#define IMP_CONF_N (PREF_IMP_ORACLE ? IMP_CONF_WINDOW_ORACLE : IMP_CONF_WINDOW)

static const int imp_shift[IMP_NSHIFT] = {2, 3, 4, 0, -3};  // -3: bit vector (1 bit per index)

/* Offset of the element an index value selects. shift -3: a bit vector of 64-bit words, the
 * load reads the word that holds bit idx. */
static inline uns64 imp_off(uns64 idx, int shift) {
  return shift < 0 ? (idx >> 6) << 3 : idx << shift;
}

typedef struct Imp_Entry_struct {
  Addr pc;
  Counter last_use;  // LRU
  Addr last_va;      // stream
  int64 last_delta;  // address delta of the last access
  int64 stride;      // delta of the last access that counted as stream: B[i+1] - B[i]
  uns stream_hits;
  Flag found;  // pattern
  int shift;
  Addr base;
  uns nidx;  // IPD: index values B[i], B[i+1] and the misses after each
  uns64 idx[2];
  uns nmiss[2];
  Addr miss[2][IMP_IPD_MISSES_ORACLE];
  uns hit_cnt;                                // confidence: +1 correct prediction, -1 wrong (0..7)
  uns64 pred_idx[IMP_CONF_WINDOW_ORACLE];     // predictions: index value B[i] -> expect A[B[i]] soon
  Flag pred_pending[IMP_CONF_WINDOW_ORACLE];  // TRUE: prediction not graded yet
  uns pred_next;                              // next slot to write (round robin)
  uns size;                                   // bytes of the element A[B[i]] (from the load that reads it)
  uns dist, adapt_n, adapt_miss;  // adaptive distance: current, graded accesses and late ones in this window
  uns prev_miss;                  // late ones in the window before
  Flag shrink;                    // direction of the next step: FALSE doubles, TRUE halves
} Imp_Entry;

/* A prefetch waiting for its input value: the value at va, once that line is in the L1, gives
 * the address e->base + (value << e->shift). Level 1: va is B[i+dist]; level k+1: va is the
 * address level k prefetched. */
typedef struct {
  Addr va;       // 0: empty
  uns size;      // bytes of the value at va
  Imp_Entry* e;  // pattern the value is the input of
} Imp_Pending;

/* Prefetch Table, fully associative with LRU (paper: 16 entries); NULL when IMP is off.
 * imp_pt[ii], ii < PREF_IMP_PT_ENTRIES, is the entry of a load PC (pc, stream, distance) and the
 * level-1 pattern of its way 0. Its other patterns are at ii + n * PREF_IMP_PT_ENTRIES, with
 * n = way * PREF_IMP_LEVELS + level: the levels of a way follow each other. The input of a
 * level is the value read at the address of the level before; it is learned the same way. */
static Imp_Entry* imp_pt;

#define IMP_TOTAL (PREF_IMP_WAYS * PREF_IMP_LEVELS * PREF_IMP_PT_ENTRIES)

static inline uns imp_level(const Imp_Entry* e) {  // 0 = level 1
  return (e - imp_pt) / PREF_IMP_PT_ENTRIES % PREF_IMP_LEVELS;
}

/* The pattern of the next level (NULL: e is the last level, --pref_imp_levels) */
static Imp_Entry* imp_next_level(Imp_Entry* e) {
  return imp_level(e) + 1 < PREF_IMP_LEVELS ? e + PREF_IMP_PT_ENTRIES : NULL;
}

/* The entry of the load PC that e belongs to */
static inline Imp_Entry* imp_root(Imp_Entry* e) {
  return &imp_pt[(e - imp_pt) % PREF_IMP_PT_ENTRIES];
}

/* The level-1 pattern of way w of a load PC's entry */
static inline Imp_Entry* imp_way(Imp_Entry* root, uns w) {
  return root + w * PREF_IMP_LEVELS * PREF_IMP_PT_ENTRIES;
}

static HWP_Info* imp_hwp_info;
static HWP_Type imp_dest;

static Imp_Pending imp_pend[IMP_PENDING];  // prefetches waiting for the line of their input value
static uns imp_pend_next;

/* --pref_imp_oracle: a prefetch does not go to memory. Its line is remembered here and the
 * dcache treats an access to it as a hit (pref_imp_oracle_hit): no latency, no bandwidth. */
static Addr imp_oracle_line[IMP_ORACLE_LINES];

static void imp_oracle_fill(Addr va) {
  imp_oracle_line[(va >> LOG2(DCACHE_LINE_SIZE)) % IMP_ORACLE_LINES] = va >> LOG2(DCACHE_LINE_SIZE);
}

Flag pref_imp_oracle_hit(uns8 proc_id, Addr va) {
  if (!imp_pt || imp_oracle_line[(va >> LOG2(DCACHE_LINE_SIZE)) % IMP_ORACLE_LINES] != va >> LOG2(DCACHE_LINE_SIZE))
    return FALSE;
  STAT_EVENT(proc_id, PREF_IMP_USED);
  return TRUE;
}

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
 * IMP_DIST_WINDOW predicted A[B[i]] accesses came before their prefetch (late), take a step
 * (double or halve) in the current direction; if the late count did not drop since the window
 * before, turn around first. The first step doubles. A distance past the
 * end of a short index run (SSSP: a short neighbor list) reads the wrong B[i+dist], so its
 * accesses look late too and doubling only makes it worse.
 * late: missed the L1 and the line is not in the MLC either. A line that is in the MLC was
 * prefetched and has already left the L1: too early, a longer distance would not help. */
static void imp_adapt_dist(Imp_Entry* e, Flag late) {
  e->adapt_miss += late;
  if (++e->adapt_n < IMP_DIST_WINDOW)
    return;

  if (e->adapt_miss > IMP_DIST_WINDOW / 4) {
    if (e->adapt_miss >= e->prev_miss)
      e->shrink = !e->shrink;  // the last step did not help: go the other way
    if (e->shrink && e->dist > 1)
      e->dist /= 2;
    else if (!e->shrink && e->dist < IMP_DIST_MAX)
      e->dist *= 2;
  }

  e->prev_miss = e->adapt_miss;
  e->adapt_n = e->adapt_miss = 0;
}

/* A wrong index or pointer value can give an address outside the address space: do not prefetch it */
static inline Flag imp_addr_ok(uns8 proc_id, Addr addr) {
  return addr == convert_to_cmp_addr(proc_id, addr & N_BIT_MASK(NUM_ADDR_NON_SIGN_EXTEND_BITS));
}

/* Read the input value of p and prefetch the address its pattern gives; the caller made sure
 * the line of the value is in the L1. If the next level has a confident pattern too, the
 * prefetched address is its input: park it until that line arrives (A[B[C[i]]], ...).
 * Returns FALSE only if the prefetch queue is full (retry later). */
static Flag imp_issue(uns8 proc_id, const Imp_Pending* p) {
  Imp_Entry* e = p->e;

  if (!e->found || e->hit_cnt < IMP_CONF_THRESH)
    return TRUE;  // the pattern is gone (entry replaced): drop it

  const Addr target = e->base + imp_off(imp_read_mem(p->va, p->size), e->shift);
  if (!imp_addr_ok(proc_id, target))
    return TRUE;  // bad target: drop it

  if (PREF_IMP_ORACLE)
    imp_oracle_fill(target);
  else if (!pref_addto_dest_req_queue(proc_id, imp_dest, target >> LOG2(DCACHE_LINE_SIZE), imp_hwp_info->id))
    return FALSE;

  STAT_EVENT(proc_id, PREF_IMP_PREF_ISSUED);

  Imp_Entry* next = imp_next_level(e);

  if (next && next->found && next->hit_cnt >= IMP_CONF_THRESH && e->size && e->size <= 8) {
    const Imp_Pending p2 = {target, e->size, next};
    imp_pend[imp_pend_next++ % IMP_PENDING] = p2;
  }
  return TRUE;
}

static Flag imp_line_ready(uns8 proc_id, Addr va) {
  Addr line;
  return PREF_IMP_ORACLE || cache_access(&cmp_model.dcache_stage[proc_id].dcache, va, &line, FALSE) != NULL;
}

/* Issue waiting prefetches whose input line has reached the L1, until the queue is full */
static void imp_retry_pending(uns8 proc_id) {
  for (uns ii = 0; ii < IMP_PENDING; ii++) {
    Imp_Pending* p = &imp_pend[ii];

    if (!p->va || !imp_line_ready(proc_id, p->va))
      continue;

    const Imp_Pending q = *p;
    p->va = 0;  // free the slot first: imp_issue() may park the next level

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
  if (PREF_IMP_ORACLE) {
    PREF_IMP_PT_ENTRIES = IMP_PT_ENTRIES_ORACLE;
    PREF_IMP_DIST = 1;  // a prefetch arrives at once: any longer distance only loses the start of each index run
  }
  ASSERTM(0, PREF_IMP_LEVELS >= 1, "--pref_imp_levels must be at least 1\n");
  ASSERTM(0, PREF_IMP_WAYS >= 1, "--pref_imp_ways must be at least 1\n");
  imp_pt = (Imp_Entry*)calloc(IMP_TOTAL, sizeof(Imp_Entry));  // all ways and levels
  hwp->hwp_info->enabled = TRUE;
}

Flag pref_imp_is(uns8 prefetcher_id) {
  return imp_pt && prefetcher_id == imp_hwp_info->id;
}

/* Base candidate from a miss address and an index value: base = addr - offset(idx) */
static inline Addr imp_base_of(Addr miss_addr, uns64 idx, int shift) {
  return miss_addr - imp_off(idx, shift);
}

/* A level-1 pattern that another way of the same load PC already has */
static Flag imp_dup(Imp_Entry* e, int shift, Addr base) {
  if (imp_level(e))
    return FALSE;  // deeper levels have different inputs: the same pattern is not a duplicate

  for (uns w = 0; w < PREF_IMP_WAYS; w++) {
    const Imp_Entry* o = imp_way(imp_root(e), w);

    if (o != e && o->found && o->shift == shift && o->base == base)
      return TRUE;
  }
  return FALSE;
}

/* IPD: a pattern is found when a miss after idx[0] and a miss after idx[1]
 * are explained by the same (shift, base) that no other way has. */
static Flag imp_ipd_match(Imp_Entry* e) {
  for (uns s = 0; s < IMP_NSHIFT; s++) {
    const int shift = imp_shift[s];

    if (imp_off(e->idx[0], shift) == imp_off(e->idx[1], shift))
      continue;  // the same element: any miss pair would match -> meaningless

    for (uns a = 0; a < e->nmiss[0]; a++) {
      const Addr base = imp_base_of(e->miss[0][a], e->idx[0], shift);

      for (uns b = 0; b < e->nmiss[1]; b++) {
        if (base != imp_base_of(e->miss[1][b], e->idx[1], shift) || imp_dup(e, shift, base))
          continue;

        e->shift = shift;
        e->base = base;
        return TRUE;
      }
    }
  }
  return FALSE;
}

/* A new input value of a pattern (level 1: B[i]; level k+1: the value read at level k's address) */
static void imp_input(uns8 proc_id, Imp_Entry* e, uns64 ld_val) {
  /* IPD: record B[i], B[i+1]; on the next index access, match */
  if (!e->found) {
    if (e->nidx < 2) {
      e->idx[e->nidx++] = ld_val;
      return;
    }

    e->found = imp_ipd_match(e);

    STAT_EVENT(proc_id, e->found ? PREF_IMP_PATTERN_FOUND : PREF_IMP_PATTERN_FAILED);
    DEBUG(proc_id, "pc:0x%llx pattern %s shift:%d base:0x%llx\n", e->pc, e->found ? "found" : "failed", e->shift,
          e->base);

    /* clear the IPD record.
     * failure: retry with the next two index values.
     * success: nidx = 0 stops recording misses for this entry. */
    e->nidx = e->nmiss[0] = e->nmiss[1] = 0;

    return;
  }

  /* Confidence, predict: B[i] was read (L1 hit), so A[B[i]] should come soon */
  const uns k = e->pred_next;
  e->pred_next = (e->pred_next + 1) % IMP_CONF_N;

  if (e->pred_pending[k]) {  // the old prediction in this slot never came true: wrong
    if (e->hit_cnt > 0) {
      e->hit_cnt--;
    } else {  // no confidence left: drop the pattern, IPD looks for another
      e->found = FALSE;
      memset(e->pred_pending, 0, sizeof(e->pred_pending));
      return;
    }
  }

  e->pred_idx[k] = ld_val;
  e->pred_pending[k] = TRUE;
}

/* ld_val: value this load read (B[i] for an index load). */
void pref_imp_dl0_access(uns8 proc_id, Addr va, uns size, Addr load_PC, Flag hit, uns64 ld_val) {
  if (!imp_pt)
    return;

  imp_retry_pending(proc_id);  // issue waiting prefetches whose input line has arrived

  /* IPD: a miss may be A[B[k]] for any index value recorded so far */
  if (!hit) {
    for (uns ii = 0; ii < IMP_TOTAL; ii++) {
      Imp_Entry* c = &imp_pt[ii];

      if (imp_root(c)->pc == load_PC)
        continue;  // the index load itself: see the grading below

      for (uns k = 0; k < c->nidx; k++) {
        if (c->nmiss[k] >= (PREF_IMP_ORACLE ? IMP_IPD_MISSES_ORACLE : IMP_IPD_MISSES))
          continue;

        c->miss[k][c->nmiss[k]] = va;
        c->nmiss[k]++;
      }
    }
  }

  /* Confidence, grade: does this access match a pending prediction A[B[i]]? */
  for (uns ii = 0; ii < IMP_TOTAL; ii++) {
    Imp_Entry* c = &imp_pt[ii];

    if (!c->found)
      continue;

    /* A[B[i]] is read by another load than B[i]: the index load explaining its own addresses
     * (e.g. a sorted neighbor list read as the index of itself) is no evidence of the pattern. */
    if (imp_root(c)->pc == load_PC)
      continue;

    for (uns k = 0; k < IMP_CONF_N; k++) {
      if (!c->pred_pending[k])
        continue;  // empty or already graded

      if (va != c->base + imp_off(c->pred_idx[k], c->shift))
        continue;  // not this one

      c->pred_pending[k] = FALSE;  // correct

      c->size = size;

      /* next level: the value read at A[B[i]] is the input of its pattern */
      if (imp_next_level(c) && (hit || PREF_IMP_ORACLE) && size <= 8)
        imp_input(proc_id, imp_next_level(c), ld_val);

      /* grade the distance (level 1, any way) only where a prefetch was possible: dist
       * elements into the stream */
      Imp_Entry* r = imp_root(c);

      if (!PREF_IMP_DIST && !imp_level(c) && c->hit_cnt >= IMP_CONF_THRESH && r->stream_hits >= r->dist) {
        Addr line;
        imp_adapt_dist(r, !hit && !cache_access(&mem->uncores[proc_id].mlc->cache, va, &line, FALSE));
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
    for (Imp_Entry* l = e; l < imp_pt + IMP_TOTAL; l += PREF_IMP_PT_ENTRIES)  // all its ways and levels
      memset(l, 0, sizeof(*l));
    e->pc = load_PC;
    e->dist = PREF_IMP_DIST ? PREF_IMP_DIST : IMP_DIST_INIT;  // 0 = adaptive
    e->prev_miss = IMP_DIST_WINDOW;                           // the first step doubles
  }

  e->last_use = cycle_count;

  /* 1. stream: same PC, next element (+size) or the same stride as last time */
  const int64 delta = (int64)(va - e->last_va);
  e->stream_hits = (e->last_va && delta && (delta == (int64)size || delta == e->last_delta)) ? e->stream_hits + 1 : 0;
  if (e->stream_hits)
    e->stride = delta;
  e->last_delta = delta;
  e->last_va = va;

  if ((!e->found && e->stream_hits < PREF_IMP_STREAM_THRESH) || size > 8)
    return;  // the stream check is only needed to find the pattern

  /* 2. IPD and confidence, every way. A load that missed has no value yet. A way starts
   * once the ways before it have their pattern (imp_dup() keeps them different). */
  for (uns w = 0; (hit || PREF_IMP_ORACLE) && w < PREF_IMP_WAYS; w++) {
    imp_input(proc_id, imp_way(e, w), ld_val);
    if (!imp_way(e, w)->found)
      break;
  }

  /* 3. prefetch A[B[i + dist]] of every confident way once B[i + dist] is in the L1. Else
   * (line missing or queue full) park it; imp_retry_pending() retries. IMP never fetches
   * index lines itself. */
  for (uns w = 0; w < PREF_IMP_WAYS; w++) {
    Imp_Entry* pat = imp_way(e, w);

    if (!pat->found || pat->hit_cnt < IMP_CONF_THRESH)
      continue;

    const Imp_Pending p = {va + e->dist * e->stride, size, pat};

    if (!imp_line_ready(proc_id, p.va) || !imp_issue(proc_id, &p))
      imp_pend[imp_pend_next++ % IMP_PENDING] = p;
  }
}
