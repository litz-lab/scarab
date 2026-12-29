#include "memory/page_table.h"

#include <array>
#include <unordered_map>

#include "globals/assert.h"

extern "C" {
#include "memory/memory.param.h"
}

namespace {
constexpr Addr virtual_mask = (1ULL << 48) - 1;
constexpr Addr table_region = 1ULL << 57;
constexpr Addr compact_region = 1ULL << 55;
constexpr Addr present = 1;
using Page = std::array<Addr, 512>;
std::unordered_map<Addr, Page> tables;
std::unordered_map<Addr, Addr> compact_frames;
Addr next_compact;
uns page_shift() {
  return VA_PAGE_SIZE_BYTES == 4096 ? 12 : 21;
}
Addr leaf_flags() {
  return present | 4 | (VA_PAGE_SIZE_BYTES == 4096 ? 0 : TLB_PTE_LARGE);
}
Addr table_address(uns asid, Addr ordinal) {
  ASSERT(0, asid < (1u << 17));
  const Addr index = (ordinal * 0x9e3779b1ULL + 1) & ((1ULL << 28) - 1);
  return table_region | (Addr(asid) << 40) | (index << 12);
}
}  // namespace

Addr page_table_vpn(Addr va) {
  return (va & virtual_mask) >> page_shift();
}
uns page_table_leaf_level(void) {
  return VA_PAGE_SIZE_BYTES == 4096 ? 3 : 2;
}
Addr page_table_prefix(Addr vpn, uns level) {
  ASSERT(0, level <= page_table_leaf_level());
  return vpn >> (9 * (page_table_leaf_level() - level));
}
Addr page_table_root(uns asid) {
  return table_address(asid, 0);
}

Addr page_table_entry_address(Addr table, Addr vpn, uns level) {
  return table + 8 * (page_table_prefix(vpn, level) & 511);
}

Addr page_table_read(Addr pa) {
  auto it = tables.find(pa & ~4095ULL);
  return it == tables.end() ? 0 : it->second[(pa & 4095) / 8];
}

void page_table_reserve(uns asid, Addr vpn) {
  ASSERT(0, asid < (1u << 17));
  Addr k = (Addr(asid) << 36) | vpn;
  if (compact_frames.count(k))
    return;
  ASSERT(0, next_compact < compact_region);
  /* The sorted prepass fixes the ordinal independently of walk issue order. */
  compact_frames.emplace(k, compact_region | next_compact);
  next_compact += VA_PAGE_SIZE_BYTES;
}

Addr page_table_frame(uns asid, Addr vpn) {
  auto it = compact_frames.find((Addr(asid) << 36) | vpn);
  if (it != compact_frames.end())
    return it->second;
  if (asid < 128)
    return (Addr(asid) << 48) | (vpn << page_shift());
  FATAL_ERROR(0, "missing reserved frame for address space %u, VPN %llx", asid, vpn);
  return 0;
}

Addr page_table_map(uns asid, Addr vpn) {
  if (asid >= 128)
    page_table_reserve(asid, vpn);
  Addr base = page_table_root(asid);
  for (uns level = 0; level <= page_table_leaf_level(); ++level) {
    Addr slot = page_table_entry_address(base, vpn, level);
    Addr& entry = tables[base][(slot & 4095) / 8];
    if (level == page_table_leaf_level()) {
      if (!(entry & present))
        entry = page_table_frame(asid, vpn) | leaf_flags() | TLB_PTE_WRITABLE;
      return entry & TLB_FRAME_MASK;
    }
    if (!(entry & present)) {
      /* Disjoint breadth-first ordinal ranges for each prefix length. */
      const unsigned prefix_bits = 9 * (level + 1);
      const Addr first = ((1ULL << prefix_bits) - 1) / 511;
      entry = table_address(asid, first + page_table_prefix(vpn, level)) | present;
    }
    base = entry & ~4095ULL;
  }
  return 0;
}

static Addr leaf_slot(uns asid, Addr vpn) {
  Addr base = page_table_root(asid);
  for (uns level = 0; level < page_table_leaf_level(); ++level) {
    Addr entry = page_table_read(page_table_entry_address(base, vpn, level));
    if (!(entry & present))
      return 0;
    base = entry & ~4095ULL;
  }
  return page_table_entry_address(base, vpn, page_table_leaf_level());
}

Addr page_table_leaf(uns asid, Addr vpn) {
  return page_table_read(leaf_slot(asid, vpn));
}
Flag page_table_present(uns asid, Addr vpn) {
  return (page_table_leaf(asid, vpn) & present) != 0;
}
void page_table_map_frame(uns asid, Addr vpn, Addr frame, Flag writable, Flag executable) {
  ASSERT(0, !(frame & (VA_PAGE_SIZE_BYTES - 1)) && frame < table_region);
  page_table_map(asid, vpn);
  Addr pa = leaf_slot(asid, vpn);
  tables.at(pa & ~4095ULL)[(pa & 4095) / 8] =
      frame | leaf_flags() | (writable ? TLB_PTE_WRITABLE : 0) | (executable ? 0 : TLB_PTE_NX);
}
void page_table_unmap(uns asid, Addr vpn) {
  Addr pa = leaf_slot(asid, vpn);
  if (pa)
    tables.at(pa & ~4095ULL)[(pa & 4095) / 8] = 0;
}

void page_table_reset(void) {
  tables.clear();
  compact_frames.clear();
  next_compact = 0;
}
