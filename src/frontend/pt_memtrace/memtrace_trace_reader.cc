/* Copyright 2020 University of California Santa Cruz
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
 * File         : frontend/pt_memtrace/memtrace_trace_reader.cc
 * Author       : Heiner Litz
 * Date         : 05/15/2020
 * Description  :
 ***************************************************************************************/

#include "frontend/pt_memtrace/memtrace_trace_reader.h"

#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "pin/pin_lib/gather_scatter_addresses.h"

#include "assert.h"
#include "elf.h"
// #include "log.h"

extern scatter_info_map scatter_info_storage;

#define warn(...) printf(__VA_ARGS__)
#define panic(...) printf(__VA_ARGS__)

using std::endl;
using std::get;
using std::ifstream;
using std::ignore;
using std::make_pair;
using std::tie;
using std::unique_ptr;

static bool xedInitDone = false;
static std::mutex initMutex;

// A non-reader
TraceReader::TraceReader() : trace_ready_(false), skipped_(0), buf_size_(0) {
}

// Trace Reader
TraceReader::TraceReader(const std::string& _trace, uint32_t _buf_size)
    : trace_ready_(false), skipped_(0), buf_size_(_buf_size) {
}

TraceReader::~TraceReader() {
  if (skipped_ > 0) {
    warn("Skipped %lu stray memory references\n", skipped_);
  }
}

bool TraceReader::operator!() {
  // Return true if there was an initialization error
  return !(trace_ready_);
}

void TraceReader::init(const std::string& _trace) {
  // Initialize XED only once
  initMutex.lock();
  if (!xedInitDone) {
    xed_tables_init();
    xedInitDone = true;
  }
  initMutex.unlock();

  // Set the XED machine mode to 64-bit
  xed_state_init2(&xed_state_, XED_MACHINE_MODE_LONG_64, XED_ADDRESS_WIDTH_64b);

  // Clear the 'invalid' record (memset() would do too)
  invalid_info_.pc = 0;
  invalid_info_.decoded = nullptr;
  invalid_info_.pid = 0;
  invalid_info_.tid = 0;
  invalid_info_.target = 0;
  invalid_info_.mem_addr[0] = 0;
  invalid_info_.mem_addr[1] = 0;
  invalid_info_.mem_used[0] = false;
  invalid_info_.mem_used[1] = false;
  invalid_info_.custom_op = CustomOp::NONE;
  invalid_info_.taken = false;
  invalid_info_.unknown_type = false;
  invalid_info_.valid = false;
  invalid_info_.fake_inst = false;

  if (_trace.size())
    traceFileIs(_trace);
  init_buffer();
}

void TraceReader::traceFileIs(const std::string& _trace) {
  trace_ = _trace;
  trace_ready_ = initTrace();
}

unique_ptr<xed_decoded_inst_t> TraceReader::makeNop(uint8_t _length) {
  static constexpr uint8_t MAX_XED_NOP_BYTES = 9;  // longest NOP xed_encode_nop emits (x86 max is 15)
  // A 10-to-15-byte NOP instruction, cut from the front for shorter lengths
  static const char* nop15 = "\x66\x66\x66\x66\x66\x66\x2e\x0f\x1f\x84\x00\x00\x00\x00\x00";

  auto ptr = make_unique<xed_decoded_inst_t>();
  xed_decoded_inst_t* ins = ptr.get();
  xed_decoded_inst_zero_set_mode(ins, &xed_state_);
  xed_error_enum_t res;

  // The reported instruction length must be 1-15 bytes
  _length &= 0xf;
  assert(_length > 0);
  if (_length > MAX_XED_NOP_BYTES) {
    int offset = 15 - _length;
    const uint8_t* pos = reinterpret_cast<const uint8_t*>(nop15 + offset);
    res = xed_decode(ins, pos, 15 - offset);
  } else {
    // The decoded instruction keeps a pointer to these bytes (read later through
    // xed_decoded_inst_get_byte), so they must outlive this call: encode each
    // length once into static storage, like nop15 above.
    static uint8_t bufs[MAX_XED_NOP_BYTES + 1][XED_MAX_INSTRUCTION_BYTES] = {};
    static const bool encoded = [] {
      for (unsigned len = 1; len <= MAX_XED_NOP_BYTES; len++) {
        xed_error_enum_t enc = xed_encode_nop(&bufs[len][0], len);
        if (enc != XED_ERROR_NONE) {
          warn("XED NOP encode error: %s", xed_error_enum_t2str(enc));
        }
      }
      return true;
    }();
    (void)encoded;
    res = xed_decode(ins, bufs[_length], sizeof(bufs[_length]));
  }
  if (res != XED_ERROR_NONE) {
    warn("XED NOP decode error: %s", xed_error_enum_t2str(res));
  }
  return ptr;
}

DecodedInst TraceReader::buildDecodedInst(uint64_t pc, xed_decoded_inst_t* xed_ins) {
  // Count memory ops (same logic as the PT reader's decodeInst)
  int n_used_mem_ops = 0;
  uint32_t n_mem_ops = xed_decoded_inst_number_of_memory_operands(xed_ins);
  if (n_mem_ops > 0) {
    xed_category_enum_t category = xed_decoded_inst_get_category(xed_ins);
    if (category != XED_CATEGORY_NOP && category != XED_CATEGORY_WIDENOP) {
      for (uint32_t i = 0; i < n_mem_ops; i++) {
        if (xed_decoded_inst_mem_read(xed_ins, i))
          n_used_mem_ops++;
        if (xed_decoded_inst_mem_written(xed_ins, i))
          n_used_mem_ops++;
      }
    }
  }

  bool is_rep = xed_decoded_inst_get_attribute(xed_ins, XED_ATTRIBUTE_REP) > 0;

  // Build the ctype_pin_inst
  ctype_pin_inst cinst;
  init_ctype_pin_inst(&cinst);
  cinst.st.instruction_addr = pc;

  ::fill_in_basic_info(&cinst, xed_ins);
  if (XED_INS_IsVgather(xed_ins) || XED_INS_IsVscatter(xed_ins)) {
    xed_category_enum_t cat = XED_INS_Category(xed_ins);
    scatter_info_storage[pc] =
        add_to_gather_scatter_info_storage(pc, XED_INS_IsVgather(xed_ins), XED_INS_IsVscatter(xed_ins), cat);
  }
  uint32_t max_op_width = ::add_dependency_info(&cinst, xed_ins);
  fill_in_simd_info(&cinst, xed_ins, max_op_width);
  apply_x87_bug_workaround(&cinst, xed_ins);
  fill_in_cf_info(&cinst, xed_ins);

  return {cinst.st, n_used_mem_ops, false, is_rep};
}

void TraceReader::init_buffer() {
  // Push one dummy entry so we can pop in nextInstruction()
  ins_buffer.emplace_back(InstInfo());
  for (uint32_t i = 0; i < buf_size_; i++) {
    ins_buffer.emplace_back(*getNextInstruction());
  }
}

const InstInfo* TraceReader::nextInstruction() {
  ins_buffer.pop_front();
  ins_buffer.emplace_back(*getNextInstruction());
  return &ins_buffer.front();
}

// Find the next buffer entry, starting from ref, that matches the given PC
const TraceReader::returnValue TraceReader::findPC(bufferEntry& ref, uint64_t _pc) {
  for (; ref != ins_buffer.end(); ref++) {
    if (ref->pc == _pc) {
      return ENTRY_VALID;
    }
  }
  return ENTRY_NOT_FOUND;
}

const TraceReader::returnValue TraceReader::peekInstructionAtIndex(uint32_t idx, bufferEntry& ref) {
  if (idx >= ins_buffer.size())
    return ENTRY_NOT_FOUND;

  ref = ins_buffer.begin();
  for (; ref != ins_buffer.end(); ref++) {
    if (idx == 0)
      break;
    idx--;
  }
  return ENTRY_VALID;
}

const TraceReader::returnValue TraceReader::findPCInSegment(bufferEntry& ref, uint64_t _pc, uint64_t _termination_pc) {
  if (ref == ins_buffer.end())
    return ENTRY_NOT_FOUND;

  for (ref++; ref != ins_buffer.end(); ref++) {
    if (ref->pc == _pc) {
      return ENTRY_VALID;
    } else if (ref->pc == _termination_pc) {
      return ENTRY_OUT_OF_SEGMENT;
    }
  }
  return ENTRY_NOT_FOUND;
}

TraceReader::bufferEntry TraceReader::bufferStart() {
  return ins_buffer.begin();
}
