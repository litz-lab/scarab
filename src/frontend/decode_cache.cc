/*
 * Copyright 2026 University of California Santa Cruz
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/***************************************************************************************
 * File         : decode_cache.cc
 * Author       : Litz Lab
 * Date         : 11/2026
 * Description  : Per-core cache of decoded trace instructions, keyed by PC
 ***************************************************************************************/

#include "frontend/decode_cache.h"

#include <cstddef>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "globals/assert.h"
#include "globals/utils.h"

#include "statistics.h"

// {PC, instruction bytes}: the first and last 8 bytes and the size, as fill_in_basic_info stores them
struct EncodingKey {
  uint64_t pc, lsb, msb;
  uint8_t size;
  bool operator==(const EncodingKey& o) const { return pc == o.pc && lsb == o.lsb && msb == o.msb && size == o.size; }
};
struct EncodingKeyHash {
  size_t operator()(const EncodingKey& k) const {
    uint64_t h = k.pc * 0x9E3779B97F4A7C15ULL;
    h ^= k.lsb + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h ^= k.msb + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    return h ^ k.size;
  }
};
static_assert(offsetof(DecodedInst, inst) == 0, "InstInfo aliases DecodedInst* with its inst");
static std::unordered_map<EncodingKey, DecodedInst, EncodingKeyHash> encodings[MAX_NUM_PROCS];
static std::unordered_map<EncodingKey, DecodedInst, EncodingKeyHash> patches[MAX_NUM_PROCS];
struct PcEntry {
  DecodedInst* current = nullptr;        // the encoding the readers see
  const DecodedInst* fetched = nullptr;  // current, once fetched on the path
  uint64_t fetched_uid = 0;              // inst_uid of that first on-path fetch
};
static std::unordered_map<uint64_t, PcEntry> pcs[MAX_NUM_PROCS];
// The PCs fetched on the path, ordered, for the next one after a never-fetched PC
static std::map<uint64_t, const PcEntry*> fetched_pcs[MAX_NUM_PROCS];

// pc's entry, from prev's successor links if pc followed prev before; links pc after prev otherwise
static PcEntry* pc_entry_after(uns proc_id, DecodedInst* prev, uint64_t pc) {
  if (prev)
    for (const auto& s : prev->succ)
      if (s.entry && s.pc == pc)
        return s.entry;
  auto it = pcs[proc_id].find(pc);
  if (it == pcs[proc_id].end())
    return nullptr;
  if (prev)
    prev->succ[pc == prev->trace_pc + prev->inst.size ? 0 : 1] = {pc, &it->second};
  return &it->second;
}

DecodedInst* decode_cache_find_after(uns proc_id, DecodedInst* prev, uint64_t pc) {
  const PcEntry* e = pc_entry_after(proc_id, prev, pc);
  return e ? e->current : nullptr;
}

DecodedInst* decode_cache_find(uns proc_id, uint64_t pc) {
  auto it = pcs[proc_id].find(pc);
  return it == pcs[proc_id].end() ? nullptr : it->second.current;
}

static void note_fetch(uns proc_id, uint64_t pc, PcEntry& e, uint64_t inst_uid) {
  if (e.fetched != e.current) {
    e.fetched = e.current;
    e.fetched_uid = inst_uid;
    if (fetched_pcs[proc_id].emplace(pc, &e).second)
      STAT_EVENT(proc_id, WP_VNOP_INDEX_INSERT);
  }
}

void decode_cache_note_fetch(uns proc_id, uint64_t pc, uint64_t inst_uid) {
  auto it = pcs[proc_id].find(pc);
  if (it == pcs[proc_id].end() || !it->second.current)  // a PT fake or trace patch decodes nothing
    return;
  note_fetch(proc_id, pc, it->second, inst_uid);
}

void decode_cache_note_fetch_entry(uns proc_id, const DecodedInst* decoded, uint64_t inst_uid) {
  note_fetch(proc_id, decoded->trace_pc, *decoded->pc_entry, inst_uid);
}

DecodedInst* decode_cache_current(const DecodedInst* decoded) {
  return decoded->pc_entry->current;
}

DecodedInst* decode_cache_find_fetched(uns proc_id, DecodedInst* prev, uint64_t pc, uint64_t inst_uid) {
  const PcEntry* ep = pc_entry_after(proc_id, prev, pc);
  if (!ep)
    return nullptr;
  const PcEntry& e = *ep;
  return e.current && e.fetched == e.current && e.fetched_uid <= inst_uid ? e.current : nullptr;
}

uint64_t decode_cache_next_fetched(uns proc_id, uint64_t pc, uint64_t end, uint64_t inst_uid) {
  for (auto it = fetched_pcs[proc_id].lower_bound(pc); it != fetched_pcs[proc_id].end() && it->first < end; ++it) {
    const PcEntry& e = *it->second;
    if (e.current && e.fetched == e.current && e.fetched_uid <= inst_uid)
      return it->first;
  }
  return end;
}

DecodedInst* decode_cache_find_encoding(uns proc_id, uint64_t pc, uint64_t lsb, uint64_t msb, uint8_t size) {
  auto it = encodings[proc_id].find({pc, lsb, msb, size});
  return it == encodings[proc_id].end() ? nullptr : &it->second;
}

void decode_cache_make_current(uns proc_id, uint64_t pc, DecodedInst* decoded) {
  DecodedInst*& cur = pcs[proc_id][pc].current;
  if (cur && cur != decoded)
    STAT_EVENT(proc_id, DECODE_CACHE_REENCODE);
  cur = decoded;
}

DecodedInst* decode_cache_insert(uns proc_id, uint64_t pc, const DecodedInst& decoded) {
  const ctype_pin_inst_static& st = decoded.inst;
  auto inserted = encodings[proc_id].emplace(EncodingKey{pc, st.inst_binary_lsb, st.inst_binary_msb, st.size}, decoded);
  ASSERT(proc_id, inserted.second);
  DecodedInst* d = &inserted.first->second;
  d->inst.instruction_addr = convert_to_cmp_addr(proc_id, pc);
  d->pc_entry = &pcs[proc_id][pc];  // unordered_map nodes never move
  d->trace_pc = pc;
  decode_cache_make_current(proc_id, pc, d);
  return d;
}

DecodedInst* decode_cache_static(uns proc_id, const ctype_pin_inst_static* st) {
  uint64_t pc = st->instruction_addr;  // the trace PC, not yet convert_to_cmp_addr'd
  DecodedInst* d = decode_cache_find_encoding(proc_id, pc, st->inst_binary_lsb, st->inst_binary_msb, st->size);
  if (d)
    return d;
  DecodedInst fresh = {};
  fresh.inst = *st;
  return decode_cache_insert(proc_id, pc, fresh);
}

const ctype_pin_inst_static* decode_cache_entry_static(const DecodedInst* decoded) {
  return &decoded->inst;
}

Uop_Variant* decode_cache_uops(DecodedInst* decoded, uint16_t mem_shape, uns8 cf_type) {
  Uop_Variant* first = &decoded->uops;
  if (first->num_uop == 0 || (first->mem_shape == mem_shape && first->cf_type == cf_type)) {
    first->mem_shape = mem_shape;
    first->cf_type = cf_type;
    return first;
  }
  for (Uop_Variant& v : decoded->more_uops)
    if (v.mem_shape == mem_shape && v.cf_type == cf_type)
      return &v;
  decoded->more_uops.push_front(Uop_Variant{mem_shape, cf_type, 0, nullptr});
  return &decoded->more_uops.front();
}

Static_Op_Info* decode_cache_alloc_uops(uns n) {
  static const uns CHUNK = 1024;
  static std::vector<std::unique_ptr<Static_Op_Info[]>> chunks;
  static uns used = CHUNK;
  if (used + n > CHUNK) {
    chunks.emplace_back(new Static_Op_Info[CHUNK]);
    used = 0;
  }
  used += n;
  return &chunks.back()[used - n];
}

DecodedInst* decode_cache_patch(uns proc_id, const ctype_pin_inst_static* st) {
  return &patches[proc_id][EncodingKey{st->instruction_addr, st->inst_binary_lsb, st->inst_binary_msb, st->size}];
}
