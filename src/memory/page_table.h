#ifndef SCARAB_PAGE_TABLE_H
#define SCARAB_PAGE_TABLE_H
#include "globals/global_types.h"
#ifdef __cplusplus
extern "C" {
#endif

/* VPNs use the configured application page size. Page-table nodes always occupy 4 KiB. */
Addr page_table_vpn(Addr va);
uns page_table_leaf_level(void);
Addr page_table_prefix(Addr vpn, uns level);
Addr page_table_root(uns asid);
void page_table_reserve(uns asid, Addr vpn);
Addr page_table_map(uns asid, Addr vpn);
Flag page_table_present(uns asid, Addr vpn);
Addr page_table_frame(uns asid, Addr vpn);
Addr page_table_entry_address(Addr table, Addr vpn, uns level);
Addr page_table_read(Addr entry_address);
Addr page_table_leaf(uns asid, Addr vpn);
void page_table_map_frame(uns asid, Addr vpn, Addr frame, Flag writable, Flag executable);
#define TLB_FRAME_MASK (((1ULL << 58) - 1) & ~4095ULL)
#define TLB_PTE_WRITABLE 2ULL
#define TLB_PTE_LARGE (1ULL << 7)
#define TLB_PTE_NX (1ULL << 63)
void page_table_unmap(uns asid, Addr vpn);
void page_table_reset(void);
#ifdef __cplusplus
}
#endif
#endif
