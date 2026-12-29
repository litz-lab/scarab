#ifndef __INFINITE_CACHE_H__
#define __INFINITE_CACHE_H__

#include "libs/cache_lib.h"

#ifdef __cplusplus
extern "C" {
#endif

Cache_Entry* infinite_cache_find_line(Cache* cache, Addr line_addr);

/* repl_policy_func_table hooks */
void infinite_cache_action_init(Cache* cache, const char* name, uns cache_size, uns assoc, uns line_size, uns data_size,
                                Repl_Policy repl_policy);
void infinite_cache_update_insert(Cache* cache, uns8 proc_id, uns set, uns way, void* arg);
Cache_Entry* infinite_cache_update_evict(Cache* cache, uns8 proc_id, uns set, uns* way, void* arg, Flag if_external);

#ifdef __cplusplus
}
#endif

#endif /* #ifndef __INFINITE_CACHE_H__ */
