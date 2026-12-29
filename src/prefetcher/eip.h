#ifndef __EIP_NEW_H__
#define __EIP_NEW_H__

#include "icache_stage.h"

#ifdef __cplusplus
extern "C" {
#endif

// Interface
void alloc_mem_eip(uns numCores);
void init_eip(uns proc_id);
void eip_prefetch(uns proc_id, uint64_t v_addr, Addr physical_addr, uint8_t cache_hit, uint8_t prefetch_hit,
                  Flag off_path, uint64_t op_num);
void set_eip(uns proc_id);
void update_eip();
/* EIP's prefetcher id in the icache queue, clear of FDIP's branch-predictor ids */
#define EIP_PREF_ID UINT8_MAX
void eip_pref_issued(Addr addr, Flag sent); /* a queued prefetch left the icache queue */
void eip_recover(uns proc_id, uint64_t recovery_op_num);
void eip_cache_fill(uns proc_id, uint64_t fill_addr, uint64_t evicted_addr);
void print_eip_stats(uns proc_id);

#ifdef __cplusplus
}
#endif

#endif
