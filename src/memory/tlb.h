#ifndef SCARAB_TLB_H
#define SCARAB_TLB_H
#include "globals/global_types.h"

#ifdef __cplusplus
extern "C" {
#endif
typedef enum {
  TLB_FETCH,
  TLB_LOAD,
  TLB_STORE
} Tlb_Kind;
/* Embedded in the owner; a ticket survives retries and never points to an Op or FT. */
typedef struct {
  Counter ticket;
  Counter ready;
  Counter l1_hit_done;
  Addr cursor;
  Addr first_pa;
  Counter epoch;
  Flag excluded;
  Flag started;
  Flag complete;
} Tlb_Access;

extern Flag tlb_enabled;
void tlb_init(uns cores);
void tlb_done(void);
void tlb_trace_pid(uns core, Counter uid, uns64 pid);
uns tlb_trace_asid(uns core, Counter uid);
uns tlb_current_asid(uns core);
void tlb_set_fetch_asid(uns core, uns asid);
uns tlb_asid(uns core, uns64 pid);
void tlb_begin_cycle(uns core, Counter cycle);
void tlb_end_cycle(uns core, Counter cycle);
Flag tlb_access(uns core, uns asid, Tlb_Kind kind, Addr va, uns64 bytes, Addr pc, Flag speculative, Counter cycle,
                Tlb_Access* access);
Flag tlb_fetch(uns core, uns asid, Addr va, uns64 bytes, uns64 demand_bytes, Counter cycle, Tlb_Access* access);
void tlb_cancel(uns core, Tlb_Access* access);
Addr tlb_cache_addr(uns core, uns asid, Addr va);
void tlb_invalidate(uns asid, Addr va);
Flag tlb_prefetch_addr(uns core, uns asid, Tlb_Kind side, Addr va, Addr* pa);
void tlb_direct_iprefetch(uns core, Addr va);
void tlb_warm(uns core, uns asid, Tlb_Kind kind, Addr va, uns64 bytes, Addr pc);
/* Accept an already-returned, valid leaf into the bounded result-write queue.
 * FALSE asks the producer to retry a full queue. Duplicates are consumed. */
Flag tlb_offer_returned_leaf(uns core, uns asid, Tlb_Kind side, Addr vpn, Addr leaf);
void tlb_pte_fill(uns core, Addr line, Counter cycle);
/* Stage adapters; only the data stage touches its cache tags/ports. */
typedef enum {
  PTW_RETRY,
  PTW_L1D_HIT,
  PTW_ISSUED
} Ptw_Read_Result;
Ptw_Read_Result dcache_read_pte(uns core, Addr physical_line);
void cmp_warm_pte(uns core, Addr physical_line);
#ifdef __cplusplus
}
#endif
#endif
