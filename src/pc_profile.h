/***************************************************************************************
 * File         : pc_profile.h
 * Description  : Per-load-PC miss profiler (CSE 220 Lab 4, measurement only).
 *                Enabled with --pc_profile 1. Never issues requests or changes timing;
 *                it only observes on-path loads and writes pc_profile.csv at the end.
 ***************************************************************************************/

#ifndef __PC_PROFILE_H__
#define __PC_PROFILE_H__

#include "globals/global_types.h"

struct Op_struct;

void pc_profile_map(struct Op_struct* op);                  // rename, program order: address-source tracking
void pc_profile_retire(struct Op_struct* op);               // retire: access stream and instruction count
void pc_profile_dcache_miss(uns8 proc_id, Addr pc, Addr line_addr);
void pc_profile_mlc_miss(uns8 proc_id, Addr pc, Addr line_addr);
void pc_profile_done(void);

#endif /* __PC_PROFILE_H__ */
