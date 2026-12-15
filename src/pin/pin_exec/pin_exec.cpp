/* Copyright 2020 HPS/SAFARI Research Groups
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

#include <algorithm>
#include <cinttypes>
#include <elf.h>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <sys/mman.h>
#include <syscall.h>
#include <unordered_map>
#include <vector>

#undef UNUSED
#undef WARNING

#include "pin.H"
#ifdef ENABLE_PINPLAY
#include <fcntl.h>
#include <sstream>
#include <sys/syscall.h>
#include <unistd.h>

#include "pinplay.H"
#include "sde-init.H"
#include "sde-pinplay-supp.H"
#ifndef ARCH_SET_FS
#define ARCH_SET_FS 0x1002  // linux: arch/x86/include/uapi/asm/prctl.h
#endif
#endif

#undef UNUSED
#undef WARNING

#include "analysis_functions.h"
#include "exception_handling.h"
#include "globals.h"
#include "main_loop.h"
#include "read_mem_map.h"
#include "scarab_interface.h"
#include "utils.h"

// scarab files
#include "../pin_lib/decoder.h"
#include "../pin_lib/message_queue_interface_lib.h"
#include "../pin_lib/pin_scarab_common_lib.h"
// measurement-only: live bytes allocated by the tool (with scarab inside), and compile counts
#include <new>
extern "C" {
void* __real_malloc(size_t); void* __real_calloc(size_t, size_t); void* __real_realloc(void*, size_t); void __real_free(void*);
static long long ha_live, ha_allocs, ha_frees;
static unsigned long long ha_ff_traces, ha_ff_ins, ha_traces, ha_ins;
// live allocations: open-addressing pointer -> size table (unknown pointers on free are ignored)
#define HA_N (1u << 22)
static struct { void* p; size_t n; } ha_tab[HA_N];
static unsigned ha_used;
static unsigned ha_h(void* p) { return (unsigned)(((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull >> 42); }
static void* ha_add(void* p, size_t n) {
  if (!p || ha_used > HA_N / 4 * 3) return p;
  unsigned i = ha_h(p);
  while (ha_tab[i].p && ha_tab[i].p != p) i = (i + 1) & (HA_N - 1);
  if (ha_tab[i].p) ha_live -= ha_tab[i].n; else ha_used++;
  ha_tab[i].p = p; ha_tab[i].n = n;
  ha_live += n; ha_allocs++;
  return p;
}
static void ha_sub(void* p) {
  if (!p) return;
  unsigned i = ha_h(p);
  while (ha_tab[i].p && ha_tab[i].p != p) i = (i + 1) & (HA_N - 1);
  if (!ha_tab[i].p) return;
  ha_live -= ha_tab[i].n; ha_frees++; ha_used--;
  for (unsigned j = i;;) {  // backward-shift deletion
    j = (j + 1) & (HA_N - 1);
    if (!ha_tab[j].p) break;
    unsigned h = ha_h(ha_tab[j].p);
    if (((j - h) & (HA_N - 1)) >= ((j - i) & (HA_N - 1))) { ha_tab[i] = ha_tab[j]; i = j; }
  }
  ha_tab[i].p = NULL;
}
void* __wrap_malloc(size_t n) { return ha_add(__real_malloc(n), n); }
void* __wrap_calloc(size_t n, size_t m) { return ha_add(__real_calloc(n, m), n * m); }
void* __wrap_realloc(void* p, size_t n) { ha_sub(p); return ha_add(__real_realloc(p, n), n); }
void __wrap_free(void* p) { ha_sub(p); __real_free(p); }
}
void* operator new(size_t n) { return __wrap_malloc(n ? n : 1); }
void* operator new[](size_t n) { return __wrap_malloc(n ? n : 1); }
void operator delete(void* p) noexcept { __wrap_free(p); }
void operator delete[](void* p) noexcept { __wrap_free(p); }
void operator delete(void* p, size_t) noexcept { __wrap_free(p); }
void operator delete[](void* p, size_t) noexcept { __wrap_free(p); }
extern inst_info_map inst_info_storage;
extern "C" void heap_attr_report(char* b, size_t n) {
  snprintf(b, n, " tool_live_MB %lld live_n %u allocs %lld frees %lld ff_traces %llu ff_ins %llu traces %llu ins %llu unique_ins %zu",
           ha_live >> 20, ha_used, ha_allocs, ha_frees, ha_ff_traces, ha_ff_ins, ha_traces, ha_ins, inst_info_storage.size());
}

#undef THREADID  // pin_api_to_xed.h maps it to uint32_t; PIN callbacks need PIN's own type (int in Pin 4)

/* ===================================================================== */

/* ===================================================================== */
/* ===================================================================== */

KNOB<string> KnobOutputFile(KNOB_MODE_WRITEONCE, "pintool", "scarab_pintool_out", "",
                            "specify file name for pintool output");

KNOB<string> KnobSocketPath(KNOB_MODE_WRITEONCE, "pintool", "socket_path",
                            "./pin_exec_driven_fe_socket.temp",
                            "specify socket path to communicate with Scarab");

KNOB<UINT32> KnobCoreId(KNOB_MODE_WRITEONCE, "pintool", "core_id", "0",
                        "The ID of the Scarab core to connect to");

KNOB<UINT32> KnobMaxBufferSize(
  KNOB_MODE_WRITEONCE, "pintool", "max_buffer_size", "8",
  "pintool buffers up to (max_buffer_size-2) instructions for sending");

KNOB<UINT64> KnobHyperFastForwardCount(
  KNOB_MODE_WRITEONCE, "pintool", "hyper_fast_forward_count", "0",
  "pin quickly skips close to hyper_ffc instructions");
KNOB<UINT64> KnobFastForwardCount(
  KNOB_MODE_WRITEONCE, "pintool", "fast_forward_count", "0",
  "After skipping hyper_ffc, pin skips exactly (ffc-1) instructions");
// TODO_b: why is this UINT64 instead of bool?
KNOB<UINT64> KnobFastForwardToStartInst(
  KNOB_MODE_WRITEONCE, "pintool", "fast_forward_to_start_inst", "0",
  "Pin skips instructions until start instruction is found");
KNOB<bool>   KnobHeartbeatEnabled(KNOB_MODE_WRITEONCE, "pintool", "heartbeat",
                                "false",
                                "Periodically output heartbeat messages");
KNOB<UINT64> KnobDebugPrintStartUid(
  KNOB_MODE_WRITEONCE, "pintool", "debug_print_start_uid", "0",
  "Start printing debug prints at this UID (inclusive)");
KNOB<UINT64> KnobDebugPrintEndUid(KNOB_MODE_WRITEONCE, "pintool",
                                  "debug_print_end_uid", "18446744073709551615",
                                  "Stop printing debug prints after this UID");
KNOB<UINT64> KnobStartRip(KNOB_MODE_WRITEONCE, "pintool", "rip", "0",
                          "the starting rip of the program");

#ifdef SCARAB_IN_PIN
#define LAZY_CTXT_DEFAULT "1"
#else
#define LAZY_CTXT_DEFAULT "0"  // ending batches at branches costs a socket round trip each
#endif
KNOB<bool> KnobLazyCtxt(KNOB_MODE_WRITEONCE, "pintool", "lazy_ctxt", LAZY_CTXT_DEFAULT,
                        "End batches at control-flow ops and capture the context only on a redirect, instead of "
                        "saving it after every control-flow op");

KNOB<bool> KnobCheckpointMemOps(
    KNOB_MODE_WRITEONCE, "pintool", "checkpoint_mem_ops", "false",
    "Also checkpoint the context before memory instructions, so scarab can "
    "recover to them (e.g. load speculation); by default only branches are recovery points");

// PinPlay note: with the SDE pinkit, libsde provides pinplay_engine and the
// -log/-replay knobs; the tool just inits through SDE (see main), so nothing is
// declared here.
/* ===================================================================== */
/* ===================================================================== */

namespace {

INT32 Usage() {
  cerr << "Pintool based exec frontend for scarab simulator" << endl << endl;
  cerr << KNOB_BASE::StringKnobSummary() << endl;
  return -1;
}

#ifdef ENABLE_PINPLAY
// PinPlay restores the pinball's pages as rwx. Put the code segments back to r-x, so a
// wrong-path store into code faults (and is handled) instead of changing the code.
void protect_code_segments(THREADID, CONTEXT*, INT32, VOID*) {
  for (IMG img = APP_ImgHead(); IMG_Valid(img); img = IMG_Next(img)) {
    FILE* f = fopen(IMG_Name(img).c_str(), "rb");
    if (!f)
      continue;
    Elf64_Ehdr eh;
    std::vector<Elf64_Phdr> phdrs;
    if (fread(&eh, sizeof eh, 1, f) == 1 && eh.e_phentsize == sizeof(Elf64_Phdr) &&
        fseek(f, eh.e_phoff, SEEK_SET) == 0) {
      phdrs.resize(eh.e_phnum);
      phdrs.resize(fread(phdrs.data(), sizeof(Elf64_Phdr), eh.e_phnum, f));
    }
    fclose(f);
    auto first = std::find_if(phdrs.begin(), phdrs.end(), [](const Elf64_Phdr& p) { return p.p_type == PT_LOAD; });
    if (first == phdrs.end())
      continue;
    ADDRINT bias = IMG_LowAddress(img) - first->p_vaddr;
    for (const Elf64_Phdr& p : phdrs) {
      if (p.p_type != PT_LOAD || !(p.p_flags & PF_X) || (p.p_flags & PF_W))
        continue;
      ADDRINT lo = (bias + p.p_vaddr) & ~0xFFFUL;
      ADDRINT hi = (bias + p.p_vaddr + p.p_memsz + 0xFFF) & ~0xFFFUL;
      if (hi > lo)
        mprotect((void*)lo, hi - lo, PROT_READ | PROT_EXEC);
    }
  }
}

// -replay:injection 0 runs the region's syscalls for real, but nullapp has none of the
// recorded fds open. Reopen them from <basename>.fds ("<fd> <mode> <path> <offset>").
void sync_fds() {
  KNOB_BASE* basename = KNOB_BASE::FindKnob("replay:basename");
  if (!basename || basename->NumberOfValues() == 0)
    return;
  std::ifstream in((basename->ValueString(0) + ".fds").c_str());
  std::string line, mode, path;
  int fd;
  long long offset;
  while (std::getline(in, line)) {
    if (!(std::istringstream(line) >> fd >> mode >> path >> offset) || fd <= 2)
      continue;
    int src = open(path.c_str(), mode == "r" ? O_RDONLY : O_RDWR);
    if (src < 0 || dup2(src, fd) < 0 || lseek(fd, offset, SEEK_SET) != offset) {
      *out << "ERROR: sync_fds: fd " << fd << " " << path << " errno=" << errno << endl;
      PIN_ExitProcess(1);
    }
    close(src);
  }
}

void sync_fs_base(THREADID tid, CONTEXT* ctxt, INT32, VOID*) {
#if PIN_PRODUCT_VERSION_MAJOR >= 4
  // Pin 4 loads the app's FS base from the CONTEXT itself.
  return;
#endif
  ADDRINT fsb = 0;
  PIN_GetContextRegval(ctxt, REG_SEG_FS_BASE, (UINT8*)&fsb);
  // ARCH_SET_FS, 0x1002 (ref. arch/x86/include/uapi/asm/prctl.h)
  if (syscall(SYS_arch_prctl, ARCH_SET_FS, fsb) != 0) {
    *out << "ERROR: tid=" << tid << " arch_prctl(ARCH_SET_FS, 0x" << hex << fsb << dec << ") failed, errno=" << errno
         << endl;
    PIN_ExitProcess(1);
  }
}

ADDRINT brk_req = 0;

void sync_brk_entry(THREADID, CONTEXT* ctxt, SYSCALL_STANDARD std, VOID*) {
  brk_req = (PIN_GetSyscallNumber(ctxt, std) == SYS_brk) ? PIN_GetSyscallArgument(ctxt, std, 0) : 0;
  if (brk_req)
    PIN_SetSyscallNumber(ctxt, std, SYS_getpid);
}

void sync_brk_exit(THREADID, CONTEXT* ctxt, SYSCALL_STANDARD std, VOID*) {
  if (brk_req)
    PIN_SetSyscallReturn(ctxt, std, brk_req);
}
#endif

void insert_logging(const INS& ins) {
  if(INS_Category(ins) == XED_CATEGORY_COND_BR) {
    INS_InsertCall(ins, IPOINT_BEFORE, AFUNPTR(logging), IARG_ADDRINT,
                   INS_NextAddress(ins), IARG_ADDRINT, INS_Address(ins),
                   IARG_BOOL, INS_HasFallThrough(ins), IARG_BRANCH_TAKEN,
                   IARG_END);
  } else {
    INS_InsertCall(ins, IPOINT_BEFORE, AFUNPTR(logging), IARG_ADDRINT,
                   INS_NextAddress(ins), IARG_ADDRINT, INS_Address(ins),
                   IARG_BOOL, INS_HasFallThrough(ins), IARG_BOOL, false,
                   IARG_END);
  }
}

void insert_check_for_magic_instructions(const INS& ins) {
  if(INS_IsXchg(ins) && INS_OperandReg(ins, 0) == REG_GCX &&
     INS_OperandReg(ins, 1) == REG_GCX) {
    INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)handle_scarab_marker, IARG_REG_VALUE, LEVEL_BASE::REG_RCX, IARG_END);
  }
}

void insert_processing_for_syscalls(const INS& ins) {
  INS_InsertCall(ins, IPOINT_BEFORE, AFUNPTR(process_syscall), IARG_INST_PTR,
                 IARG_SYSCALL_NUMBER, IARG_SYSARG_VALUE, 0, IARG_SYSARG_VALUE,
                 1, IARG_SYSARG_VALUE, 2, IARG_SYSARG_VALUE, 3,
                 IARG_SYSARG_VALUE, 4, IARG_SYSARG_VALUE, 5, IARG_CONTEXT,
                 IARG_BOOL, INS_IsSyscall(ins), IARG_END);
}

void insert_checks_for_control_flow(const INS& ins) {
  if (INS_IsRet(ins)) {
    INS_InsertCall(ins, IPOINT_BEFORE, AFUNPTR(check_ret_control_ins), IARG_MEMORYREAD_EA, IARG_MEMORYREAD_SIZE,
                   IARG_END);
  } else if (INS_IsBranch(ins) || INS_IsCall(ins)) {
    if (INS_IsDirectControlFlow(ins)) {
      if(INS_Category(ins) == XED_CATEGORY_COND_BR) {
        INS_InsertCall(ins, IPOINT_BEFORE, AFUNPTR(check_nonret_control_ins), IARG_BRANCH_TAKEN, IARG_ADDRINT,
                       INS_DirectControlFlowTargetAddress(ins), IARG_END);
      } else {
        INS_InsertCall(ins, IPOINT_BEFORE, AFUNPTR(check_nonret_control_ins), IARG_BOOL, true, IARG_ADDRINT,
                       INS_DirectControlFlowTargetAddress(ins), IARG_END);
      }
    } else if (INS_IsMemoryRead(ins)) {
      INS_InsertCall(ins, IPOINT_BEFORE,
                     AFUNPTR(check_nonret_control_mem_target), IARG_BOOL, true,
                     IARG_MEMORYREAD_EA, IARG_MEMORYREAD_SIZE, IARG_END);
    } else if (INS_MaxNumRRegs(ins) > 0) {
      INS_InsertCall(ins, IPOINT_BEFORE, AFUNPTR(check_nonret_control_ins),
                     IARG_BOOL, true, IARG_REG_VALUE, INS_RegR(ins, 0),
                     IARG_END);
    } else {
      // Force WPNM
      INS_InsertCall(ins, IPOINT_BEFORE,
                     AFUNPTR(check_nonret_control_mem_target), IARG_BOOL, true,
                     IARG_ADDRINT, 0, IARG_UINT32, 0, IARG_END);
    }
  }
}

ADDRINT redirect_is_pending() {
  return redirect_pending || capture_pending;
}

// After the instruction's BEFORE calls: a deferred redirect runs with the live context.
// PIN waits for scarab's decision right after a control-flow op: at a basic-block head (any trace entered
// after a CF op starts a block), or for a REP iteration (CF_REP) at the REP itself or the instruction after
// it -- PIN does not end blocks at REP instructions.
bool is_capture_site(const INS& ins) {
  const INS prev = INS_Prev(ins);
  return !INS_Valid(prev) || INS_IsControlFlow(prev) || INS_HasRealRep(ins) || INS_HasRealRep(prev);
}

void set_capture_site(BOOL site) {
  at_capture_site = site;
}

void insert_pending_redirect(const INS& ins) {
  if (!lazy_ctxt || !is_capture_site(ins))
    return;
  INS_InsertIfCall(ins, IPOINT_BEFORE, (AFUNPTR)redirect_is_pending, IARG_END);
  INS_InsertThenCall(ins, IPOINT_BEFORE, (AFUNPTR)do_pending_redirect, IARG_CONST_CONTEXT, IARG_END);
}

void insert_branch_context_saves(const INS& ins) {
  if (lazy_ctxt)  // the context is captured on redirect instead
    return;
  // scarab control flow: branches, calls, rets, and REP string ops (CF_REP, one uid per iteration)
  if (INS_IsRet(ins) || INS_IsBranch(ins) || INS_IsCall(ins) || INS_HasRealRep(ins)) {
    if (INS_IsValidForIpointAfter(ins))
      INS_InsertCall(ins, IPOINT_AFTER, (AFUNPTR)save_branch_context, IARG_CONST_CONTEXT, IARG_END);
    if (INS_IsValidForIpointTakenBranch(ins))
      INS_InsertCall(ins, IPOINT_TAKEN_BRANCH, (AFUNPTR)save_branch_context, IARG_CONST_CONTEXT, IARG_END);
  }
}

void insert_blocked_cf_capture(const INS& ins) {
  if (!(INS_IsRet(ins) || INS_IsBranch(ins) || INS_IsCall(ins)) || INS_IsFarRet(ins) || INS_IsFarCall(ins) ||
      INS_IsFarJump(ins))
    return;
  INT32 sp_delta = 0;
  ADDRINT push = 0;
  if (INS_IsRet(ins)) {
    const xed_decoded_inst_t* xedd = INS_XedDec(ins);
    sp_delta = sizeof(ADDRINT) +
               (xed_decoded_inst_get_immediate_width(xedd) ? xed_decoded_inst_get_unsigned_immediate(xedd) : 0);
  } else if (INS_IsCall(ins)) {
    sp_delta = -(INT32)sizeof(ADDRINT);
    push = INS_NextAddress(ins);
  }
  // the target as the control-flow checks see it: a wrong-path memory target may be unmapped, so it is read
  // with PIN_SafeCopy, never by PIN (IARG_BRANCH_TARGET_ADDR)
  IARGLIST target = IARGLIST_Alloc();
  if (INS_IsDirectControlFlow(ins))
    IARGLIST_AddArguments(target, IARG_ADDRINT, INS_DirectControlFlowTargetAddress(ins), IARG_BOOL, false, IARG_END);
  else if (INS_IsMemoryRead(ins))
    IARGLIST_AddArguments(target, IARG_MEMORYREAD_EA, IARG_BOOL, true, IARG_END);
  else if (INS_MaxNumRRegs(ins) > 0)
    IARGLIST_AddArguments(target, IARG_REG_VALUE, INS_RegR(ins, 0), IARG_BOOL, false, IARG_END);
  else
    IARGLIST_AddArguments(target, IARG_ADDRINT, 0, IARG_BOOL, false, IARG_END);
  INS_InsertIfCall(ins, IPOINT_BEFORE, (AFUNPTR)blocked_cf, IARG_IARGLIST, target, IARG_BRANCH_TAKEN, IARG_END);
  INS_InsertThenCall(ins, IPOINT_BEFORE, (AFUNPTR)capture_blocked_cf, IARG_CONST_CONTEXT, IARG_ADDRINT,
                     (ADDRINT)sp_delta, IARG_ADDRINT, push, IARG_END);
  IARGLIST_Free(target);
}

void insert_processing_for_nonsyscall_instructions(const INS& ins) {
  // the dummy jump after a right-path exception checkpoints the live context
  INS_InsertIfCall(ins, IPOINT_BEFORE, (AFUNPTR)rightpath_exc_pending, IARG_END);
  INS_InsertThenCall(ins, IPOINT_BEFORE, (AFUNPTR)handle_rightpath_exc, IARG_CONST_CONTEXT, IARG_END);

  // Only branches are recovery points: they checkpoint the context after they execute.
  const bool save_ctxt = KnobCheckpointMemOps.Value() && (INS_IsMemoryRead(ins) || INS_IsMemoryWrite(ins));
  IARGLIST ctxt_arg = IARGLIST_Alloc();
  if (save_ctxt)
    IARGLIST_AddArguments(ctxt_arg, IARG_CONST_CONTEXT, IARG_END);
  else
    IARGLIST_AddArguments(ctxt_arg, IARG_PTR, nullptr, IARG_END);

  if(!INS_IsMemoryWrite(ins)) {
    INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)before_ins_no_mem, IARG_IARGLIST, ctxt_arg, IARG_END);
  } else {
    if (!INS_HasScatteredMemoryAccess(ins)) {
      // Single memory op (known size); scatter/gather -> multi-mem path below
      INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)before_ins_one_mem, IARG_IARGLIST, ctxt_arg, IARG_MEMORYWRITE_EA,
                     IARG_MEMORYWRITE_SIZE, IARG_END);
    } else {
      // Multiple memory ops; the context is also needed for the scatter mask
      INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)before_ins_multi_mem, IARG_CONST_CONTEXT, IARG_MULTI_MEMORYACCESS_EA,
                     IARG_BOOL, INS_IsVscatter(ins), IARG_BOOL, save_ctxt, IARG_END);
    }
  }
  IARGLIST_Free(ctxt_arg);

  insert_branch_context_saves(ins);
}

REG wrongpath_ea_regs[3];

// The memory operands a wrong-path access is resteered through (wrongpath_mem_ea): their count, indices in ops
UINT32 resteer_operands(const INS& ins, UINT32 ops[3]) {
  // PIN aborts rewriting a nested ENTER or a PUSH/POP of memory
  const OPCODE op = INS_Opcode(ins);
  if (INS_HasScatteredMemoryAccess(ins) || op == XED_ICLASS_ENTER ||
      ((op == XED_ICLASS_PUSH || op == XED_ICLASS_POP) && INS_MemoryOperandCount(ins) > 1))
    return 0;
  UINT32 n = 0;
  for (UINT32 i = 0; i < INS_MemoryOperandCount(ins); i++) {
    const USIZE size = INS_MemoryOperandSize(ins, i);
    if ((!INS_MemoryOperandIsRead(ins, i) && !INS_MemoryOperandIsWritten(ins, i)) || size > 4096)
      continue;
    ASSERTM(0, n < 3, "More than 3 memory operands at %" PRIx64 "\n", (uint64_t)INS_Address(ins));
    ops[n++] = i;
  }
  return n;
}

// Merged per-instruction calls. Flag bits beyond the decoder's (decoder.h): logging's fall-through and
// taken inputs, before_ins_one_mem, a lazy-capture site, the control-flow check kind, and the previous
// instruction's folded AFTER, and the one memory operand ins_before resteers.
enum {
  PX_FALLTHROUGH = 1 << 4,
  PX_LOG_TAKEN = 1 << 5,
  PX_ONE_MEM = 1 << 6,
  PX_CAPTURE_SITE = 1 << 7,
  PX_CF_SHIFT = 11,
  PX_PREV_DST = 1 << 14,
  PX_RESTEER = 1 << 15
};
enum {
  PX_CF_NONE,
  PX_CF_RET,
  PX_CF_COND,
  PX_CF_DIRECT,
  PX_CF_MEM,
  PX_CF_REG,
  PX_CF_FORCE_WPNM
};
// a control-flow instruction's constant arg: its sp_delta (capture_blocked_cf) in the low 32 bits
const ADDRINT PX_CF_ARG_CALL = 1ull << 32;      // pushes its next address
const ADDRINT PX_CF_ARG_NO_CHECK = 1ull << 33;  // a far transfer: no blocked_cf

// The separate calls' order: logging (counts down fast_forward_count, which the rest reads), decoder,
// control-flow check, then checkpoint and the scarab protocol.
ADDRINT ins_before(ctype_pin_inst* info, ADDRINT iaddr, UINT32 flags, const ADDRINT* a) {
  at_capture_site = (flags & PX_CAPTURE_SITE) != 0;
  const UINT32 cf = (flags >> PX_CF_SHIFT) & 7;
  const CONTEXT* ctxt = (at_capture_site || cf != PX_CF_NONE) ? (const CONTEXT*)*a++ : nullptr;
  const ADDRINT cf_arg = (cf != PX_CF_NONE) ? *a++ : PX_CF_ARG_NO_CHECK;
  if (ctxt && rightpath_exc_pending())  // its dummy jump checkpoints the live context; the handler starts a trace
    handle_rightpath_exc(ctxt);
  ASSERTM(0, !rightpath_exc_pending(), "Right-path exception pending at a non-capture site %" PRIx64 "\n",
          (uint64_t)iaddr);
  const Dec_Vals v = pin_decoder_parse(flags, a);
  const ADDRINT* p = v.end;
  const UINT32 write_size = (flags & PX_ONE_MEM) ? (UINT32)*p++ : 0;
  const ADDRINT reg_target = (cf == PX_CF_REG) ? *p++ : 0;
  // blocked_cf on the target the control-flow check reads (insert_blocked_cf_capture for the separate calls)
  if (!(cf_arg & PX_CF_ARG_NO_CHECK)) {
    const bool in_mem = cf == PX_CF_RET || cf == PX_CF_MEM;
    const ADDRINT target = in_mem                                     ? v.ld_ea
                           : (cf == PX_CF_COND || cf == PX_CF_DIRECT) ? info->st.branch_target
                           : (cf == PX_CF_REG)                        ? reg_target
                                                                      : 0;
    if (blocked_cf(target, in_mem, cf == PX_CF_COND ? v.taken : true))
      capture_blocked_cf(ctxt, (INT32)cf_arg, (cf_arg & PX_CF_ARG_CALL) ? iaddr + info->st.size : 0);
  }
  ADDRINT ea = 0;
  if (flags & PX_RESTEER) {  // resteer_ea for the one memory operand: its size, read and write bits
    const ADDRINT op = *p++;
    ea = (op & (1ull << 32)) ? v.ld_ea : v.st_ea;
    if (on_wrongpath)
      ea = wrongpath_mem_ea(ea, (UINT32)op, (op >> 33) & 1);
  }
  if (flags & PX_PREV_DST) {  // the previous instruction's AFTER work (after_folded)
    const ADDRINT prev = pin_decoder_get_latest_inst()->st.instruction_addr;
    const UINT32 prev_flags = (UINT32)*p++;
    pin_decoder_after(prev, prev_flags, p);
    after_ins_restage_op(prev);
  }

  logging(iaddr + info->st.size, iaddr, (flags & PX_FALLTHROUGH) != 0, (flags & PX_LOG_TAKEN) && v.taken);
  pin_decoder_before(info, iaddr, flags, v);
  switch (cf) {
    case PX_CF_RET:
      check_ret_control_ins(v.ld_ea, v.ld_size);
      break;
    case PX_CF_COND:
      check_nonret_control_ins(v.taken, info->st.branch_target);
      break;
    case PX_CF_DIRECT:
      check_nonret_control_ins(true, info->st.branch_target);
      break;
    case PX_CF_MEM:
      check_nonret_control_mem_target(true, v.ld_ea, v.ld_size);
      break;
    case PX_CF_REG:
      check_nonret_control_ins(true, reg_target);
      break;
    case PX_CF_FORCE_WPNM:
      check_nonret_control_mem_target(true, 0, 0);
      break;
  }
  if (flags & PX_ONE_MEM)
    before_ins_one_mem(nullptr, v.st_ea, write_size);
  else
    before_ins_no_mem(nullptr);
  if (ctxt && lazy_ctxt && redirect_is_pending())
    do_pending_redirect(ctxt);
  return ea;
}

ADDRINT ins_after(ctype_pin_inst* info, ADDRINT iaddr, UINT32 flags, const ADDRINT* a) {
  pin_decoder_after(iaddr, flags, a);
  after_ins_restage_op(iaddr);
  return 0;
}

// Instruments ins with the merged calls (insert_merged_calls) rather than the separate ones.
bool merged_ins(const INS& ins) {
  const bool magic = INS_IsXchg(ins) && INS_OperandReg(ins, 0) == REG_GCX && INS_OperandReg(ins, 1) == REG_GCX;
  const bool mem = INS_IsMemoryRead(ins) || INS_IsMemoryWrite(ins);
  return !INS_IsSyscall(ins) && !is_ifetch_barrier(INS_XedDec(ins)) && !magic && !INS_IsVgather(ins) &&
         !INS_IsVscatter(ins) && !INS_HasScatteredMemoryAccess(ins) && !(KnobCheckpointMemOps.Value() && mem);
}

// ins's AFTER work (destination values, re-staging its op) runs in the next instruction's BEFORE call: within
// straight-line code the next instruction runs right after ins, with ins's destinations written.
bool after_folded(const INS& ins) {
  const INS next = INS_Next(ins);
  return INS_Valid(next) && merged_ins(ins) && merged_ins(next) && INS_HasFallThrough(ins) && !INS_IsControlFlow(ins) &&
         !INS_HasRealRep(ins) && INS_IsValidForIpointAfter(ins) && pin_decoder_dsts_fit_slots(INS_Address(ins));
}

// One BEFORE and one AFTER call for an ordinary instruction (PIN's JIT cost grows with the number of
// analysis calls); no AFTER call when after_folded. Returns false, inserting nothing, for instructions
// that keep the separate calls.
bool insert_merged_calls(const INS& ins) {
  if (!merged_ins(ins))
    return false;

  ctype_pin_inst* info = pin_decoder_prepare(ins);
  uns nargs = 0;
  IARGLIST args = IARGLIST_Alloc();
  const bool capture_site = is_capture_site(ins);
  const bool is_cf = INS_IsRet(ins) || INS_IsBranch(ins) || INS_IsCall(ins);
  // the right-path exception, the pending redirect and blocked_cf run in ins_before with the live context
  if (capture_site || is_cf) {
    IARGLIST_AddArguments(args, IARG_CONST_CONTEXT, IARG_END);
    nargs++;
  }
  if (is_cf) {
    INT32 sp_delta = 0;
    ADDRINT cf_arg = 0;
    if (INS_IsFarRet(ins) || INS_IsFarCall(ins) || INS_IsFarJump(ins)) {
      cf_arg = PX_CF_ARG_NO_CHECK;
    } else if (INS_IsRet(ins)) {
      const xed_decoded_inst_t* xedd = INS_XedDec(ins);
      sp_delta = sizeof(ADDRINT) +
                 (xed_decoded_inst_get_immediate_width(xedd) ? xed_decoded_inst_get_unsigned_immediate(xedd) : 0);
    } else if (INS_IsCall(ins)) {
      sp_delta = -(INT32)sizeof(ADDRINT);
      cf_arg = PX_CF_ARG_CALL;
    }
    IARGLIST_AddArguments(args, IARG_ADDRINT, cf_arg | (UINT32)sp_delta, IARG_END);
    nargs++;
  }
  UINT32 flags = pin_decoder_add_before_args(ins, info, args, &nargs);
  if (INS_HasFallThrough(ins))
    flags |= PX_FALLTHROUGH;
  if (capture_site)
    flags |= PX_CAPTURE_SITE;
  if (INS_Category(ins) == XED_CATEGORY_COND_BR)
    flags |= PX_LOG_TAKEN;
  if (INS_IsMemoryWrite(ins)) {
    flags |= PX_ONE_MEM;
    IARGLIST_AddArguments(args, IARG_MEMORYWRITE_SIZE, IARG_END);
    nargs++;
  }
  UINT32 cf = PX_CF_NONE;
  if (INS_IsRet(ins)) {
    cf = PX_CF_RET;
  } else if (INS_IsBranch(ins) || INS_IsCall(ins)) {
    if (INS_IsDirectControlFlow(ins)) {
      cf = INS_Category(ins) == XED_CATEGORY_COND_BR ? PX_CF_COND : PX_CF_DIRECT;
    } else if (INS_IsMemoryRead(ins)) {
      cf = PX_CF_MEM;
    } else if (INS_MaxNumRRegs(ins) > 0) {
      cf = PX_CF_REG;
      IARGLIST_AddArguments(args, IARG_REG_VALUE, INS_RegR(ins, 0), IARG_END);
      nargs++;
    } else {
      cf = PX_CF_FORCE_WPNM;
    }
  }
  flags |= cf << PX_CF_SHIFT;
  UINT32 ops[3];
  const bool resteer = resteer_operands(ins, ops) == 1;
  if (resteer) {
    flags |= PX_RESTEER;
    IARGLIST_AddArguments(args, IARG_ADDRINT,
                          (ADDRINT)INS_MemoryOperandIsWritten(ins, ops[0]) << 33 |
                              (ADDRINT)INS_MemoryOperandIsRead(ins, ops[0]) << 32 | INS_MemoryOperandSize(ins, ops[0]),
                          IARG_END);
    nargs++;
  }
  const INS prev = INS_Prev(ins);
  if (INS_Valid(prev) && after_folded(prev)) {
    flags |= PX_PREV_DST;
    IARGLIST prev_args = IARGLIST_Alloc();
    uns prev_nargs = 0;
    const UINT32 prev_flags = pin_decoder_add_prev_dst_args(ins, INS_Address(prev), prev_args, &prev_nargs);
    IARGLIST_AddArguments(args, IARG_UINT32, prev_flags, IARG_IARGLIST, prev_args, IARG_END);
    IARGLIST_Free(prev_args);
    nargs += 1 + prev_nargs;
  }
  if (resteer) {
    INS_InsertCall(ins, IPOINT_BEFORE, merged_entry<ins_before>(nargs), IARG_PTR, info, IARG_INST_PTR, IARG_UINT32,
                   flags, IARG_IARGLIST, args, IARG_RETURN_REGS, wrongpath_ea_regs[0], IARG_END);
    INS_RewriteMemoryOperand(ins, ops[0], wrongpath_ea_regs[0]);
  } else {
    INS_InsertCall(ins, IPOINT_BEFORE, merged_entry<ins_before>(nargs), IARG_PTR, info, IARG_INST_PTR, IARG_UINT32,
                   flags, IARG_IARGLIST, args, IARG_END);
  }
  IARGLIST_Free(args);

  if (INS_IsValidForIpointAfter(ins) && !after_folded(ins)) {
    nargs = 0;
    args = IARGLIST_Alloc();
    flags = pin_decoder_add_after_args(ins, info, args, &nargs);
    INS_InsertCall(ins, IPOINT_AFTER, merged_entry<ins_after>(nargs), IARG_PTR, info, IARG_INST_PTR, IARG_UINT32, flags,
                   IARG_IARGLIST, args, IARG_END);
    IARGLIST_Free(args);
  }
  insert_branch_context_saves(ins);
  return true;
}

ADDRINT resteer_ea(ADDRINT ea, UINT32 size, BOOL write) {
  return on_wrongpath ? wrongpath_mem_ea(ea, size, write) : ea;
}

void insert_wrongpath_mem_resteer(const INS& ins) {
  UINT32 ops[3];
  const UINT32 n = resteer_operands(ins, ops);
  if (n == 1 && merged_ins(ins))  // ins_before resteers it
    return;
  for (UINT32 j = 0; j < n; j++) {
    const UINT32 i = ops[j];
    INS_InsertCall(ins, IPOINT_BEFORE, AFUNPTR(resteer_ea), IARG_MEMORYOP_EA, i, IARG_UINT32,
                   INS_MemoryOperandSize(ins, i), IARG_BOOL, INS_MemoryOperandIsWritten(ins, i), IARG_RETURN_REGS,
                   wrongpath_ea_regs[j], IARG_END);
    INS_RewriteMemoryOperand(ins, i, wrongpath_ea_regs[j]);
  }
}

void instrumentation_func_per_trace(TRACE trace, void* v) {
  (hyper_ff ? ha_ff_traces : ha_traces)++;
  (hyper_ff ? ha_ff_ins : ha_ins) += TRACE_NumIns(trace);
#ifdef DEBUG_PRINT
  stringstream instructions_ss;

  for(BBL bbl = TRACE_BblHead(trace); BBL_Valid(bbl); bbl = BBL_Next(bbl)) {
    for(INS ins = BBL_InsHead(bbl); INS_Valid(ins); ins = INS_Next(ins)) {
      instructions_ss << "0x" << hex << INS_Address(ins) << endl;
    }
  }

  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "Instrumenting Trace at address 0x%p. Instructions:\n%s\n",
            (void*)TRACE_Address(trace), instructions_ss.str().c_str());
#endif

  // used to be IPOINT_ANYWHERE
  if(hyper_ff) {
    for(BBL bbl = TRACE_BblHead(trace); BBL_Valid(bbl); bbl = BBL_Next(bbl)) {
      UINT32 non_rep_count = 0;
      for (INS ins = BBL_InsHead(bbl); INS_Valid(ins); ins = INS_Next(ins)) {
        if (INS_HasRealRep(ins)) {
          INS_InsertIfCall(ins, IPOINT_BEFORE, (AFUNPTR)docount_rep, IARG_FAST_ANALYSIS_CALL, IARG_INST_PTR, IARG_END);
          INS_InsertThenCall(ins, IPOINT_BEFORE, (AFUNPTR)docount_event, IARG_END);
        } else {
          non_rep_count++;
        }
      }

      if (non_rep_count > 0) {
        BBL_InsertIfCall(bbl, IPOINT_BEFORE, (AFUNPTR)docount, IARG_FAST_ANALYSIS_CALL, IARG_UINT32, non_rep_count,
                         IARG_END);
        BBL_InsertThenCall(bbl, IPOINT_BEFORE, (AFUNPTR)docount_event, IARG_END);
      }
    }
  }
}

void instrumentation_func_per_instruction(INS ins, void* v) {
  if(!started) {
    INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)redirect, IARG_CONTEXT,
                   IARG_END);
  } else {
    if (!hyper_ff) {
      DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                "Instrument from Instruction() eip=%" PRIx64 "\n",
                (uint64_t)INS_Address(ins));

      xed_decoded_inst_t* xed_ins = INS_XedDec(ins);
      insert_wrongpath_mem_resteer(ins);
      if (!merged_ins(ins))
        insert_blocked_cf_capture(ins);
      if (insert_merged_calls(ins))
        return;

      if (lazy_ctxt)
        INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)set_capture_site, IARG_BOOL, is_capture_site(ins), IARG_END);
      insert_logging(ins);
      insert_check_for_magic_instructions(ins);

      // Inserting functions to create a compressed op
      pin_decoder_insert_analysis_functions(ins);

      // Re-stage the mailbox at IPOINT_AFTER (runs after create_compressed_op_after) so the staged
      // copy carries the destination register values, which are only produced at AFTER.
      if (INS_IsValidForIpointAfter(ins))
        INS_InsertCall(ins, IPOINT_AFTER, (AFUNPTR)after_ins_restage_op, IARG_INST_PTR, IARG_END);

      if(INS_IsSyscall(ins) || is_ifetch_barrier(xed_ins)) {
        insert_processing_for_syscalls(ins);
      } else {
        insert_checks_for_control_flow(ins);
        insert_processing_for_nonsyscall_instructions(ins);
      }
      insert_pending_redirect(ins);

#ifdef DEBUG_PRINT
      stringstream ss;
      if (INS_IsDirectControlFlow(ins)) {
        ss << "0x" << hex << INS_DirectControlFlowTargetAddress(ins);
      } else {
        ss << "(not a direct branch or call)";
      }

      DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                "Leaving Instrument from Instruction() eip=%" PRIx64
                ", %s, direct target: %s\n",
                (uint64_t)INS_Address(ins), INS_Mnemonic(ins).c_str(),
                ss.str().c_str());
#endif
    }
  }
}

}  // namespace

void Fini(INT32 code, void* v) {
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "Fini reached, app exit code=%d\n.", code);
  *out << "WRONGPATH_BLOCKS unmapped " << wrongpath_blocks[WPNM_REASON_WRONG_PATH_UNMAPPED] << " undecodable "
       << wrongpath_blocks[WPNM_REASON_WRONG_PATH_UNDECODABLE] << " unsupported "
       << wrongpath_blocks[WPNM_REASON_WRONG_PATH_UNSUPPORTED] << " resteered accesses " << wrongpath_resteers << endl;
  *out << "End of program reached, disconnect from Scarab.\n" << endl;
  scarab->disconnect();
  *out << "Pintool Fini Reached.\n" << endl;
}

int main(int argc, char* argv[]) {
#if DEBUG_PRINT
  setbuf(stdout, NULL);
#endif

  // Read memmap for process
  page_table = new pageTableStruct();
  update_page_table(page_table);

#ifdef ENABLE_PINPLAY
  // SDE owns the pinplay engine and the -log/-replay knobs; init through SDE so a
  // pinball can be replayed deterministically instead of running the live program.
  (void)&Usage;  // unused on the SDE init path
  PIN_InitSymbols();
  sde_pin_init(argc, argv);
#if PIN_PRODUCT_VERSION_MAJOR >= 4
  // Pin 4 (SDE 10): sde_init() no longer turns on -replay, so activate it here
  sde_tracing_flags(argc, argv);
#endif
  sde_init();
#if PIN_PRODUCT_VERSION_MAJOR >= 4
  sde_tracing_activate(argc, argv);
#endif
  sync_fds();
#else
  if(PIN_Init(argc, argv)) {
    return Usage();
  }
#endif

  // if no start EIP was specified, then we don't need to redirect,
  // and so we have "started"
  started   = (0 == KnobStartRip.Value());
  start_rip = KnobStartRip.Value();

  heartbeat_enabled = KnobHeartbeatEnabled.Value();
  max_buffer_size   = KnobMaxBufferSize.Value();
  lazy_ctxt = KnobLazyCtxt.Value();

  fast_forward_count = KnobFastForwardCount.Value();
  fast_forward_to_pin_start =
    (fast_forward_count = KnobFastForwardToStartInst.Value());
  hyper_fast_forward_count = KnobHyperFastForwardCount.Value() -
                             hyper_fast_forward_delta;
  orig_hyper_fast_forward_count = KnobHyperFastForwardCount.Value();

  dbg_print_start_uid = KnobDebugPrintStartUid.Value();
  dbg_print_end_uid   = KnobDebugPrintEndUid.Value();

  register_signal_handlers();

  hyper_ff = false;
  if(hyper_fast_forward_count > 0) {
    hyper_ff = true;
    *out << "Entering Hyper Fast Forward Mode: " << hyper_fast_forward_count
         << " ins remaining" << endl;
  } else if(fast_forward_count > 0) {
    if(fast_forward_to_pin_start) {
      *out << "Entering Fast Forward Mode: looking for start instruction"
           << endl;
    } else {
      *out << "Entering Fast Forward Mode: " << fast_forward_count
           << " ins remaining" << endl;
    }
  }

  max_buffer_size = KnobMaxBufferSize.Value();
  string fileName = KnobOutputFile.Value();

  if(!fileName.empty()) {
    out = new std::ofstream(fileName.c_str());
  }

  pin_decoder_init(true, out);

  // Register function to be called to instrument traces
  TRACE_AddInstrumentFunction(instrumentation_func_per_trace, 0);
  INS_AddInstrumentFunction(instrumentation_func_per_instruction, 0);
  IMG_AddInstrumentFunction(app_image_load, 0);
  IMG_AddUnloadFunction(app_image_unload, 0);
  for (REG& r : wrongpath_ea_regs)
    r = PIN_ClaimToolRegister();

  // Register function to be called when the application exits
  PIN_AddFiniFunction(Fini, 0);

  scarab = new Client(KnobSocketPath, KnobCoreId);

#ifdef ENABLE_PINPLAY
  PIN_AddThreadStartFunction(protect_code_segments, 0);
  PIN_AddThreadStartFunction(sync_fs_base, 0);
  PIN_AddSyscallEntryFunction(sync_brk_entry, 0);
  PIN_AddSyscallExitFunction(sync_brk_exit, 0);
#endif

  // Start the program, never returns
  PIN_StartProgram();
  return 0;
}

/* ===================================================================== */
/* eof */
/* ===================================================================== */
