/*
 * Copyright 2025 University of California Santa Cruz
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
 * File         : scarab_trace_reader.cc
 * Author       : Litz Lab
 * Description  : See scarab_trace_reader.h. Produces the same InstInfo stream as the
 *                memtrace reader: a rep is one fetched instruction plus one that is not
 *                fetched for each further iteration.
 ***************************************************************************************/

#include "frontend/pt_memtrace/scarab_trace_reader.h"

#include "globals/assert.h"

using namespace pbtrace;

TraceReaderScarab::TraceReaderScarab(const std::string& _trace, uint32_t _bufsize, uns _proc_id)
    : TraceReader(_trace, _bufsize), proc_id_(_proc_id) {
  init(_trace);
}

TraceReaderScarab::~TraceReaderScarab() {
  gzclose(file_);
}

bool TraceReaderScarab::initTrace() {
  file_ = gzopen(trace_.c_str(), "rb");  // also reads a file that is not compressed
  FileHeader header = {};
  ASSERTM(proc_id_, file_, "cannot open %s\n", trace_.c_str());
  gzread(file_, &header, sizeof(header));
  ASSERTM(proc_id_, !memcmp(header.magic, MAGIC, sizeof(MAGIC)), "%s is not a scarab trace\n", trace_.c_str());
  ASSERTM(proc_id_, header.version == FORMAT_VERSION && !header.flags,
          "scarab trace version %u flags %u, expected %u 0\n", header.version, header.flags, FORMAT_VERSION);
  info_.valid = true;
  info_.custom_op = CustomOp::NONE;
  info_.pid = info_.tid = 1;
  info_.syscall_before = -1;
  ASSERT(proc_id_, readChunk());
  return true;
}

bool TraceReaderScarab::readChunk() {
  for (uint32_t s = 0; s < NUM_STREAMS; s++)
    ASSERTM(proc_id_, pos_[s] == streams_[s].size(), "scarab trace: stream %u has data left after %lu instructions\n",
            s, num_insts_);
  ChunkHeader chunk = {};
  const int bytes = gzread(file_, &chunk, sizeof(chunk));
  if (bytes == 0)
    return false;
  ASSERTM(proc_id_, bytes == sizeof(chunk), "scarab trace: cut off after %lu instructions\n", num_insts_);
  for (uint32_t s = 0; s < NUM_STREAMS; s++) {
    streams_[s].resize(chunk.bytes[s]);
    pos_[s] = 0;
    ASSERTM(proc_id_, gzread(file_, &streams_[s][0], chunk.bytes[s]) == (int)chunk.bytes[s],
            "scarab trace: cut off after %lu instructions\n", num_insts_);
  }
  ASSERTM(proc_id_, !num_insts_ || chunk.start_pc == pc_,
          "scarab trace: reader is at 0x%lx, the trace at 0x%lx after %lu instructions\n", pc_,
          (unsigned long)chunk.start_pc, num_insts_);
  pc_ = chunk.start_pc;
  chunk_insts_ = chunk.num_insts;
  chunk_index_ = 0;
  nextGap();
  return true;
}

const char* TraceReaderScarab::take(Stream stream, size_t bytes) {
  ASSERTM(proc_id_, pos_[stream] + bytes <= streams_[stream].size(),
          "scarab trace: stream %u ends early at 0x%lx after %lu instructions\n", stream, pc_, num_insts_);
  pos_[stream] += bytes;
  return &streams_[stream][pos_[stream] - bytes];
}

uint64_t TraceReaderScarab::takeVarint(Stream stream) {
  uint64_t v = 0;
  for (uint32_t shift = 0;; shift += 7) {
    const uint8_t byte = *take(stream, 1);
    v |= (uint64_t)(byte & 127) << shift;
    if (byte < 128)
      return v;
  }
}

void TraceReaderScarab::nextGap() {
  gap_index_ = pos_[ST_GAP] == streams_[ST_GAP].size() ? CHUNK_INSTS : takeVarint(ST_GAP);
}

// pc runs for the first time: take its record, and the code pages it is the first to touch.
TraceReaderScarab::Inst& TraceReaderScarab::addInst(uint64_t pc) {
  Inst inst = {};
  memcpy(&inst.info, take(ST_INFO, sizeof(inst.info)), sizeof(inst.info));
  uint8_t bytes[XED_MAX_INSTRUCTION_BYTES];
  ASSERT(proc_id_, inst.info.size <= sizeof(bytes));
  for (uint32_t i = 0; i < inst.info.size; i++) {
    const uint64_t offset = (pc + i) % PAGE_BYTES;
    const uint64_t page = pc + i - offset;
    if (!pages_.count(page)) {
      ASSERT(proc_id_, !memcmp(take(ST_PAGES, sizeof(page)), &page, sizeof(page)));
      pages_[page].assign(take(ST_PAGES, PAGE_BYTES), PAGE_BYTES);
    }
    bytes[i] = pages_[page][offset];
  }

  xed_decoded_inst_t xed;
  xed_decoded_inst_zero_set_mode(&xed, &xed_state_);
  const xed_error_enum_t error = xed_decode(&xed, bytes, inst.info.size);
  ASSERTM(proc_id_, error == XED_ERROR_NONE && xed_decoded_inst_get_length(&xed) == inst.info.size,
          "scarab trace: cannot decode 0x%lx: %s\n", pc, xed_error_enum_t2str(error));
  inst.decoded = decode_cache_insert(proc_id_, pc, buildDecodedInst(pc, &xed));
  if (inst.info.kind == K_COND || inst.info.kind == K_DIRECT)
    inst.target = pc + inst.info.size + xed_decoded_inst_get_branch_displacement(&xed);

  uint32_t n = 0;
  if (inst.decoded->num_mem_ops)
    for (uint32_t i = 0; i < xed_decoded_inst_number_of_memory_operands(&xed); i++) {
      const bool read = xed_decoded_inst_mem_read(&xed, i), written = xed_decoded_inst_mem_written(&xed, i);
      if (!read && !written)  // lea
        continue;
      ASSERT(proc_id_, n < 2);
      inst.mem[n++] = {read, written, xed_decoded_inst_get_memory_operand_length(&xed, i), 0};
    }
  ASSERTM(proc_id_, n == inst.info.num_mem || inst.info.kind == K_MULTI,
          "scarab trace: %s at 0x%lx has %u memory operands, the trace %u\n",
          xed_iclass_enum_t2str(xed_decoded_inst_get_iclass(&xed)), pc, n, inst.info.num_mem);
  return insts_[pc] = inst;
}

// Fill in info_'s memory records from mem_: one per operand that is read and one per operand that is written.
void TraceReaderScarab::setMem(const Inst& inst) {
  uint32_t slot = 0;
  for (uint32_t i = 0; i < 2; i++)
    for (const bool write : {false, true})
      if ((write ? inst.mem[i].written : inst.mem[i].read) && slot < 2) {
        info_.mem_addr[slot] = mem_[i];
        info_.mem_used[slot] = true;
        info_.mem_is_rd[slot] = !write;
        info_.mem_is_wr[slot++] = write;
      }
}

const InstInfo* TraceReaderScarab::getNextInstruction() {
  if (rep_left_) {
    for (uint32_t i = 0; i < rep_->info.num_mem; i++)
      mem_[i] += rep_backward_ ? -(uint64_t)rep_->mem[i].size : rep_->mem[i].size;
    setMem(*rep_);
    info_.fetched_instruction = false;
    info_.target = --rep_left_ ? info_.pc : pc_;
    info_.last_inst_from_trace = !info_.target;
    return &info_;
  }
  if (!pc_)
    return &invalid_info_;

  const uint64_t pc = pc_;
  auto found = insts_.find(pc);
  Inst& inst = found == insts_.end() ? addInst(pc) : found->second;

  for (uint32_t i = 0; i < 2; i++) {
    info_.mem_addr[i] = 0;
    info_.mem_used[i] = info_.mem_is_rd[i] = info_.mem_is_wr[i] = false;
  }
  if (inst.info.kind == K_MULTI) {  // like the memtrace reader, keep only the first access
    mem_[0] = mem_[1] = 0;
    const uint64_t n = takeVarint(ST_MEM);
    for (uint64_t i = 0; i < n; i++) {
      const uint64_t delta = unzigzag(takeVarint(ST_MEM));
      if (i == 0)
        mem_[0] = mem_[1] = delta;
    }
    if (n)
      setMem(inst);
  } else {
    uint64_t iterations = 1;
    if (inst.info.kind == K_REP) {
      iterations = takeVarint(ST_MEM);
      rep_backward_ = iterations & 1;
      iterations >>= 1;
      rep_ = &inst;
      rep_left_ = iterations ? iterations - 1 : 0;
    }
    if (iterations) {
      for (uint32_t i = 0; i < inst.info.num_mem; i++)
        mem_[i] = inst.mem[i].last_addr += unzigzag(takeVarint(ST_MEM));
      setMem(inst);
    }
  }

  const uint64_t fall_through = pc + inst.info.size;
  if (inst.info.kind == K_COND)
    pc_ = *take(ST_TAKEN, 1) ? inst.target : fall_through;
  else if (inst.info.kind == K_DIRECT)
    pc_ = inst.target;
  else if (inst.info.kind == K_INDIRECT)
    pc_ = inst.target += unzigzag(takeVarint(ST_TARGET));
  else
    pc_ = fall_through;

  info_.pc = pc;
  info_.static_info = &inst.decoded->inst;
  info_.fetched_instruction = true;
  if (chunk_index_ == gap_index_) {
    pc_ = takeVarint(ST_GAP);
    nextGap();
    gap_patch_jmp_ = create_dummy_jump(pc, pc_, XED_ICLASS_JMP);
    gap_patch_jmp_.st.is_trace_patch = 1;
    info_.static_info = &gap_patch_jmp_.st;
    info_.mem_used[0] = info_.mem_used[1] = false;
    info_.mem_is_rd[0] = info_.mem_is_rd[1] = info_.mem_is_wr[0] = info_.mem_is_wr[1] = false;
    rep_left_ = 0;
  }
  const auto cf = info_.static_info->cf_type;
  info_.taken = cf != NOT_CF && (cf != CF_CBR || pc_ != fall_through);

  num_insts_++;
  if (++chunk_index_ == chunk_insts_ && !readChunk())
    pc_ = 0;
  info_.target = rep_left_ ? pc : pc_;
  info_.last_inst_from_trace = !info_.target;
  return &info_;
}
