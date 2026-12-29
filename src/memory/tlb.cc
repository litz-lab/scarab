#include "memory/tlb.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <list>
#include <memory>
#include <unordered_map>
#include <vector>

extern "C" {
#include "globals/assert.h"
#include "globals/global_vars.h"

#include "memory/memory.param.h"

#include "libs/cache_lib.h"

#include "statistics.h"
}
#include "memory/page_table.h"

Flag tlb_enabled;
namespace {
enum class Stage {
  Lookup,
  Stlb,
  WalkQueue,
  Probe,
  Read,
  Memory,
  Returned,
  Fixed,
  Finished,
  Invalid
};
struct Miss {
  Counter id, ready, start, accepted;
  Addr vpn, base = 0, pte = 0, leaf = 0;
  uns asid, waiting = 0, sides = 0, level = 0, denials = 0;
  Counter last_attempt = MAX_CTR;
  Tlb_Kind kind;
  Tlb_Kind walk_origin;  // Preserve the first requester even if a fetch joins in the same cycle.
  Stage stage;
  Addr pc;
};
struct Core {
  Cache l1[2]{}, stlb{}, pwc[3]{};
  std::vector<std::pair<Counter, uns>> pid_changes;
  uns current_asid = 0, process_count = 0;
  uns64 last_pid = ~0ULL;
  std::list<Miss> misses;
  Counter serial = 0, clock = 0;
  uns i_ports = 0;
  std::array<bool, TLB_STORE + 1> stall{};
  bool favor_i = true;
};
std::vector<std::unique_ptr<Core>> cores;
std::unordered_map<Counter, uns> spaces;
bool fixed_mode, ideal[2];
uns probe_cycles;
Counter mapping_epoch;
std::unordered_map<Addr, Counter> invalidated;
constexpr Addr core_mask = (1ULL << 58) - 1;

unsigned side(Tlb_Kind k) {
  return k == TLB_FETCH ? 0 : 1;
}
Addr key(uns asid, Addr vpn) {
  return (Addr(asid) << 36) | vpn;
}
Addr prefix_key(uns asid, Addr vpn, uns level) {
  return key(asid, page_table_prefix(vpn, level));
}
Addr translated_address(uns core, Addr va, Addr leaf) {
  return (Addr(core) << 58) | (leaf & TLB_FRAME_MASK) | (va & (VA_PAGE_SIZE_BYTES - 1));
}
Cache_Request_Context context(const Miss& m) {
  return {m.pc, m.asid, static_cast<Flag>(m.kind == TLB_FETCH), static_cast<Flag>(m.kind == TLB_STORE), FALSE, TRUE};
}

void* lookup(Cache& c, Addr k, bool update, Cache_Request_Context* ctx = nullptr) {
  Addr line;
  return cache_lookup_ctx(&c, k, &line, update, ctx);
}
/* Only non-leaf levels supply child-table pointers. A 2 MiB page ends at the PD. */
uns probe_prefixes(Core& c, uns asid, Addr vpn, Addr& base) {
  for (uns level = page_table_leaf_level(); level > 0; --level) {
    auto* child = static_cast<Addr*>(lookup(c.pwc[level - 1], prefix_key(asid, vpn, level - 1), true));
    if (child) {
      base = *child;
      return level;
    }
  }
  base = page_table_root(asid);
  return 0;
}
void insert(Cache& c, uns core, Addr k, Addr value, Cache_Request_Context* ctx) {
  if (lookup(c, k, false))
    return;
  Addr line, victim;
  auto* slot = static_cast<Addr*>(cache_insert_ctx(&c, core, k, &line, &victim, ctx));
  ASSERT(core, slot);
  *slot = value;
}
Repl_Policy policy(const char* s) {
  if (!strcmp(s, "lru"))
    return REPL_LRU_REF;
  if (!strcmp(s, "tree_plru"))
    return REPL_TREE_PLRU;
  if (!strcmp(s, "srrip"))
    return REPL_SRRIP;
  if (!strcmp(s, "drrip"))
    return REPL_DRRIP;
  if (!strcmp(s, "itp"))
    return REPL_ITP;
  if (!strcmp(s, "random"))
    return REPL_RANDOM;
  if (!strcmp(s, "brrip"))
    return REPL_BRRIP;
  FATAL_ERROR(0, "unknown TLB replacement policy %s", s);
  return REPL_LRU_REF;
}

void array(Cache& c, const char* name, uns entries, uns ways, Repl_Policy repl) {
  ASSERTM(0, ways && ways <= 255 && entries && entries % ways == 0, "bad %s geometry", name);
  init_cache(&c, name, entries, ways, 1, sizeof(Addr), repl);
  c.repl_miss_by_report = TRUE;
}
bool walking(Stage s) {
  return s == Stage::Probe || s == Stage::Read || s == Stage::Memory || s == Stage::Returned || s == Stage::Fixed;
}
bool live(const Miss& m) {
  return m.stage != Stage::Finished && m.stage != Stage::Invalid;
}

Miss* pending(Core& c, Addr vpn, uns asid) {
  for (auto& m : c.misses)
    if (live(m) && m.vpn == vpn && m.asid == asid)
      return &m;
  return nullptr;
}
Miss* ticket(Core& c, Counter id) {
  for (auto& m : c.misses)
    if (m.id == id)
      return &m;
  return nullptr;
}
bool capacity(const Core& c, unsigned s, bool distinct) {
  uns shared = 0, local = 0;
  for (const auto& m : c.misses) {
    if (!live(m))
      continue;
    ++shared;
    local += !!(m.sides & (1u << s));
  }
  return (!distinct || shared < STLB_MISS_SLOTS) && local < (s ? DTLB_MISS_SLOTS : ITLB_MISS_SLOTS);
}
void finish(uns proc, Core& c, Miss& m, bool fill_stlb) {
  auto ctx = context(m);
  Addr k = key(m.asid, m.vpn);
  ASSERT(proc, m.leaf & 1);
  if (fill_stlb)
    insert(c.stlb, proc, k, m.leaf, &ctx);
  for (uns s = 0; s < 2; ++s)
    if (m.sides & (1u << s))
      insert(c.l1[s], proc, k, m.leaf, &ctx);
  m.stage = Stage::Finished;
}
void record_walk(uns proc, const Core& c, const Miss& m) {
  Counter elapsed = c.clock - m.start;
  STAT_EVENT(proc, TLB_WALK_COMPLETE);
  STAT_EVENT(proc, TLB_WALK_COMPLETE_FETCH + m.walk_origin);
  INC_STAT_EVENT(proc, TLB_WALK_SERVICE_FETCH + m.walk_origin, elapsed);
  INC_STAT_EVENT(proc, TLB_WALK_LATENCY, elapsed);
  STAT_EVENT(proc, elapsed < 32    ? TLB_WALK_LT32
                   : elapsed < 128 ? TLB_WALK_LT128
                   : elapsed < 256 ? TLB_WALK_LT256
                   : elapsed < 512 ? TLB_WALK_LT512
                                   : TLB_WALK_GE512);
}
void consume_pte(uns proc, Core& c, Miss& m) {
  Addr entry = page_table_read(m.pte);
  ASSERTM(proc, entry & 1, "missing mapped PTE for vpn %llx", m.vpn);
  Addr base = entry & TLB_FRAME_MASK;
  if (m.level < page_table_leaf_level()) {
    auto ctx = context(m);
    insert(c.pwc[m.level], proc, prefix_key(m.asid, m.vpn, m.level), base, &ctx);
    m.base = base;
    m.level++;
    m.stage = Stage::Read;
  } else {
    ASSERT(proc, (m.level == 2) == !!(entry & TLB_PTE_LARGE));
    m.leaf = entry;
    record_walk(proc, c, m);
    finish(proc, c, m, true);
  }
}
void advance(uns proc, Core& c, Miss& m) {
  if (m.ready > c.clock)
    return;
  auto ctx = context(m);
  Addr k = key(m.asid, m.vpn);
  switch (m.stage) {
    case Stage::Stlb:
      if (auto* leaf = static_cast<Addr*>(lookup(c.stlb, k, true, &ctx))) {
        m.leaf = *leaf;
        STAT_EVENT(proc, TLB_FETCH_STLB_HIT + m.kind);
        finish(proc, c, m, false);
      } else {
        STAT_EVENT(proc, TLB_DEMAND_STLB_MISS);
        cache_report_miss_ctx(&c.stlb, proc, k, &ctx);
        m.stage = Stage::WalkQueue;
      }
      break;
    case Stage::Probe:
      m.level = probe_prefixes(c, m.asid, m.vpn, m.base);
      if (m.level)
        STAT_EVENT(proc, TLB_PWC_ROOT + m.level - 1);
      else
        STAT_EVENT(proc, TLB_PWC_MISS);
      m.stage = Stage::Read;
      break;
    case Stage::Returned:
      consume_pte(proc, c, m);
      break;
    case Stage::Fixed:
      m.leaf = page_table_leaf(m.asid, m.vpn);
      record_walk(proc, c, m);
      finish(proc, c, m, true);
      break;
    default:
      break;
  }
}
void issue_read(uns proc, Core& c, Miss& m) {
  if (m.last_attempt == c.clock)
    return;
  m.last_attempt = c.clock;
  STAT_EVENT(proc, TLB_PTW_ATTEMPT);
  m.pte = page_table_entry_address(m.base, m.vpn, m.level);
  Addr line = m.pte & ~63ULL;
  for (const auto& other : c.misses) {
    if (other.stage != Stage::Memory || (other.pte & ~63ULL) != line)
      continue;
    m.stage = Stage::Memory;
    STAT_EVENT(proc, TLB_PTW_LINE_MERGE);
    STAT_EVENT(proc, TLB_PTW_READ);
    STAT_EVENT(proc, TLB_PTE_L4_READ + m.level);
    return;
  }
  auto result = dcache_read_pte(proc, line | (Addr(proc) << 58));
  if (result == PTW_RETRY) {
    if (m.denials < TLB_PTW_MAX_DENIALS)
      ++m.denials;
    STAT_EVENT(proc, TLB_PTW_DENIED);
    return;
  }
  m.denials = 0;
  STAT_EVENT(proc, TLB_PTW_READ);
  STAT_EVENT(proc, TLB_PTE_L4_READ + m.level);
  if (result == PTW_L1D_HIT) {
    STAT_EVENT(proc, TLB_PTW_L1D_HIT);
    m.stage = Stage::Returned;
    m.ready = c.clock + DCACHE_CYCLES;
  } else
    m.stage = Stage::Memory;
}

void accept_leaf(uns proc, Addr va, Tlb_Kind kind, Addr vpn, Addr leaf, Tlb_Access* a) {
  ASSERTM(proc,
          (leaf & 1) && (kind != TLB_STORE || (leaf & TLB_PTE_WRITABLE)) && (kind != TLB_FETCH || !(leaf & TLB_PTE_NX)),
          "access denied for VA %llx", va);
  if (vpn == page_table_vpn(va))
    a->first_pa = translated_address(proc, va, leaf);
}

Miss& new_miss(Core& c, uns asid, Tlb_Kind kind, Addr vpn, Addr pc, Counter ready) {
  Miss m{};
  m.id = ++c.serial;
  m.accepted = c.clock;
  m.asid = asid;
  m.kind = kind;
  m.walk_origin = kind;
  m.pc = pc;
  m.vpn = vpn;
  m.ready = ready;
  m.stage = Stage::Lookup;
  c.misses.push_back(m);
  return c.misses.back();
}
}  // namespace

void tlb_init(uns count) {
  tlb_enabled = strcmp(TLB_MODE, "perfect") != 0;
  if (!tlb_enabled)
    return;
  fixed_mode = !strcmp(TLB_MODE, "fixed_walk");
  ASSERTM(0, fixed_mode || !strcmp(TLB_MODE, "timed_walk"), "invalid --tlb_mode");
  if (VA_PAGE_SIZE_BYTES != 4096 && VA_PAGE_SIZE_BYTES != 2097152)
    FATAL_ERROR(0, "modeled TLBs require --va_page_size_bytes 4096 or 2097152");
  ASSERT(0, NUM_ADDR_NON_SIGN_EXTEND_BITS == 48 && DCACHE_LINE_SIZE == 64 && ICACHE_LINE_SIZE == 64);
  ASSERT(0, TLB_WALKERS && TLB_WALK_ISSUE && TLB_STLB_PORTS && TLB_ITLB_PORTS && STLB_MISS_SLOTS && ITLB_MISS_SLOTS &&
                DTLB_MISS_SLOTS && ITLB_CYCLES && DTLB_CYCLES && STLB_CYCLES);
  ASSERT(0, !strcmp(TLB_IDEAL_SIDE, "none") || !strcmp(TLB_IDEAL_SIDE, "i") || !strcmp(TLB_IDEAL_SIDE, "d") ||
                !strcmp(TLB_IDEAL_SIDE, "both"));
  ideal[0] = !strcmp(TLB_IDEAL_SIDE, "i") || !strcmp(TLB_IDEAL_SIDE, "both");
  ideal[1] = !strcmp(TLB_IDEAL_SIDE, "d") || !strcmp(TLB_IDEAL_SIDE, "both");
  page_table_reset();
  const uns latencies[] = {PWC1_CYCLES, PWC2_CYCLES, PWC3_CYCLES};
  probe_cycles = *std::max_element(latencies, latencies + page_table_leaf_level());
  for (uns n = 0; n < count; ++n) {
    cores.emplace_back(new Core);
    Core& c = *cores.back();
    array(c.l1[0], "ITLB", ITLB_ENTRIES, ITLB_ASSOC, policy(ITLB_REPL));
    array(c.l1[1], "DTLB", DTLB_ENTRIES, DTLB_ASSOC, policy(DTLB_REPL));
    array(c.stlb, "STLB", STLB_ENTRIES, STLB_ASSOC, policy(STLB_REPL));
    const uns sizes[] = {PWC1_ENTRIES, PWC2_ENTRIES, PWC3_ENTRIES};
    for (uns i = 0; i < page_table_leaf_level(); i++)
      array(c.pwc[i], "PWC", sizes[i], sizes[i], REPL_LRU_REF);
  }
}

uns tlb_asid(uns core, uns64 pid) {
  if (!tlb_enabled)
    return 0;
  /* Independent input shards have separate namespaces even when Linux reused a PID. */
  Counter id = (Counter(core) << 32) | (pid & 0xffffffff);
  auto found = spaces.find(id);
  if (found != spaces.end())
    return found->second;
  uns asid = cores[core]->process_count++ * cores.size() + core;
  ASSERTM(core, asid < (1u << 17), "simulated page-table address pool exhausted");
  spaces.emplace(id, asid);
  return asid;
}

void tlb_trace_pid(uns core, Counter uid, uns64 pid) {
  auto& c = *cores[core];
  if (pid == c.last_pid)
    return;
  c.last_pid = pid;
  auto& changes = c.pid_changes;
  uns asid = tlb_asid(core, pid);
  if (changes.empty() || changes.back().second != asid)
    changes.emplace_back(uid, asid);
}
uns tlb_trace_asid(uns core, Counter uid) {
  auto& changes = cores[core]->pid_changes;
  auto it = std::upper_bound(changes.begin(), changes.end(), uid, [](Counter n, const auto& e) { return n < e.first; });
  return it == changes.begin() ? core : std::prev(it)->second;
}
void tlb_set_fetch_asid(uns core, uns asid) {
  cores[core]->current_asid = asid;
}
uns tlb_current_asid(uns core) {
  return cores[core]->current_asid;
}

void tlb_begin_cycle(uns proc, Counter cycle) {
  Core& c = *cores[proc];
  c.clock = cycle;
  c.i_ports = 0;
  c.stall.fill(false);
  for (auto& m : c.misses)
    advance(proc, c, m);
  uns active = 0, queued = 0;
  uns occupied[TLB_STORE + 1]{};
  for (auto& m : c.misses) {
    if (walking(m.stage)) {
      ++active;
      ++occupied[m.walk_origin];
    }
    queued += m.stage == Stage::WalkQueue;
  }
  INC_STAT_EVENT(proc, TLB_WALK_QUEUE_CYCLES, queued);
  if (active)
    STAT_EVENT(proc, TLB_WALK_ACTIVE_CYCLES);
  INC_STAT_EVENT(proc, TLB_WALK_PENDING_CYCLES, active);
  for (uns i = 0; i < TLB_WALK_ISSUE && active < TLB_WALKERS && queued; ++i) {
    auto it = std::find_if(c.misses.begin(), c.misses.end(), [](const Miss& m) { return m.stage == Stage::WalkQueue; });
    auto& m = *it;
    m.stage = fixed_mode ? Stage::Fixed : Stage::Probe;
    m.start = cycle;
    m.ready = cycle + (fixed_mode ? TLB_FIXED_WALK_CYCLES : probe_cycles);
    active++;
    ++occupied[m.walk_origin];
    queued--;
    STAT_EVENT(proc, TLB_WALK_START);
    STAT_EVENT(proc, TLB_DEMAND_WALKS);
  }
  // Unlike the pre-admission aggregates above, these include the cycle a walk acquires its slot.
  for (unsigned origin = TLB_FETCH; origin <= TLB_STORE; ++origin) {
    if (occupied[origin]) {
      STAT_EVENT(proc, TLB_WALK_ACTIVE_FETCH + origin);
      INC_STAT_EVENT(proc, TLB_WALK_PENDING_FETCH + origin, occupied[origin]);
    }
  }
  for (unsigned n = 0; n < TLB_STLB_PORTS; n++) {
    Miss* best = nullptr;
    for (auto& m : c.misses)
      if (m.stage == Stage::Lookup && m.ready <= cycle &&
          (!best || m.ready < best->ready ||
           (m.ready == best->ready && (m.kind == TLB_FETCH) == c.favor_i && (best->kind == TLB_FETCH) != c.favor_i)))
        best = &m;
    if (!best)
      break;
    c.favor_i = best->kind != TLB_FETCH;
    best->stage = Stage::Stlb;
    best->ready = cycle + STLB_CYCLES;
    STAT_EVENT(proc, TLB_FETCH_STLB_LOOKUP + best->kind);
  }
  c.misses.remove_if([](const Miss& m) { return !live(m) && !m.waiting; });
  if (TLB_PTW_MAX_DENIALS)
    for (auto& m : c.misses)
      if (m.stage == Stage::Read && m.denials >= TLB_PTW_MAX_DENIALS)
        issue_read(proc, c, m);
}

void tlb_note_stall(uns proc, Tlb_Kind kind) {
  cores[proc]->stall[kind] = true;
}

void tlb_end_cycle(uns proc, Counter cycle) {
  Core& c = *cores[proc];
  const bool fetch = c.stall[TLB_FETCH];
  const bool load = c.stall[TLB_LOAD];
  const bool store = c.stall[TLB_STORE];
  ASSERT(proc, !(load && store));  // A single operation is at the head of the ROB.
  if (fetch)
    STAT_EVENT(proc, TLB_ITLB_STALL_CYCLES);
  if (load)
    STAT_EVENT(proc, TLB_LOAD_RETIRE_STALL_CYCLES);
  if (store)
    STAT_EVENT(proc, TLB_STORE_RETIRE_STALL_CYCLES);
  if (fetch && (load || store))
    STAT_EVENT(proc, TLB_STALL_OVERLAP_CYCLES);
  if (fetch || load || store)
    STAT_EVENT(proc, TLB_STALL_ANY_CYCLES);
  for (auto& m : c.misses)
    if (m.stage == Stage::Read)
      issue_read(proc, c, m);
}

static Flag access_range(uns proc, uns asid, Tlb_Kind kind, Addr va, uns64 bytes, Addr pc, uns64 demand_bytes,
                         Counter cycle, Tlb_Access* a) {
  if (!tlb_enabled)
    return TRUE;
  if (a->started && a->epoch != mapping_epoch) {
    Addr first = page_table_vpn(va), last = page_table_vpn(va + std::max<Addr>(bytes, 1) - 1);
    for (Addr v = first; v <= last; ++v) {
      auto changed = invalidated.find(key(asid, v));
      if (changed != invalidated.end() && changed->second > a->epoch) {
        tlb_cancel(proc, a);
        break;
      }
    }
    a->epoch = mapping_epoch;
  }
  if (a->complete)
    return TRUE;
  Core& c = *cores[proc];
  unsigned s = side(kind);
  if (!a->started && !bytes && s)
    STAT_EVENT(proc, TLB_DATA_SIZE_UNKNOWN);
  if (!a->started) {
    a->epoch = mapping_epoch;
    a->started = TRUE;
    a->cursor = page_table_vpn(va);
  }
  Addr last = page_table_vpn(va + std::max<Addr>(bytes, 1) - 1);
  if (last < a->cursor && !a->ticket)
    last = a->cursor;
  while (a->cursor <= last) {
    Addr v = a->cursor, k = key(asid, v);
    bool speculative = !demand_bytes || v > page_table_vpn(va + demand_bytes - 1);
    if (a->ticket) {
      auto* m = ticket(c, a->ticket);
      ASSERT(proc, m && m->waiting);
      if (live(*m))
        return FALSE;
      m->waiting--;
      a->ticket = 0;
      if (m->stage != Stage::Invalid) {
        accept_leaf(proc, va, kind, v, m->leaf, a);
        ++a->cursor;
        continue;
      }
    }
    if (a->ready) {
      if (cycle < a->ready)
        return FALSE;
      a->ready = 0;
      ++a->cursor;
      continue;
    }
    if (!page_table_present(asid, v)) {
      if (speculative) {
        a->excluded |= kind != TLB_FETCH || v == page_table_vpn(va);
        STAT_EVENT(proc, TLB_SPEC_UNKNOWN);
        ++a->cursor;
        continue;
      }
      page_table_map(asid, v);
    }
    if (ideal[s]) {
      accept_leaf(proc, va, kind, v, page_table_leaf(asid, v), a);
      ++a->cursor;
      continue;
    }
    if (!s && c.i_ports >= TLB_ITLB_PORTS) {
      STAT_EVENT(proc, TLB_L1_PORT_BLOCKED);
      return FALSE;
    }
    auto* m = pending(c, v, asid);
    bool hit = lookup(c.l1[s], k, false);
    if (!hit && (!m || !(m->sides & (1u << s))) && !capacity(c, s, !m)) {
      STAT_EVENT(proc, TLB_QUEUE_FULL);
      return FALSE;
    }
    if (!s)
      ++c.i_ports;
    if (speculative)
      STAT_EVENT(proc, TLB_SPEC_MAPPED);
    STAT_EVENT(proc, TLB_FETCH_LOOKUP + kind);
    Cache_Request_Context ctx = {pc, asid, static_cast<Flag>(!s), static_cast<Flag>(kind == TLB_STORE), FALSE, TRUE};
    if (hit) {
      accept_leaf(proc, va, kind, v, *static_cast<Addr*>(lookup(c.l1[s], k, true, &ctx)), a);
      STAT_EVENT(proc, TLB_FETCH_L1_HIT + kind);
      Counter cycles = s ? DTLB_CYCLES : ITLB_CYCLES;
      if (cycles > 1) {
        a->ready = cycle + cycles - 1;
        if (v == last && v == page_table_vpn(va))
          a->l1_hit_done = a->ready;
        return FALSE;
      }
      ++a->cursor;
      continue;
    }
    cache_report_miss_ctx(&c.l1[s], proc, k, &ctx);
    if (!m)
      m = &new_miss(c, asid, kind, v, pc, cycle + (s ? DTLB_CYCLES : ITLB_CYCLES));
    else {
      STAT_EVENT(proc, TLB_FETCH_MERGE + kind);
      if (cycle == m->accepted && kind == TLB_FETCH) {
        m->kind = kind;
        m->pc = pc;
      }
    }
    m->sides |= 1u << s;
    ++m->waiting;
    a->ticket = m->id;
    return FALSE;
  }
  a->complete = TRUE;
  return TRUE;
}
Flag tlb_access(uns proc, uns asid, Tlb_Kind kind, Addr va, uns64 bytes, Addr pc, Flag speculative, Counter cycle,
                Tlb_Access* a) {
  return access_range(proc, asid, kind, va, bytes, pc, speculative ? 0 : std::max<Addr>(bytes, 1), cycle, a);
}
Flag tlb_fetch(uns proc, uns asid, Addr va, uns64 bytes, uns64 demand_bytes, Counter cycle, Tlb_Access* a) {
  return access_range(proc, asid, TLB_FETCH, va, bytes, va, demand_bytes, cycle, a);
}
void tlb_cancel(uns core, Tlb_Access* a) {
  if (a->ticket) {
    auto* m = ticket(*cores[core], a->ticket);
    ASSERT(core, m && m->waiting);
    --m->waiting;
  }
  *a = {};
}
Addr tlb_cache_addr(uns core, uns asid, Addr va) {
  if (!tlb_enabled)
    return va;
  Addr leaf = page_table_leaf(asid, page_table_vpn(va));
  ASSERTM(core, leaf & 1, "untranslated cache access at %llx", va);
  return translated_address(core, va, leaf);
}
Flag tlb_prefetch_addr(uns core, uns asid, Tlb_Kind kind, Addr va, Addr* pa) {
  if (!tlb_enabled) {
    *pa = va;
    return TRUE;
  }
  Core& c = *cores[core];
  Addr v = page_table_vpn(va), k = key(asid, v);
  const Addr* resident = static_cast<const Addr*>(lookup(c.l1[side(kind)], k, false));
  if (!resident)
    resident = static_cast<const Addr*>(lookup(c.stlb, k, false));
  Addr leaf = resident ? *resident : ideal[side(kind)] ? page_table_leaf(asid, v) : 0;
  if (!(leaf & 1) || (kind == TLB_FETCH && (leaf & TLB_PTE_NX))) {
    STAT_EVENT(core, TLB_PREF_CACHE_DROP);
    return FALSE;
  }
  *pa = translated_address(core, va, leaf);
  return TRUE;
}
void tlb_pte_fill(uns core, Addr line, Counter cycle) {
  if (!tlb_enabled)
    return;
  for (auto& m : cores[core]->misses)
    if (m.stage == Stage::Memory && (m.pte & ~63ULL) == (line & core_mask)) {
      m.stage = Stage::Returned;
      m.ready = cycle;
    }
}
void tlb_invalidate(uns asid, Addr va) {
  Addr v = page_table_vpn(va), k = key(asid, v), line;
  invalidated[k] = ++mapping_epoch;
  page_table_unmap(asid, v);
  for (uns core = 0; core < cores.size(); ++core)
    STAT_EVENT(core, TLB_SHOOTDOWN);
  for (auto& cp : cores) {
    auto& c = *cp;
    for (auto& l : c.l1)
      cache_invalidate(&l, k, &line);
    cache_invalidate(&c.stlb, k, &line);
    for (uns l = 0; l < page_table_leaf_level(); l++)
      cache_invalidate(&c.pwc[l], prefix_key(asid, v, l), &line);
    for (auto& m : c.misses)
      if (m.asid == asid && m.vpn == v)
        m.stage = Stage::Invalid;
  }
}
/* Functional warmup keeps replacement and PTE cache state, without advancing core time. */
static void warm_walk(uns proc, Core& c, uns asid, Addr v, Cache_Request_Context& ctx) {
  if (fixed_mode)
    return;
  Addr base;
  for (uns level = probe_prefixes(c, asid, v, base); level <= page_table_leaf_level(); ++level) {
    Addr pa = page_table_entry_address(base, v, level);
    cmp_warm_pte(proc, (Addr(proc) << 58) | (pa & ~63ULL));
    if (level < page_table_leaf_level()) {
      base = page_table_read(pa) & TLB_FRAME_MASK;
      insert(c.pwc[level], proc, prefix_key(asid, v, level), base, &ctx);
    }
  }
}
void tlb_warm(uns proc, uns asid, Tlb_Kind kind, Addr va, uns64 bytes, Addr pc) {
  auto& c = *cores[proc];
  unsigned s = side(kind);
  Addr first = page_table_vpn(va), last = page_table_vpn(va + std::max<Addr>(1, bytes) - 1);
  for (Addr v = first; v <= last; v++) {
    page_table_map(asid, v);
    Addr frame = page_table_leaf(asid, v), k = key(asid, v);
    if (ideal[s])
      continue;
    Cache_Request_Context ctx = {pc, asid, static_cast<Flag>(!s), static_cast<Flag>(kind == TLB_STORE), FALSE, TRUE};
    if (lookup(c.l1[s], k, true, &ctx))
      continue;
    cache_report_miss_ctx(&c.l1[s], proc, k, &ctx);
    if (!lookup(c.stlb, k, true, &ctx)) {
      cache_report_miss_ctx(&c.stlb, proc, k, &ctx);
      warm_walk(proc, c, asid, v, ctx);
      insert(c.stlb, proc, k, frame, &ctx);
    }
    insert(c.l1[s], proc, k, frame, &ctx);
  }
}
void tlb_done(void) {
  for (auto& c : cores) {
    for (auto& cache : c->l1)
      cache_release_translation_array(&cache);
    cache_release_translation_array(&c->stlb);
    for (auto& cache : c->pwc)
      cache_release_translation_array(&cache);
  }
  cores.clear();
  spaces.clear();
  invalidated.clear();
  mapping_epoch = 0;
  page_table_reset();
  tlb_enabled = FALSE;
}
