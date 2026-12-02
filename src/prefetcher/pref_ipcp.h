/***************************************************************************************
 * File         : prefetcher/pref_ipcp.h
 * Description  : IPCP-style L1D prefetcher with a timely (Berti-style) distance.
 *                CSE 220 Lab 4 prefetching championship.
 ***************************************************************************************/
#ifndef __PREF_IPCP_H__
#define __PREF_IPCP_H__

#include "pref_common.h"

typedef enum { IPCP_NONE = 0, IPCP_CS, IPCP_CPLX, IPCP_GS } Ipcp_Class;

typedef struct {
  Flag valid;
  Addr pc;
  Addr last_line;  // line index of the last access by this PC
  int stride;      // in lines
  uns conf;        // 0..3 saturating stride confidence
  uns gs_conf;     // 0..3 saturating "accesses land in dense regions"
  Addr pref_last;  // furthest line index already prefetched for this PC
  Flag pref_valid;
  int win_step;    // step (lines) the prefetch window was built for
  Counter last_cycle;  // cycle of the last line advance
  uns dt;              // EWMA of cycles between line advances (one stride)
  uns boost;           // extra strides of distance from late prefetches
  uns since_late;      // line advances since the last late prefetch
  uns issued;      // prefetches issued this epoch (throttle)
  uns useful;      // demand hits on prefetched lines + late prefetches this epoch
  uns level;       // 2 full degree, 1 half, 0 one prefetch on 1 in 8 triggers
  uns sample;      // trigger counter for level 0 sampling
  uns sig;         // CPLX: hash of this PC's recent line deltas
  Counter lru;
} Ipcp_Entry;

typedef struct {
  Flag valid;
  Addr region;  // line index >> 5 (2 KB)
  uns32 bitmap;
  uns count;
  int dir;  // >0 ascending, <0 descending
  uns last_off;
  Counter lru;
} Ipcp_Region;

typedef struct {
  Addr line;        // prefetched line index (0 = empty)
  Counter cycle;    // cycle it was issued
  Flag nl;          // issued by the next-line class
} Ipcp_Recent;

/* CPLX delta prediction table entry, indexed by a PC's delta signature */
typedef struct {
  int delta;  // predicted next line delta (fits in 7 bits signed)
  uns conf;   // 0..3
} Ipcp_Dpt;

typedef struct {
  HWP_Info* hwp_info;
  HWP_Type type;
  Ipcp_Entry* table;
  Ipcp_Region* regions;
  Ipcp_Recent* recent;
  Ipcp_Dpt* dpt;
  Counter tick;
  uns nl_issued, nl_useful, nl_skip;  // NL accuracy epoch
  Flag nl_off;
} Pref_Ipcp;

void pref_ipcp_init(HWP* hwp);
void pref_ipcp_dl0_miss(Addr lineAddr, Addr loadPC);
void pref_ipcp_dl0_hit(Addr lineAddr, Addr loadPC);
void pref_ipcp_dl0_pref_hit(Addr lineAddr, Addr loadPC);

#endif /* __PREF_IPCP_H__ */
