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
 * File         : pinball_trace_format.h
 * Author       : Litz Lab
 * Description  : On-disk format of the traces made by replaying a pinball. Written by
 *                pin/pinball_trace, read by frontend/pt_memtrace/scarab_trace_reader.
 *
 * The file holds the code pages and only what the code does not determine: branch outcomes,
 * indirect targets and memory addresses. The reader walks the code from the first PC.
 *
 * File: FileHeader, then chunks of up to CHUNK_INSTS instructions: ChunkHeader + its streams in
 * Stream order. The whole file may be gzipped. A rep counts as one instruction.
 ***************************************************************************************/

#ifndef __PINBALL_TRACE_FORMAT_H__
#define __PINBALL_TRACE_FORMAT_H__

#include <cstdint>
#include <string>

namespace pbtrace {

constexpr char MAGIC[8] = {'S', 'C', 'P', 'B', 'T', 'R', 'C', 'E'};
constexpr uint32_t FORMAT_VERSION = 1;
constexpr uint32_t CHUNK_INSTS = 1 << 18;
constexpr uint32_t PAGE_BYTES = 4096;

enum Stream : uint32_t {
  ST_PAGES,   // page address (8 bytes) + contents, each before the first instruction that touches it
  ST_INFO,    // the first time a PC runs: StaticInfo
  ST_TAKEN,   // COND: 1 byte, 1 if taken
  ST_TARGET,  // INDIRECT: zigzag varint, delta to the PC's previous target
  ST_MEM,     // one zigzag varint per memory operand, delta to the operand's previous address
              // REP: varint (iterations << 1 | backward) first, then the first iteration's addresses if it has any
              // K_MULTI (gather/scatter): varint number of accesses, then each as a delta to the one before
  ST_GAP,  // control flow the code does not explain (a signal): varint instruction index in the chunk, varint next PC
  NUM_STREAMS
};

enum Kind : uint8_t {
  K_SEQ,
  K_COND,
  K_DIRECT,
  K_INDIRECT,
  K_REP,
  K_MULTI
};

struct StaticInfo {
  uint8_t kind;
  uint8_t size;     // instruction bytes
  uint8_t num_mem;  // addresses stored per execution
};

struct FileHeader {
  char magic[8];
  uint32_t version;
  uint32_t flags;  // none yet; a reader must reject the ones it does not know
};

struct ChunkHeader {
  uint64_t start_pc;  // checked against the reader's own PC
  uint32_t num_insts;
  uint32_t bytes[NUM_STREAMS];
  uint32_t reserved;
};

inline void put_varint(std::string& out, uint64_t v) {
  for (; v > 127; v >>= 7)
    out.push_back((char)(v | 128));
  out.push_back((char)v);
}
inline uint64_t zigzag(uint64_t delta) {
  return (delta << 1) ^ (uint64_t)((int64_t)delta >> 63);
}
inline uint64_t unzigzag(uint64_t v) {
  return (v >> 1) ^ -(v & 1);
}

}  // namespace pbtrace

#endif
