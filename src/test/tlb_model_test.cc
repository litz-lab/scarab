/* Link against the simulator and replace the timed and warmup PTE adapters.
 * Full frontend smoke tests cover the actual adapters. */
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <set>
#include <vector>

extern "C" {
#include "globals/global_vars.h"

#include "memory/memory.param.h"

#include "libs/cache_lib.h"
#include "memory/page_table.h"
#include "memory/tlb.h"

#include "statistics.h"
}

#define CHECK(x)                                           \
  do {                                                     \
    if (!(x)) {                                            \
      std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); \
      std::abort();                                        \
    }                                                      \
  } while (0)
namespace {
std::set<Addr> resident;
std::deque<std::pair<Counter, Addr>> returning;
Counter clock_now;
unsigned denials;
Addr line, victim;
Stat stats[NUM_GLOBAL_STATS]{};
Stat* stat_row = stats;

void tick() {
  ++clock_now;
  while (!returning.empty() && returning.front().first <= clock_now) {
    auto pa = returning.front().second;
    returning.pop_front();
    resident.insert(pa);
    tlb_pte_fill(0, pa, clock_now);
  }
  tlb_begin_cycle(0, clock_now);
}

void reset(char* mode) {
  if (tlb_enabled)
    tlb_done();
  std::fill(std::begin(stats), std::end(stats), Stat{});
  TLB_MODE = mode;
  clock_now = 0;
  resident.clear();
  returning.clear();
  tlb_init(1);
  tlb_begin_cycle(0, clock_now);
}
bool access(Tlb_Access& a, Addr va, Tlb_Kind kind) {
  return tlb_access(0, 0, kind, va, 8, 0x1357, FALSE, clock_now, &a);
}
void resolve(Tlb_Access& a, Addr va, Tlb_Kind kind) {
  Counter start = clock_now;
  while (!access(a, va, kind)) {
    CHECK(clock_now - start < 1500);
    tlb_end_cycle(0, clock_now);
    tick();
  }
}
void request(Addr va, Tlb_Kind kind) {
  Tlb_Access a{};
  resolve(a, va, kind);
}

void walk_tests() {
  char fixed[] = "fixed_walk", timed[] = "timed_walk";
  reset(fixed);
  request(0x400000, TLB_LOAD);
  CHECK(clock_now == 159 && GET_STAT_EVENT(0, TLB_PTW_READ) == 0);
  request(0x400008, TLB_LOAD);
  CHECK(clock_now == 159);
  reset(timed);
  denials = 3;
  request(0x400000, TLB_LOAD);
  CHECK(GET_STAT_EVENT(0, TLB_PTW_DENIED) == 3 && GET_STAT_EVENT(0, TLB_PTW_READ) == 4);
  request(0x400008, TLB_LOAD);
  CHECK(GET_STAT_EVENT(0, TLB_PTW_READ) == 4);
  request(0x401000, TLB_LOAD);
  CHECK(GET_STAT_EVENT(0, TLB_PTW_READ) == 5 && GET_STAT_EVENT(0, TLB_PTW_L1D_HIT) == 1);
  request(0x400000, TLB_FETCH);
  CHECK(GET_STAT_EVENT(0, TLB_FETCH_STLB_HIT) == 1 && GET_STAT_EVENT(0, TLB_WALK_START) == 2);
  tlb_invalidate(0, 0x400000);
  CHECK(!page_table_present(0, 0x400));
  Tlb_Access a{}, b{};
  CHECK(!access(a, 0x400000, TLB_LOAD));
  CHECK(!access(b, 0x400000, TLB_FETCH));
  tlb_cancel(0, &a);
  resolve(b, 0x400000, TLB_FETCH);
  CHECK(GET_STAT_EVENT(0, TLB_FETCH_MERGE) == 1 && GET_STAT_EVENT(0, TLB_WALK_START) == 3);
  reset(timed);
  std::array<Tlb_Access, 4> pending{};
  for (unsigned j = 0; j < 4; ++j)
    CHECK(!access(pending[j], 0x800000 + 4096 * j, TLB_LOAD));
  for (unsigned j = 0; j < 4; ++j)
    resolve(pending[j], 0x800000 + 4096 * j, TLB_LOAD);
  CHECK(GET_STAT_EVENT(0, TLB_WALK_COMPLETE) == 4 && GET_STAT_EVENT(0, TLB_PTW_LINE_MERGE) > 0);
  Tlb_Access stale{};
  CHECK(!access(stale, 0xc00000, TLB_LOAD));
  for (unsigned j = 0; j < 17; ++j) {
    tlb_end_cycle(0, clock_now);
    tick();
  }
  tlb_invalidate(0, 0xc00000);
  resolve(stale, 0xc00000, TLB_LOAD);
  CHECK(page_table_present(0, 0xc00));
  tlb_done();
}

void large_page_tests() {
  constexpr Addr page_size = 1ULL << 21;
  constexpr Addr base = (1ULL << 39) + (5ULL << 30) + 2 * page_size;
  constexpr Addr next = base + page_size;
  char timed[] = "timed_walk";
  CHECK(VA_PAGE_SIZE_BYTES == 4096);
  VA_PAGE_SIZE_BYTES = page_size;
  reset(timed);

  Tlb_Access fetch{};
  resolve(fetch, base + 0x1008, TLB_FETCH);
  CHECK(fetch.first_pa == base + 0x1008 && page_table_vpn(base) == base >> 21);
  CHECK(page_table_leaf(0, base >> 21) & TLB_PTE_LARGE);
  Addr private_frame = page_table_map(128, base >> 21);
  CHECK(!(private_frame & (page_size - 1)) && private_frame != base);
  CHECK(page_table_map(128, next >> 21) == private_frame + page_size);
  CHECK(GET_STAT_EVENT(0, TLB_PWC_MISS) == 1 && GET_STAT_EVENT(0, TLB_PTW_READ) == 3);
  CHECK(GET_STAT_EVENT(0, TLB_PTE_L4_READ) == 1 && GET_STAT_EVENT(0, TLB_PTE_L3_READ) == 1);
  CHECK(GET_STAT_EVENT(0, TLB_PTE_L2_READ) == 1 && GET_STAT_EVENT(0, TLB_PTE_L1_READ) == 0);
  // Only the root and PDP caches are probed before three 20-cycle reads.
  CHECK(GET_STAT_EVENT(0, TLB_WALK_COMPLETE_FETCH) == 1);
  CHECK(GET_STAT_EVENT(0, TLB_WALK_SERVICE_FETCH) == std::max(PWC1_CYCLES, PWC2_CYCLES) + 3 * 20);
  request(next - 8, TLB_FETCH);
  CHECK(GET_STAT_EVENT(0, TLB_FETCH_L1_HIT) == 1);

  // The first half hits the unified STLB. The next PD entry shares the first entry's cache line.
  Tlb_Access split{};
  resolve(split, next - 4, TLB_LOAD);
  CHECK(split.first_pa == next - 4 && GET_STAT_EVENT(0, TLB_LOAD_LOOKUP) == 2);
  CHECK(GET_STAT_EVENT(0, TLB_LOAD_STLB_HIT) == 1 && GET_STAT_EVENT(0, TLB_PWC_PDP) == 1);
  CHECK(GET_STAT_EVENT(0, TLB_PTW_READ) == 4 && GET_STAT_EVENT(0, TLB_PTW_L1D_HIT) == 1);
  CHECK(GET_STAT_EVENT(0, TLB_PTE_L2_READ) == 2 && GET_STAT_EVENT(0, TLB_PWC_PD) == 0);
  request(next + 0x12000, TLB_STORE);
  CHECK(GET_STAT_EVENT(0, TLB_STORE_L1_HIT) == 1);
  request(base + (1ULL << 30), TLB_LOAD);
  CHECK(GET_STAT_EVENT(0, TLB_PWC_ROOT) == 1 && GET_STAT_EVENT(0, TLB_PTW_READ) == 6);

  // Invalidate through a different offset, then remap to a nonidentity frame.
  tlb_invalidate(0, base + 0x14000);
  Addr pa;
  CHECK(!tlb_prefetch_addr(0, 0, TLB_FETCH, base, &pa));
  CHECK(!tlb_prefetch_addr(0, 0, TLB_LOAD, next - 8, &pa));
  CHECK(tlb_prefetch_addr(0, 0, TLB_LOAD, next, &pa) && pa == next);
  page_table_map_frame(0, base >> 21, 0, TRUE, TRUE);
  Tlb_Access remapped{};
  resolve(remapped, next - 8, TLB_LOAD);
  CHECK(remapped.first_pa == page_size - 8 && tlb_cache_addr(0, 0, next - 8) == page_size - 8);
  CHECK(tlb_prefetch_addr(0, 0, TLB_LOAD, next - 8, &pa) && pa == page_size - 8);

  reset(timed);
  tlb_warm(0, 0, TLB_FETCH, base, 8, base);
  CHECK(resident.size() == 3);
  request(next - 8, TLB_FETCH);
  CHECK(GET_STAT_EVENT(0, TLB_FETCH_L1_HIT) == 1);
  request(next, TLB_LOAD);
  CHECK(GET_STAT_EVENT(0, TLB_PWC_PDP) == 1 && GET_STAT_EVENT(0, TLB_PTW_L1D_HIT) == 1);
  CHECK(GET_STAT_EVENT(0, TLB_PTW_READ) == 1 && GET_STAT_EVENT(0, TLB_PTE_L2_READ) == 1);
  tlb_done();
  VA_PAGE_SIZE_BYTES = 4096;
}

void accounting_tests() {
  char fixed[] = "fixed_walk";
  reset(fixed);
  // The fetch joins the first load. Two overlapping load walks start one cycle apart.
  Tlb_Access a{}, b{}, fetch{}, store{};
  CHECK(!access(a, 0x400000, TLB_LOAD));
  CHECK(!access(fetch, 0x400000, TLB_FETCH));
  CHECK(!access(b, 0x401000, TLB_LOAD));
  CHECK(!access(store, 0x402000, TLB_STORE));
  resolve(a, 0x400000, TLB_LOAD);
  resolve(fetch, 0x400000, TLB_FETCH);
  resolve(b, 0x401000, TLB_LOAD);
  resolve(store, 0x402000, TLB_STORE);
  CHECK(GET_STAT_EVENT(0, TLB_WALK_COMPLETE_FETCH) == 0 && GET_STAT_EVENT(0, TLB_WALK_COMPLETE_LOAD) == 2);
  CHECK(GET_STAT_EVENT(0, TLB_WALK_ACTIVE_LOAD) == 151 && GET_STAT_EVENT(0, TLB_WALK_PENDING_LOAD) == 300);
  CHECK(GET_STAT_EVENT(0, TLB_WALK_SERVICE_LOAD) == 300 && GET_STAT_EVENT(0, TLB_WALK_SERVICE_STORE) == 150);
  CHECK(GET_STAT_EVENT(0, TLB_WALK_ACTIVE_STORE) == 150 && GET_STAT_EVENT(0, TLB_WALK_PENDING_STORE) == 150);
  CHECK(GET_STAT_EVENT(0, TLB_STALL_ANY_CYCLES) == 0);

  // Duplicate notifications, simultaneous fetch and retirement stalls, then an idle cycle.
  tlb_note_stall(0, TLB_FETCH);
  tlb_note_stall(0, TLB_STORE);
  tlb_note_stall(0, TLB_FETCH);
  tlb_end_cycle(0, clock_now);
  tick();
  tlb_end_cycle(0, clock_now);
  tick();
  tlb_note_stall(0, TLB_LOAD);
  tlb_end_cycle(0, clock_now);
  CHECK(GET_STAT_EVENT(0, TLB_ITLB_STALL_CYCLES) == 1);
  CHECK(GET_STAT_EVENT(0, TLB_LOAD_RETIRE_STALL_CYCLES) == 1 && GET_STAT_EVENT(0, TLB_STORE_RETIRE_STALL_CYCLES) == 1);
  CHECK(GET_STAT_EVENT(0, TLB_STALL_OVERLAP_CYCLES) == 1 && GET_STAT_EVENT(0, TLB_STALL_ANY_CYCLES) == 2);
  tlb_done();
}

void oracle_test() {
  struct Lru {
    std::vector<std::deque<Addr>> sets;
    unsigned ways;
    bool touch(Addr v) {
      auto& set = sets[v % sets.size()];
      auto it = std::find(set.begin(), set.end(), v);
      bool hit = it != set.end();
      if (hit)
        set.erase(it);
      else if (set.size() == ways)
        set.pop_back();
      set.push_front(v);
      return hit;
    }
  };
  ITLB_ENTRIES = 8;
  DTLB_ENTRIES = 8;
  STLB_ENTRIES = 16;
  ITLB_ASSOC = DTLB_ASSOC = STLB_ASSOC = 4;
  char fixed[] = "fixed_walk";
  reset(fixed);
  Lru l1[2] = {{std::vector<std::deque<Addr>>(2), 4}, {std::vector<std::deque<Addr>>(2), 4}};
  Lru stlb{std::vector<std::deque<Addr>>(4), 4};
  unsigned hits[3]{}, stlb_hits[3]{}, walks = 0;
  unsigned random = 7;
  for (unsigned i = 0; i < 700; ++i) {
    random = random * 1664525u + 1013904223u;
    auto kind = static_cast<Tlb_Kind>((random >> 15) % 3);
    Addr vpn = (random >> 7) % 29;
    if (l1[kind != TLB_FETCH].touch(vpn))
      ++hits[kind];
    else if (stlb.touch(vpn))
      ++stlb_hits[kind];
    else
      ++walks;
    request(vpn * 4096, kind);
    tlb_end_cycle(0, clock_now);
    tick();
    CHECK(GET_STAT_EVENT(0, TLB_FETCH_L1_HIT + kind) == hits[kind]);
    CHECK(GET_STAT_EVENT(0, TLB_FETCH_STLB_HIT + kind) == stlb_hits[kind]);
    CHECK(GET_STAT_EVENT(0, TLB_WALK_COMPLETE) == walks);
  }
  tlb_done();
}

void page_tests() {
  page_table_reset();
  std::set<Addr> frames;
  for (Addr v : {0ULL, 1ULL, 511ULL, 512ULL, 0xfffffffffULL}) {
    for (uns asid = 0; asid < 3; ++asid) {
      CHECK(!page_table_present(asid, v));
      auto pa = page_table_map(asid, v);
      CHECK(frames.insert(pa).second && !(pa & 4095));
      CHECK(page_table_present(asid, v));
      CHECK(pa == ((Addr(asid) << 48) | (v << 12)));
      Addr table = page_table_root(asid);
      for (unsigned level = 0; level < 4; ++level) {
        auto pte = page_table_read(page_table_entry_address(table, v, level));
        CHECK(pte & 1);
        table = pte & ~4095ULL;
      }
      CHECK(table == pa);
    }
  }
  Addr first = page_table_frame(1, 511);
  page_table_unmap(1, 511);
  CHECK(!page_table_present(1, 511) && page_table_present(2, 511));
  CHECK(page_table_map(1, 511) == first);
  Addr shared = page_table_frame(0, 511);
  page_table_map_frame(1, 11, shared, FALSE, FALSE);
  CHECK((page_table_leaf(1, 11) & TLB_FRAME_MASK) == shared && (page_table_leaf(1, 11) & TLB_PTE_NX));
  CHECK(!(page_table_leaf(1, 11) & TLB_PTE_WRITABLE));
  page_table_reset();
}

void policy_tests() {
  Cache c{};
  Cache_Request_Context instr{}, data{};
  instr.instruction = TRUE;
  for (auto repl : {REPL_LRU_REF, REPL_SRRIP}) {
    init_cache(&c, "test", 4, 4, 1, sizeof(Addr), repl);
    c.repl_miss_by_report = TRUE;
    for (Addr k = 0; k < 4; ++k)
      cache_insert_ctx(&c, 0, k, &line, &victim, &data);
    cache_lookup_ctx(&c, 0, &line, TRUE, &data);
    std::array<unsigned, 4> before{};
    for (unsigned w = 0; w < 4; ++w)
      before[w] = c.entries[0][w].reference_val;
    Flag valid;
    get_next_repl_line(&c, 0, 4, &victim, &valid);
    CHECK(valid && victim == 1);
    for (unsigned w = 0; w < 4; ++w)
      CHECK(before[w] == c.entries[0][w].reference_val);
    cache_insert_ctx(&c, 0, 4, &line, &victim, &data);
    CHECK(victim == 1 && !cache_lookup_ctx(&c, 1, &line, FALSE, &data));
    cache_release_translation_array(&c);
  }
  init_cache(&c, "test", 4, 4, 1, sizeof(Addr), REPL_TREE_PLRU);
  for (Addr k = 0; k < 4; ++k)
    cache_insert_ctx(&c, 0, k, &line, &victim, &data);
  cache_lookup_ctx(&c, 0, &line, TRUE, &data);
  cache_insert_ctx(&c, 0, 4, &line, &victim, &data);
  CHECK(victim == 2);
  cache_invalidate(&c, 1, &line);
  cache_insert_ctx(&c, 0, 5, &line, &victim, &data);
  CHECK(cache_lookup_ctx(&c, 4, &line, FALSE, &data) && cache_lookup_ctx(&c, 5, &line, FALSE, &data));
  cache_release_translation_array(&c);
  for (unsigned ways : {8u, 12u}) {
    std::vector<int> order(ways);
    std::vector<int> tags(ways, -1), freq(ways);
    std::vector<bool> is_i(ways);
    for (unsigned j = 0; j < ways; ++j)
      order[j] = j;
    init_cache(&c, "itp", ways, ways, 1, sizeof(Addr), REPL_ITP);
    auto reference = [&](unsigned k, bool source_i) {
      unsigned n = ways == 8 ? 3 : 4, rank;
      auto it = std::find(tags.begin(), tags.end(), int(k));
      unsigned w = it - tags.begin();
      if (it == tags.end()) {
        auto free = std::find(tags.begin(), tags.end(), -1);
        w = free == tags.end() ? order.back() : free - tags.begin();
        int evicted = tags[w];
        cache_insert_ctx(&c, 0, k, &line, &victim, source_i ? &instr : &data);
        if (evicted >= 0)
          CHECK(victim == unsigned(evicted));
        tags[w] = k;
        is_i[w] = source_i;
        freq[w] = 0;
        rank = source_i ? n : ways - 1;
      } else {
        CHECK(cache_lookup_ctx(&c, k, &line, TRUE, source_i ? &instr : &data));
        rank = is_i[w] ? (freq[w] >= 7 ? 0 : n) : ways - 1 - (ways == 8 ? 5 : 8);
        if (is_i[w])
          freq[w] = std::min(freq[w] + 1, 7);
      }
      order.erase(std::find(order.begin(), order.end(), w));
      order.insert(order.begin() + rank, w);
      if (std::find(tags.begin(), tags.end(), -1) == tags.end()) {
        Flag valid;
        get_next_repl_line(&c, 0, k, &victim, &valid);
        CHECK(valid && victim == unsigned(tags[order.back()]));
      }
    };
    for (unsigned j = 0; j < ways; ++j)
      reference(j, j % 2 == 0);
    for (unsigned j = 0; j < 10; ++j)
      reference(0, false);
    for (unsigned j = 0; j < 500; ++j)
      reference((j * 17 + j / 9) % 29, j % 3 != 0);
    cache_release_translation_array(&c);
  }
}
}  // namespace

extern "C" void __wrap_cmp_warm_pte(uns, Addr pa) {
  resident.insert(pa);
}

extern "C" Ptw_Read_Result __wrap_dcache_read_pte(uns, Addr pa) {
  if (denials) {
    --denials;
    return PTW_RETRY;
  }
  if (resident.count(pa))
    return PTW_L1D_HIT;
  returning.emplace_back(clock_now + 20, pa);
  return PTW_ISSUED;
}
int main() {
  global_stat_array = &stat_row;
  mystdout = stdout;
  mystderr = stderr;
  page_tests();
  policy_tests();
  walk_tests();
  large_page_tests();
  accounting_tests();
  oracle_test();
  std::puts("PASS: 4 KiB and 2 MiB walks, replacement, coalescing, invalidation, stall and walk counters");
}
