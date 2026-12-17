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
 * File         : pinball_trace.cpp
 * Author       : Litz Lab
 * Description  : PIN tool that replays a pinball and writes it as a trace
 *                (pinball_trace_format.h) for --frontend scarab_trace:
 *                  sde64 -p -xyzzy -p -reserve_memory -p P.address -t64 pinball_trace.so
 *                      -replay -replay:basename P -xsave 0 -trace_out T -- nullapp
 ***************************************************************************************/

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <unordered_map>

#include "pin.H"
#include "pinball_trace_format.h"
#include "pinplay.H"
#include "sde-init.H"
#include "sde-pinplay-supp.H"

using namespace pbtrace;

KNOB<std::string> KnobOut(KNOB_MODE_WRITEONCE, "pintool", "trace_out", "pinball.trace", "trace file to write");
KNOB<UINT64> KnobInsts(KNOB_MODE_WRITEONCE, "pintool", "trace_insts", "0",
                       "stop after this many instructions, a rep counting once (0: the whole pinball)");

namespace {

struct Static {
  ADDRINT pc;
  ADDRINT target;  // K_COND, K_DIRECT
  StaticInfo info;
  bool seen;
  ADDRINT last_ea[2];
  ADDRINT last_target;
};

FILE* file;
std::unordered_map<ADDRINT, Static*> statics;
std::set<ADDRINT> pages;
std::string streams[NUM_STREAMS];
UINT64 total_bytes[NUM_STREAMS];
ChunkHeader chunk;
UINT64 num_insts;

Static* cur;  // the last instruction seen, written once its successor is known
ADDRINT cur_ea[2];
UINT64 cur_iters;
bool cur_backward;

void fail(const std::string& what, ADDRINT pc) {
  std::cerr << "pinball_trace: ERROR: " << what << " at 0x" << std::hex << pc << std::dec << " after " << num_insts
            << " instructions" << std::endl;
  std::remove(KnobOut.Value().c_str());
  PIN_ExitProcess(1);
}

void write(const void* data, size_t bytes) {
  if (fwrite(data, 1, bytes, file) != bytes)
    fail("cannot write the trace", 0);
}

void flush_chunk() {
  for (UINT32 s = 0; s < NUM_STREAMS; s++)
    chunk.bytes[s] = streams[s].size();
  write(&chunk, sizeof(chunk));
  for (UINT32 s = 0; s < NUM_STREAMS; s++) {
    write(streams[s].data(), streams[s].size());
    total_bytes[s] += streams[s].size();
    streams[s].clear();
  }
  chunk = ChunkHeader();
}

void finish() {
  if (!file)
    return;
  if (chunk.num_insts)
    flush_chunk();
  if (fclose(file))
    fail("cannot write the trace", 0);
  file = nullptr;
  const char* names[NUM_STREAMS] = {"pages", "static", "taken", "target", "addr", "gap"};
  std::cerr << "pinball_trace: " << num_insts << " instructions, " << statics.size() << " PCs; bytes:";
  for (UINT32 s = 0; s < NUM_STREAMS; s++)
    std::cerr << " " << names[s] << " " << total_bytes[s];
  std::cerr << std::endl;
}

// The PC runs for the first time: save the pages that hold it.
void first_run(Static* s) {
  s->seen = true;
  const ADDRINT last = (s->pc + s->info.size - 1) & ~(ADDRINT)(PAGE_BYTES - 1);
  for (ADDRINT page = s->pc & ~(ADDRINT)(PAGE_BYTES - 1); page <= last; page += PAGE_BYTES) {
    if (!pages.insert(page).second)
      continue;
    char data[PAGE_BYTES];
    if (PIN_SafeCopy(data, (VOID*)page, PAGE_BYTES) != PAGE_BYTES)
      fail("cannot read the code page", page);
    streams[ST_PAGES].append((const char*)&page, sizeof(page));
    streams[ST_PAGES].append(data, PAGE_BYTES);
  }
  streams[ST_INFO].append((const char*)&s->info, sizeof(s->info));
}

void put_delta(Stream stream, ADDRINT value, ADDRINT& last) {
  put_varint(streams[stream], zigzag(value - last));
  last = value;
}

// Write cur, which next_pc follows.
void write_cur(ADDRINT next_pc) {
  Static* s = cur;
  if (!chunk.num_insts)
    chunk.start_pc = s->pc;
  if (!s->seen)
    first_run(s);
  if (s->info.kind == K_REP)
    put_varint(streams[ST_MEM], cur_iters << 1 | cur_backward);
  if (s->info.kind != K_MULTI && (s->info.kind != K_REP || cur_iters))  // MULTI: on_multi wrote them
    for (UINT32 i = 0; i < s->info.num_mem; i++)
      put_delta(ST_MEM, cur_ea[i], s->last_ea[i]);

  ADDRINT expected = s->pc + s->info.size;
  if (s->info.kind == K_COND) {
    const bool taken = next_pc == s->target && next_pc != expected;
    streams[ST_TAKEN].push_back(taken);
    expected = taken ? s->target : expected;
  } else if (s->info.kind == K_DIRECT) {
    expected = s->target;
  } else if (s->info.kind == K_INDIRECT) {
    put_delta(ST_TARGET, next_pc, s->last_target);
    expected = next_pc;
  }
  if (next_pc != expected) {
    put_varint(streams[ST_GAP], chunk.num_insts);
    put_varint(streams[ST_GAP], next_pc);
  }
  num_insts++;
  if (++chunk.num_insts == CHUNK_INSTS)
    flush_chunk();
  if (num_insts == KnobInsts.Value()) {
    finish();
    PIN_ExitProcess(0);
  }
}

void PIN_FAST_ANALYSIS_CALL on_inst(Static* s, ADDRINT ea0, ADDRINT ea1) {
  if (cur)
    write_cur(s->pc);
  cur = s;
  cur_ea[0] = ea0;
  cur_ea[1] = ea1;
}

void on_rep(Static* s, ADDRINT ea0, ADDRINT ea1, BOOL executing, ADDRINT flags) {
  if (cur != s) {
    on_inst(s, ea0, ea1);
    cur_iters = 0;
    cur_backward = (flags >> 10) & 1;  // DF
  }
  cur_iters += executing != 0;
}

void on_multi(Static* s, PIN_MULTI_MEM_ACCESS_INFO* access) {
  on_inst(s, 0, 0);
  UINT32 n = 0;
  for (UINT32 i = 0; i < access->numberOfMemops; i++)
    n += access->memop[i].maskOn;
  put_varint(streams[ST_MEM], n);
  ADDRINT last = 0;
  for (UINT32 i = 0; i < access->numberOfMemops; i++)
    if (access->memop[i].maskOn)
      put_delta(ST_MEM, access->memop[i].memoryAddress, last);
}

void instrument(INS ins, VOID*) {
  const ADDRINT pc = INS_Address(ins);
  Static*& s = statics[pc];
  if (!s) {
    s = new Static();
    s->pc = pc;
    s->info.size = INS_Size(ins);
    s->info.num_mem = INS_MemoryOperandCount(ins);
    if (INS_HasScatteredMemoryAccess(ins)) {
      s->info.kind = K_MULTI;
    } else if (INS_HasRealRep(ins)) {
      s->info.kind = K_REP;
    } else if (INS_IsDirectControlFlow(ins)) {
      s->info.kind = INS_HasFallThrough(ins) ? K_COND : K_DIRECT;
      s->target = INS_DirectControlFlowTargetAddress(ins);
    } else if (INS_IsIndirectControlFlow(ins)) {
      s->info.kind = K_INDIRECT;
    } else {
      s->info.kind = K_SEQ;
    }
    if (s->info.num_mem > 2)
      fail("more than 2 memory operands: " + INS_Disassemble(ins), pc);
  }
  if (s->info.kind == K_MULTI) {
    INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)on_multi, IARG_PTR, s, IARG_MULTI_MEMORYACCESS_EA, IARG_END);
    return;
  }
  IARGLIST ea = IARGLIST_Alloc();
  for (UINT32 i = 0; i < 2; i++) {
    if (i < s->info.num_mem)
      IARGLIST_AddArguments(ea, IARG_MEMORYOP_EA, i, IARG_END);
    else
      IARGLIST_AddArguments(ea, IARG_ADDRINT, (ADDRINT)0, IARG_END);
  }
  if (s->info.kind == K_REP)
    INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)on_rep, IARG_PTR, s, IARG_IARGLIST, ea, IARG_EXECUTING, IARG_REG_VALUE,
                   REG_GFLAGS, IARG_END);
  else
    INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)on_inst, IARG_FAST_ANALYSIS_CALL, IARG_PTR, s, IARG_IARGLIST, ea,
                   IARG_END);
  IARGLIST_Free(ea);
}

// The trace holds each code page once
void on_smc(ADDRINT begin, ADDRINT end, VOID*) {
  fail("the program changes its code", begin);
}

void on_fini(INT32, VOID*) {
  finish();  // without cur: nothing followed it
}

}  // namespace

int main(int argc, char* argv[]) {
  PIN_InitSymbols();
  sde_pin_init(argc, argv);
  sde_tracing_flags(argc, argv);
  sde_init();
  sde_tracing_activate(argc, argv);

  file = fopen(KnobOut.Value().c_str(), "wb");
  if (!file) {
    std::cerr << "pinball_trace: ERROR: cannot open " << KnobOut.Value() << std::endl;
    return 1;
  }
  FileHeader header = {};
  std::copy(MAGIC, MAGIC + sizeof(MAGIC), header.magic);
  header.version = FORMAT_VERSION;
  write(&header, sizeof(header));

  INS_AddInstrumentFunction(instrument, 0);
  TRACE_AddSmcDetectedFunction(on_smc, 0);
  PIN_AddFiniFunction(on_fini, 0);
  PIN_StartProgram();
  return 0;
}
