#include "memory/page_table.h"

#include <array>
#include <unordered_map>

#include "globals/assert.h"

namespace {
constexpr Addr page_mask = (1ULL << 36) - 1;
constexpr Addr table_region = 1ULL << 57;
constexpr Addr compact_region = 1ULL << 55;
constexpr Addr present = 1;
using Page = std::array<Addr, 512>;
std::unordered_map<Addr, Page> tables;
std::unordered_map<Addr, Addr> compact_frames;
Addr next_compact;
uns layout_seed, table_layout_seed;
bool identity_layout;

/* Reversible permutation of a 36-bit page number. */
Addr permute(Addr n, uns seed) {
  n ^= seed;
  n ^= n >> 17;
  n = (n * 0x5bd1e995ULL) & page_mask;
  n ^= n >> 19;
  return n;
}

Addr table_address(uns asid, Addr ordinal) {
  ASSERT(0, asid < (1u << 17));
  return table_region | (Addr(asid) << 40) |
         (((ordinal * 0x9e3779b1ULL + table_layout_seed) & ((1ULL << 28) - 1)) << 12);
}
}  // namespace

Addr page_table_vpn(Addr va) {
  return (va >> 12) & page_mask;
}
Addr page_table_root(uns asid) {
  return table_address(asid, 0);
}

Addr page_table_entry_address(Addr table, Addr vpn, uns level) {
  ASSERT(0, level < 4);
  return table + 8 * ((vpn >> (9 * (3 - level))) & 511);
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
  Addr index = next_compact >> 12;
  /* The sorted prepass fixes the ordinal independently of walk issue order. */
  if (!identity_layout)
    index = (index * 0x5bd1e995ULL + layout_seed) & ((compact_region >> 12) - 1);
  compact_frames.emplace(k, compact_region | (index << 12));
  next_compact += 4096;
}

Addr page_table_frame(uns asid, Addr vpn) {
  auto it = compact_frames.find((Addr(asid) << 36) | vpn);
  if (it != compact_frames.end())
    return it->second;
  if (asid < 128)
    return (Addr(asid) << 48) | ((identity_layout ? vpn : permute(vpn, layout_seed)) << 12);
  FATAL_ERROR(0, "missing reserved frame for address space %u, VPN %llx", asid, vpn);
  return 0;
}

Addr page_table_map(uns asid, Addr vpn) {
  if (asid >= 128)
    page_table_reserve(asid, vpn);
  Addr base = page_table_root(asid);
  for (uns level = 0; level < 4; ++level) {
    Addr slot = page_table_entry_address(base, vpn, level);
    Addr& entry = tables[base][(slot & 4095) / 8];
    if (level == 3) {
      if (!(entry & present))
        entry = page_table_frame(asid, vpn) | present | TLB_PTE_WRITABLE | 4;
      return entry & TLB_FRAME_MASK;
    }
    if (!(entry & present)) {
      /* Disjoint breadth-first ordinal ranges for each prefix length. */
      const unsigned prefix_bits = 9 * (level + 1);
      const Addr first = ((1ULL << prefix_bits) - 1) / 511;
      entry = table_address(asid, first + (vpn >> (36 - prefix_bits))) | present;
    }
    base = entry & ~4095ULL;
  }
  return 0;
}

static Addr leaf_slot(uns asid, Addr vpn) {
  Addr base = page_table_root(asid);
  for (uns level = 0; level < 3; ++level) {
    Addr entry = page_table_read(page_table_entry_address(base, vpn, level));
    if (!(entry & present))
      return 0;
    base = entry & ~4095ULL;
  }
  return page_table_entry_address(base, vpn, 3);
}

Addr page_table_leaf(uns asid, Addr vpn) {
  return page_table_read(leaf_slot(asid, vpn));
}
Flag page_table_present(uns asid, Addr vpn) {
  return (page_table_leaf(asid, vpn) & present) != 0;
}
void page_table_map_frame(uns asid, Addr vpn, Addr frame, Flag writable, Flag executable) {
  ASSERT(0, !(frame & ~TLB_FRAME_MASK) && frame < table_region);
  page_table_map(asid, vpn);
  Addr pa = leaf_slot(asid, vpn);
  tables.at(pa & ~4095ULL)[(pa & 4095) / 8] =
      frame | present | 4 | (writable ? TLB_PTE_WRITABLE : 0) | (executable ? 0 : TLB_PTE_NX);
}
void page_table_unmap(uns asid, Addr vpn) {
  Addr pa = leaf_slot(asid, vpn);
  if (pa)
    tables.at(pa & ~4095ULL)[(pa & 4095) / 8] = 0;
}

void page_table_init(uns seed, uns table_seed, Flag identity) {
  page_table_done();
  layout_seed = seed;
  table_layout_seed = table_seed;
  identity_layout = identity;
}
void page_table_done(void) {
  tables.clear();
  compact_frames.clear();
  next_compact = 0;
}
