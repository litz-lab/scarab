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

#include "exception_handling.h"

#include <cstdio>
#include <cstring>

#include "main_loop.h"
#include "scarab_interface.h"

// A fault in PIN, the tool or an in-PIN scarab. Resolve the addresses with addr2line, less the image's load address.
static EXCEPT_HANDLING_RESULT report_internal_fault(THREADID tid, EXCEPTION_INFO* info, PHYSICAL_CONTEXT* ctxt,
                                                    void* v) {
  static bool reported = false;
  if (reported)  // the report itself faulted
    return EHR_CONTINUE_SEARCH;
  reported = true;

  fprintf(stderr, "PIN: internal fault: %s\nuid %" PRIu64 " next_eip %" PRIx64 " wrongpath %d\n",
          PIN_ExceptionToString(info).c_str(), uid_ctr, (uint64_t)next_eip, on_wrongpath);
  for (REG r : {REG_INST_PTR, REG_STACK_PTR, REG_GAX, REG_GBX, REG_GCX, REG_GDX, REG_GSI, REG_GDI, REG_GBP,
                LEVEL_BASE::REG_R8, LEVEL_BASE::REG_R9, LEVEL_BASE::REG_R10, LEVEL_BASE::REG_R11, LEVEL_BASE::REG_R12,
                LEVEL_BASE::REG_R13, LEVEL_BASE::REG_R14, LEVEL_BASE::REG_R15})
    fprintf(stderr, "%s %" PRIx64 "\n", REG_StringShort(r).c_str(), (uint64_t)PIN_GetPhysicalContextReg(ctxt, r));

  // the images' code, and the stack words that point into it: the return addresses, among stale ones
  static const int MAX_RANGES = 256;
  uint64_t lo[MAX_RANGES], hi[MAX_RANGES];
  int num_ranges = 0;
  char line[512];
  FILE* maps = fopen("/proc/self/maps", "r");
  while (maps && num_ranges < MAX_RANGES && fgets(line, sizeof(line), maps)) {
    if (strstr(line, " r-xp ") && strchr(line, '/') &&
        sscanf(line, "%" SCNx64 "-%" SCNx64, &lo[num_ranges], &hi[num_ranges]) == 2) {
      fputs(line, stderr);
      num_ranges++;
    }
  }
  const ADDRINT sp = PIN_GetPhysicalContextReg(ctxt, REG_STACK_PTR);
  ADDRINT word;
  for (int off = 0; off < 4096 && PIN_SafeCopy(&word, (void*)(sp + off), sizeof(word)) == sizeof(word); off += 8)
    for (int i = 0; i < num_ranges; i++)
      if (word >= lo[i] && word < hi[i])
        fprintf(stderr, "stack+%d %" PRIx64 "\n", off, (uint64_t)word);
  return EHR_CONTINUE_SEARCH;
}

void register_signal_handlers() {
  PIN_AddInternalExceptionHandler(report_internal_fault, 0);

  // Intercept signals to see exceptions
  PIN_InterceptSignal(SIGFPE, signal_handler, 0);
  PIN_InterceptSignal(SIGILL, signal_handler, 0);
  PIN_InterceptSignal(SIGSEGV, signal_handler, 0);
  PIN_InterceptSignal(SIGBUS, signal_handler, 0);

  PIN_InterceptSignal(SIGHUP, dummy_handler, 0);
  PIN_InterceptSignal(SIGINT, dummy_handler, 0);
  PIN_InterceptSignal(SIGQUIT, dummy_handler, 0);
  PIN_InterceptSignal(SIGTRAP, dummy_handler, 0);
  PIN_InterceptSignal(SIGIOT, dummy_handler, 0);
  PIN_InterceptSignal(SIGKILL, dummy_handler, 0);
  PIN_InterceptSignal(SIGUSR1, dummy_handler, 0);
  PIN_InterceptSignal(SIGUSR2, dummy_handler, 0);
  PIN_InterceptSignal(SIGPIPE, dummy_handler, 0);
  PIN_InterceptSignal(SIGALRM, dummy_handler, 0);
  PIN_InterceptSignal(SIGTERM, dummy_handler, 0);
  PIN_InterceptSignal(SIGSTKFLT, dummy_handler, 0);
  PIN_InterceptSignal(SIGCHLD, dummy_handler, 0);
  PIN_InterceptSignal(SIGCONT, dummy_handler, 0);
  PIN_InterceptSignal(SIGSTOP, dummy_handler, 0);
  PIN_InterceptSignal(SIGTSTP, dummy_handler, 0);
  PIN_InterceptSignal(SIGTTIN, dummy_handler, 0);
  PIN_InterceptSignal(SIGTTOU, dummy_handler, 0);
  PIN_InterceptSignal(SIGURG, dummy_handler, 0);
  PIN_InterceptSignal(SIGXCPU, dummy_handler, 0);
  PIN_InterceptSignal(SIGXFSZ, dummy_handler, 0);
  PIN_InterceptSignal(SIGVTALRM, dummy_handler, 0);
  PIN_InterceptSignal(SIGPROF, dummy_handler, 0);
  PIN_InterceptSignal(SIGWINCH, dummy_handler, 0);
  PIN_InterceptSignal(SIGIO, dummy_handler, 0);
  PIN_InterceptSignal(SIGPWR, dummy_handler, 0);
}

bool dummy_handler(THREADID tid, INT32 sig, CONTEXT* ctxt, bool hasHandler,
                   const EXCEPTION_INFO* pExceptInfo, void* v) {
#ifdef DEBUG_PRINT
  ADDRINT curr_eip;
  PIN_GetContextRegval(ctxt, REG_INST_PTR, (UINT8*)&curr_eip);
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "dummyhandler curr_uid=%" PRIu64 ", curr_eip=%" PRIx64 ", sig=%d\n",
            uid_ctr, (uint64_t)curr_eip, sig);
#endif

  return true;
}

bool signal_handler(THREADID tid, INT32 sig, CONTEXT* ctxt, bool hasHandler,
                    const EXCEPTION_INFO* pExceptInfo, void* v) {
  ADDRINT curr_eip;
  PIN_GetContextRegval(ctxt, REG_INST_PTR, (UINT8*)&curr_eip);
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "signalhandler curr_uid=%" PRIu64 ", curr_eip=%" PRIx64
            ", sig=%d, wp=%d\n",
            uid_ctr, (uint64_t)curr_eip, sig, on_wrongpath);
  // During hyper fast-forward, fast_forward_count is 0 (only hyper_fast_forward_count
  // counts down), so an app exception here must NOT be processed as a simulated
  // right-path exception -- no op was staged into the mailbox yet, so the first
  // do_fe_null would assert "Expected full mailbox". Treat hyper-FF like regular FF
  // (fall through, deliver to the app).
  if ((!fast_forward_count && !hyper_ff) || on_wrongpath) {
    if(on_wrongpath) {
      if(sig == SIGFPE || sig == SIGSEGV || sig == SIGBUS) {
        // resuming at the faulting instruction would fault again inside this handler, until PIN's stack overflows
        ASSERTM(0, next_eip != curr_eip, "Wrong-path fault fetching %" PRIx64 "\n", (uint64_t)curr_eip);
        PIN_SetContextRegval(ctxt, REG_INST_PTR, (const UINT8*)(&next_eip));

        // mark the checkpoint for the excepting instruction as unretireable
        INT64 idx = checkpoints.get_head_index();
        INT64 n   = checkpoints.get_size();

        bool   found_uid = false;
        UINT64 uid       = uid_ctr - 1;

        if(!fast_forward_count) {
          while(n > 0) {
            if(checkpoints[idx].uid == uid) {
              found_uid                                 = true;
              checkpoints[idx].unretireable_instruction = true;
              // it never reaches IPOINT_AFTER: execution resumes at next_eip with this context
              if (checkpoints[idx].ctxt_kind == CTXT_NONE) {
                PIN_SaveContext(ctxt, checkpoints[idx].ctxt_buf());
                checkpoints[idx].ctxt_kind = CTXT_POST;
              }
              break;
            }

            idx++;
            n--;
          }
          ASSERTM(0, found_uid, "Checkpoint %" PRIu64 " not found. \n", uid);
        }

        DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                  "signalhandler return false\n");
        return false;
      } else if(sig == SIGILL) {
        DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                  "Fail to detect ILLOP at %" PRIx64 "\n", curr_eip);
        pending_syscall = true;  // Treat illegal ops as syscalls (fetch barrier
                                 // behavior)
        pending_exception = true;

        seen_rightpath_exc_mode = false;
        return excp_main_loop(sig);

        ASSERTM(0, false,
                "Reached end of wrong excp after retiring all instructions\n");

        return true;  // Throw the exception to PIN process to terminate it
      } else {
        return true;  // Throw the exception to PIN process to terminate it
      }
    } else {  // On Right Path
      if(sig == SIGFPE || sig == SIGSEGV || sig == SIGILL) {
        // The mailbox op is currently the offending op, it needs to be treated
        // as syscall
        // The main loop should upgrade the mailbox op to be buffered for
        // sending to scarab
        pending_syscall = true;  // Treat illegal ops as syscalls (fetch barrier
                                 // behavior)
        pending_exception = true;

        saved_excp_eip      = curr_eip;
        saved_excp_next_eip = next_eip;
        DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                  "Found rightpath excp at %" PRIx64 "\n", curr_eip);

        // Before starting the handler, wait for scarab to retire all ops.
        // If it turns out scarab wait to redirect/recover, then this is
        // actually on the wrong path!

        return excp_main_loop(sig);

        ASSERTM(0, false,
                "Reached end of rightpath excp without retiring all "
                "instructions\n");

        return true;

      } else {
        ASSERTM(0, false, "Unhandled rightpath exception\n");
        return true;  // Throw the exception to PIN process to terminate it
      }
    }
  }

  // Handles the case when fast forward for recover cause an excption
  if(excp_ff && on_wrongpath) {
    PIN_SetContextRegval(ctxt, REG_INST_PTR, (const UINT8*)(&next_eip));
    return false;
  } else {
    fprintf(stderr, "PIN: Found exception sig=%d on rightpath\n", sig);
    return true;
  }
}

bool excp_main_loop(int sig) {
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "excp main loop next_eip=%" PRIx64 "\n", (uint64_t)next_eip);

  bool buffer_ready                    = false;
  bool syscall_has_been_sent_to_scarab = false;
  bool have_consumed_op                = false;
  bool need_scarab_cmd                 = false;

  while(true) {
    Scarab_To_Pin_Msg cmd = {};
    cmd.type = FE_NULL;

    if(need_scarab_cmd) {
      cmd = get_scarab_cmd();
    }
    saved_cmd = cmd;

    if(cmd.type == FE_RECOVER_BEFORE || cmd.type == FE_RECOVER_AFTER) {
      seen_rightpath_exc_mode = false;
      excp_rewind_msg         = true;
      return false;
    } else if(cmd.type == FE_REDIRECT) {
      seen_rightpath_exc_mode = false;
      excp_rewind_msg         = true;
      return false;
    } else if(cmd.type == FE_RETIRE) {
      if(do_fe_retire(cmd)) {
        DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                  "term retire in exec\n");
        excp_rewind_msg   = false;
        pending_exception = false;
        pending_syscall   = false;
        fprintf(stderr, "PIN: Found exception sig=%d on rightpath\n", sig);
        seen_rightpath_exc_mode = true;
        return true;
      }
      // Once all instruction upto the excpeting instructions are retired, take
      // the exception
      if(cmd.inst_uid + 1 == uid_ctr && !on_wrongpath) {
        DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                  "execute rightpath exception handler\n");
        fprintf(stderr, "PIN: Found exception sig=%d on rightpath\n", sig);
        excp_rewind_msg         = false;
        pending_exception       = false;
        pending_syscall         = false;
        seen_rightpath_exc_mode = true;
        return true;
      }
    } else if(cmd.type == FE_FETCH_OP) {
      do_fe_fetch_op(syscall_has_been_sent_to_scarab);
    } else if(cmd.type == FE_NULL) {
      // If a syscall causes an exception, it has already been sent to scarab
      if(found_syscall)
        have_consumed_op = true;
      else
        do_fe_null(have_consumed_op);
    }
    // We always have a scarab command
    buffer_ready               = scarab_buffer_full() || pending_syscall;
    bool send_buffer_to_scarab = buffer_ready && pending_fetch_op &&
                                 have_consumed_op;
    if(send_buffer_to_scarab) {
      scarab_send_buffer();
      pending_fetch_op  = false;
      pending_exception = false;
      pending_syscall   = false;
    }

    if(have_consumed_op)
      need_scarab_cmd = true;
  }
}
