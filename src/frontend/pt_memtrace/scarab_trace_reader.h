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
 * File         : scarab_trace_reader.h
 * Author       : Litz Lab
 * Description  : Reads the traces pin/pinball_trace makes from a pinball
 *                (pinball_trace_format.h).
 ***************************************************************************************/

#ifndef SCARAB_TRACE_READER_H
#define SCARAB_TRACE_READER_H

#include <string>
#include <unordered_map>
#include <zlib.h>

#include "frontend/pt_memtrace/memtrace_trace_reader.h"
#include "pin/pinball_trace/pinball_trace_format.h"

class TraceReaderScarab : public TraceReader {
 public:
  TraceReaderScarab(const std::string& _trace, uint32_t _bufsize, uns _proc_id);
  ~TraceReaderScarab();

 private:
  struct MemOp {
    bool read, written;
    uint32_t size;
    uint64_t last_addr;
  };
  struct Inst {
    pbtrace::StaticInfo info;
    DecodedInst* decoded;
    MemOp mem[2];
    uint64_t target;  // K_COND, DIRECT: where the code goes; INDIRECT: where it went last
  };

  const InstInfo* getNextInstruction() override;
  bool initTrace() override;
  bool locationForVAddr(uint64_t, uint8_t**, uint64_t*) override { return false; }

  bool readChunk();  // false at the end of the file
  const char* take(pbtrace::Stream stream, size_t bytes);
  uint64_t takeVarint(pbtrace::Stream stream);
  void nextGap();
  Inst& addInst(uint64_t pc);
  void setMem(const Inst& inst);

  uns proc_id_;
  gzFile file_ = nullptr;
  std::string streams_[pbtrace::NUM_STREAMS];
  size_t pos_[pbtrace::NUM_STREAMS] = {};
  uint32_t chunk_insts_ = 0;  // in this chunk
  uint32_t chunk_index_ = 0;  // the next one to read
  uint32_t gap_index_ = 0;    // the next instruction in this chunk with a ST_GAP record
  uint64_t num_insts_ = 0;

  std::unordered_map<uint64_t, std::string> pages_;
  std::unordered_map<uint64_t, Inst> insts_;
  uint64_t pc_ = 0;  // the next instruction; 0 at the end of the trace

  const Inst* rep_ = nullptr;  // the rep being read, with rep_left_ more iterations
  uint64_t rep_left_ = 0;
  bool rep_backward_ = false;
  uint64_t mem_[2] = {};  // the current instruction's operand addresses
  ctype_pin_inst gap_patch_jmp_ = {};
};

#endif
