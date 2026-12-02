/***************************************************************************************
 * File         : prefetcher/pref_ipcp.c
 * Description  : IPCP-style L1D prefetcher with a timely (Berti-style) distance.
 *                CSE 220 Lab 4 prefetching championship.
 *
 * Per load PC (IP table, set-associative):
 *   CS  constant stride: the PC's line delta repeats (confidence >= PREF_IPCP_CS_CONF).
 *       A +-1 line jitter is tolerated, because the hooks only see line addresses and a
 *       stride that is not a multiple of 64 B (mcf's 72 B) shows up as deltas 1,1,...,2.
 *   GS  global stream: the PC's accesses fall in dense 2 KB regions (region table);
 *       prefetch the next lines in the region's direction.
 *
 * Timely distance (Berti-style, using only the existing interface):
 *   distance (in strides) = ceil(PREF_IPCP_LAT / dt) + boost
 *   dt    = EWMA of cycles between this PC's line advances (one stride),
 *   boost = +1 each time a demand misses on a line prefetched within the last LATE_WIN
 *           cycles (the prefetch is still in flight: late), decaying when none is seen.
 *           Recent prefetches are kept in a small direct-mapped table (line, issue cycle).
 *
 *   CPLX complex stride: a signature of the PC's recent deltas indexes a shared table that
 *        predicts the next delta (IPCP's CPLX class); used when CS is not confident.
 *
 *   NL  next line: a miss from a PC with no class prefetches the next line(s), gated by the
 *       measured accuracy of NL prefetches (IPCP's NL class).
 *
 * IP-table entries are allocated only on misses and prefetch hits (like stridepc), so the
 * many always-hitting load PCs do not evict the PCs that matter.
 *
 * Also trains on demand hits to prefetched lines (dl0_pref_hit), which stridepc ignores.
 ***************************************************************************************/

#include "prefetcher/pref_ipcp.h"

#include <string.h>

#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "debug/debug.param.h"
#include "debug/debug_macros.h"
#include "debug/debug_print.h"

#include "memory/memory.param.h"
#include "prefetcher/pref.param.h"
#include "prefetcher/pref_ipcp.param.h"

#include "statistics.h"

#define DEBUG(args...) _DEBUG(DEBUG_PREF_IPCP, ##args)
#define REGION_BITS 5 /* 32 lines = 2 KB */
#define DT_CAP 4096

static Pref_Ipcp ipcp;

void pref_ipcp_init(HWP* hwp) {
  if (!pref_hwp_enabled(hwp))
    return;
  ASSERTM(0, pref_hwp_instance_enabled(hwp, PREF_TRAIN_LEVEL_DCACHE), "ipcp only trains at the DCACHE\n");
  hwp->hwp_info->enabled = TRUE;
  ipcp.hwp_info = hwp->hwp_info;
  ipcp.type = pref_hwp_instance_dest(hwp, PREF_TRAIN_LEVEL_DCACHE);
  ipcp.table = (Ipcp_Entry*)calloc(PREF_IPCP_SETS * PREF_IPCP_WAYS, sizeof(Ipcp_Entry));
  ipcp.regions = (Ipcp_Region*)calloc(PREF_IPCP_REGIONS, sizeof(Ipcp_Region));
  ipcp.recent = (Ipcp_Recent*)calloc(PREF_IPCP_RECENT, sizeof(Ipcp_Recent));
  ipcp.dpt = (Ipcp_Dpt*)calloc(1u << PREF_IPCP_CPLX_SIG_BITS, sizeof(Ipcp_Dpt));
}

/* ---------------------------------------------------------------- recent prefetches (late) */

static void recent_add(Addr line, Flag nl) {
  Ipcp_Recent* r = &ipcp.recent[line % PREF_IPCP_RECENT];
  r->line = line;
  r->cycle = cycle_count;
  r->nl = nl;
}

/* first demand hit on a prefetched line: credit the NL class if it issued it */
static void recent_used(Addr line) {
  Ipcp_Recent* r = &ipcp.recent[line % PREF_IPCP_RECENT];
  if (r->line == line && r->nl) {
    ipcp.nl_useful++;
    STAT_EVENT(0, IPCP_NL_USEFUL);
  }
  if (r->line == line)
    r->line = 0;
}

/* demand miss on a line we prefetched recently enough that it can still be in flight */
static Flag recent_late(Addr line) {
  Ipcp_Recent* r = &ipcp.recent[line % PREF_IPCP_RECENT];
  if (r->line != line)
    return FALSE;
  r->line = 0;  // count each prefetch at most once
  if (cycle_count - r->cycle > PREF_IPCP_LATE_WIN)
    return FALSE;
  if (r->nl)
    ipcp.nl_useful++;  // late but still useful
  return TRUE;
}

/* ---------------------------------------------------------------- region table (GS) */

static Ipcp_Region* region_find(Addr region) {
  for (uns i = 0; i < PREF_IPCP_REGIONS; i++)
    if (ipcp.regions[i].valid && ipcp.regions[i].region == region)
      return &ipcp.regions[i];
  return NULL;
}

static Ipcp_Region* region_update(Addr line) {
  Addr region = line >> REGION_BITS;
  uns off = line & ((1 << REGION_BITS) - 1);
  Ipcp_Region* reg = region_find(region);
  if (!reg) {
    for (uns i = 0; i < PREF_IPCP_REGIONS; i++) {
      Ipcp_Region* r = &ipcp.regions[i];
      if (!r->valid) {
        reg = r;
        break;
      }
      if (!reg || r->lru < reg->lru)
        reg = r;
    }
    memset(reg, 0, sizeof(*reg));
    reg->valid = TRUE;
    reg->region = region;
    reg->last_off = off;
  } else if (off != reg->last_off) {
    reg->dir += off > reg->last_off ? 1 : -1;
    reg->dir = MAX2(-8, MIN2(8, reg->dir));
  }
  if (!(reg->bitmap & (1u << off))) {
    reg->bitmap |= 1u << off;
    reg->count++;
  }
  reg->last_off = off;
  reg->lru = ++ipcp.tick;
  return reg;
}

/* dense: this region, or the one just behind it in the stream direction, is mostly touched */
static Flag region_dense(Ipcp_Region* reg) {
  if (reg->count >= PREF_IPCP_GS_DENSE)
    return TRUE;
  if (reg->dir == 0)
    return FALSE;
  Ipcp_Region* prev = region_find(reg->dir > 0 ? reg->region - 1 : reg->region + 1);
  return prev && prev->count >= PREF_IPCP_GS_DENSE;
}

/* ---------------------------------------------------------------- IP table */

static Ipcp_Entry* ip_lookup(Addr pc, Flag alloc, Flag* fresh) {
  uns set = ((pc >> 2) ^ (pc >> 12)) % PREF_IPCP_SETS;
  Ipcp_Entry* ways = &ipcp.table[set * PREF_IPCP_WAYS];
  Ipcp_Entry* victim = NULL;
  *fresh = FALSE;
  for (uns w = 0; w < PREF_IPCP_WAYS; w++) {
    if (ways[w].valid && ways[w].pc == pc)
      return &ways[w];
    if (!ways[w].valid) {
      if (!victim || victim->valid)
        victim = &ways[w];
    } else if (!victim || (victim->valid && ways[w].lru < victim->lru)) {
      victim = &ways[w];
    }
  }
  if (!alloc)
    return NULL;
  memset(victim, 0, sizeof(*victim));
  victim->valid = TRUE;
  victim->pc = pc;
  victim->dt = PREF_IPCP_LAT;
  victim->level = 2;
  *fresh = TRUE;
  return victim;
}

static uns timely_dist(Ipcp_Entry* e) {
  uns dt = MAX2(e->dt, 1);
  uns d = (PREF_IPCP_LAT + dt - 1) / dt + e->boost;
  return MAX2(PREF_IPCP_MIN_DIST, MIN2(PREF_IPCP_MAX_DIST, d));
}

/* one L1D prefetch issued for this PC: every EPOCH of them, re-level from measured accuracy */
static void throttle_count(Ipcp_Entry* e) {
  if (PREF_IPCP_THROTTLE && ++e->issued >= PREF_IPCP_EPOCH) {
    uns acc = 100 * MIN2(e->useful, e->issued) / e->issued;
    e->level = acc >= PREF_IPCP_ACC_HI ? 2 : acc >= PREF_IPCP_ACC_LO ? 1 : 0;
    STAT_EVENT(0, IPCP_THROTTLE_L0 + e->level);
    e->issued = e->useful = 0;
  }
}

/* low-confidence prefetch into the MLC instead of L1D; advances the same window */
static void issue_l2(Ipcp_Entry* e, int step, Addr target) {
  for (uns n = 0; n < PREF_IPCP_L2_DEGREE; n++) {
    Addr next = e->pref_last + (Addr)(int64)step;
    if (step > 0 ? next > target : next < target)
      break;
    if (!pref_addto_dest_req_queue(0, PREF_TO_UMLC, next, ipcp.hwp_info->id))
      break;  // queue full
    e->pref_last = next;
    STAT_EVENT(0, IPCP_L2_PREF);
  }
}

/* keep this PC's prefetch window filled up to cur + step * dist, at most DEGREE per trigger */
static void issue(Ipcp_Entry* e, Addr cur, int step, uns dist, Stat_Enum stat) {
  Addr target = cur + (Addr)((int64)step * dist);
  Flag behind = step > 0 ? e->pref_last < cur : e->pref_last > cur;
  if (!e->pref_valid || e->win_step != step || behind) {
    e->win_step = step;
    e->pref_last = cur;
    e->pref_valid = TRUE;
  }
  INC_STAT_EVENT(0, IPCP_DIST_SUM, dist);
  STAT_EVENT(0, IPCP_DIST_N);
  if (PREF_IPCP_THROTTLE && e->level == 0 && (++e->sample & 7)) {
    // inaccurate PC: only 1 in 8 triggers prefetches into L1D, enough to keep measuring.
    // With L2 fallback the other 7 still prefetch, but into the MLC, so a wrong guess
    // can't evict L1D lines. These don't count toward the PC's L1D accuracy.
    if (PREF_IPCP_L2_FALLBACK)
      issue_l2(e, step, target);
    return;
  }
  uns degree = !PREF_IPCP_THROTTLE || e->level == 2 ? PREF_IPCP_DEGREE
               : e->level == 1                       ? MAX2(1, PREF_IPCP_DEGREE / 2)
                                                     : 1;
  for (uns n = 0; n < degree; n++) {
    Addr next = e->pref_last + (Addr)(int64)step;
    if (step > 0 ? next > target : next < target)
      break;
    if (!pref_addto_dest_req_queue(0, ipcp.type, next, ipcp.hwp_info->id))
      break;  // queue full
    e->pref_last = next;
    recent_add(next, FALSE);
    STAT_EVENT(0, stat);
    throttle_count(e);
  }
}

/* next-line prefetch for an unclassified miss, gated by NL accuracy */
static void issue_nl(Addr line) {
  if (ipcp.nl_off && (++ipcp.nl_skip & 7))
    return;  // off: still sample 1 in 8 misses
  for (uns n = 1; n <= PREF_IPCP_NL_DEGREE; n++) {
    if (!pref_addto_dest_req_queue(0, ipcp.type, line + n, ipcp.hwp_info->id))
      break;
    recent_add(line + n, TRUE);
    STAT_EVENT(0, IPCP_NL_PREF);
    if (++ipcp.nl_issued >= PREF_IPCP_NL_EPOCH) {
      ipcp.nl_off = 100 * ipcp.nl_useful < PREF_IPCP_NL_ACC * ipcp.nl_issued;
      if (ipcp.nl_off)
        STAT_EVENT(0, IPCP_NL_OFF);
      ipcp.nl_issued = ipcp.nl_useful = 0;
    }
  }
}

/* ---------------------------------------------------------------- CPLX (delta signatures) */

#define CPLX_DELTA_MAX 63 /* deltas are kept as 7-bit signed values */

static uns sig_next(uns sig, int delta) {
  return ((sig << 1) ^ ((uns)delta & 0x7F)) & ((1u << PREF_IPCP_CPLX_SIG_BITS) - 1);
}

/* learn: under the PC's previous signature, the next delta was `delta` */
static void cplx_train(Ipcp_Entry* e, int64 delta) {
  if (llabs(delta) > CPLX_DELTA_MAX) {
    e->sig = 0;  // too far to encode: restart the history
    return;
  }
  Ipcp_Dpt* p = &ipcp.dpt[e->sig];
  if (p->delta == (int)delta) {
    p->conf = MIN2(3, p->conf + 1);
  } else if (p->conf) {
    p->conf--;
  } else {
    p->delta = (int)delta;
    p->conf = 1;
  }
  e->sig = sig_next(e->sig, (int)delta);
}

static Flag cplx_confident(Ipcp_Entry* e) {
  Ipcp_Dpt* p = &ipcp.dpt[e->sig];
  return p->delta != 0 && p->conf >= PREF_IPCP_CPLX_CONF;
}

/* follow the predicted delta chain from the current line while it stays confident */
static void cplx_issue(Ipcp_Entry* e, Addr line) {
  Flag to_l2 = FALSE;
  if (PREF_IPCP_THROTTLE && e->level == 0 && (++e->sample & 7)) {
    if (!PREF_IPCP_L2_FALLBACK)
      return;
    to_l2 = TRUE;  // inaccurate PC: keep L1D clean, prefetch into the MLC
  }
  uns degree = !PREF_IPCP_THROTTLE || e->level == 2 ? PREF_IPCP_CPLX_DEGREE
               : e->level == 1                       ? MAX2(1, PREF_IPCP_CPLX_DEGREE / 2)
                                                     : 1;
  uns sig = e->sig;
  Addr addr = line;
  for (uns n = 0; n < degree; n++) {
    Ipcp_Dpt* p = &ipcp.dpt[sig];
    if (p->delta == 0 || p->conf < PREF_IPCP_CPLX_CONF)
      break;
    addr += (Addr)(int64)p->delta;
    sig = sig_next(sig, p->delta);
    if (to_l2) {
      if (!pref_addto_dest_req_queue(0, PREF_TO_UMLC, addr, ipcp.hwp_info->id))
        break;
      STAT_EVENT(0, IPCP_L2_PREF);
      continue;
    }
    if (!pref_addto_dest_req_queue(0, ipcp.type, addr, ipcp.hwp_info->id))
      break;  // queue full
    recent_add(addr, FALSE);
    STAT_EVENT(0, IPCP_CPLX_PREF);
    throttle_count(e);
  }
}

/* ---------------------------------------------------------------- training */

static void train(Addr lineAddr, Addr pc, Flag is_miss, Flag is_pref_hit) {
  if (pc == 0)
    return;
  Addr line = lineAddr >> LOG2(DCACHE_LINE_SIZE);
  Ipcp_Region* reg = PREF_IPCP_GS_ON ? region_update(line) : NULL;

  Flag fresh;
  Ipcp_Entry* e = ip_lookup(pc, is_miss || is_pref_hit || PREF_IPCP_ALLOC_HIT, &fresh);
  if (!e)
    return;  // demand hit from an untracked PC
  e->lru = ++ipcp.tick;
  if (is_pref_hit) {
    e->useful++;
    recent_used(line);
  }
  if (fresh) {
    e->last_line = line;
    e->last_cycle = cycle_count;
    if (PREF_IPCP_NL_ON && is_miss)
      issue_nl(line);  // no history yet: next line
    return;
  }
  int64 delta = (int64)(line - e->last_line);
  if (delta == 0)
    return;  // same line as last time: nothing new to learn

  /* late prefetch: a demand miss on a line issued less than LATE_WIN cycles ago */
  if (is_miss && recent_late(line)) {
    e->boost = MIN2(PREF_IPCP_BOOST_MAX, e->boost + 1);
    e->since_late = 0;
    e->useful++;
    STAT_EVENT(0, IPCP_LATE);
  }
  if (++e->since_late >= PREF_IPCP_BOOST_DECAY) {
    e->since_late = 0;
    if (e->boost)
      e->boost--;
  }

  /* cycles per stride */
  Counter gap = MIN2(cycle_count - e->last_cycle, (Counter)DT_CAP);
  e->dt = (3 * e->dt + (uns)gap) / 4;
  e->last_cycle = cycle_count;

  /* constant-stride confidence, tolerating +-1 line of jitter */
  if (delta == e->stride) {
    e->conf = MIN2(3, e->conf + 1);
  } else if (e->stride != 0 && (delta > 0) == (e->stride > 0) && llabs(delta - e->stride) <= 1) {
    /* jitter from a non-line-multiple stride: keep confidence */
  } else if (PREF_IPCP_CS_MULTIPLE && e->stride != 0 && e->pref_valid && e->win_step == e->stride &&
             (delta > 0) == (e->stride > 0) && delta % e->stride == 0 &&
             (e->stride > 0 ? line <= e->pref_last : line >= e->pref_last)) {
    /* skipped ahead inside the stream we are already prefetching: keep confidence */
  } else {
    if (e->conf)
      e->conf--;
    if (!e->conf)
      e->stride = (int)delta;
  }

  if (PREF_IPCP_CPLX_ON)
    cplx_train(e, delta);

  /* global-stream confidence */
  if (reg) {
    if (region_dense(reg))
      e->gs_conf = MIN2(3, e->gs_conf + 1);
    else if (e->gs_conf)
      e->gs_conf--;
  }
  e->last_line = line;

  /* classify and prefetch */
  if (e->conf >= PREF_IPCP_CS_CONF && e->stride != 0) {
    STAT_EVENT(0, IPCP_CS_TRIGGER);
    issue(e, line, e->stride, timely_dist(e), IPCP_CS_PREF);
  } else if (PREF_IPCP_CPLX_ON && cplx_confident(e)) {
    STAT_EVENT(0, IPCP_CPLX_TRIGGER);
    cplx_issue(e, line);
  } else if (reg && e->gs_conf >= 2 && reg->dir != 0) {
    STAT_EVENT(0, IPCP_GS_TRIGGER);
    issue(e, line, reg->dir > 0 ? 1 : -1, timely_dist(e), IPCP_GS_PREF);
  } else {
    STAT_EVENT(0, IPCP_NONE_TRIGGER);
    if (PREF_IPCP_NL_ON && is_miss)
      issue_nl(line);
  }
}

void pref_ipcp_dl0_miss(Addr lineAddr, Addr loadPC) {
  train(lineAddr, loadPC, TRUE, FALSE);
}

void pref_ipcp_dl0_hit(Addr lineAddr, Addr loadPC) {
  train(lineAddr, loadPC, FALSE, FALSE);
}

void pref_ipcp_dl0_pref_hit(Addr lineAddr, Addr loadPC) {
  STAT_EVENT(0, IPCP_PREF_HIT);
  train(lineAddr, loadPC, FALSE, TRUE);
}
