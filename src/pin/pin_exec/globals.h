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

#ifndef PIN_EXEC_GLOBALS_H__
#define PIN_EXEC_GLOBALS_H__

#include <iostream>
#include <unordered_map>

#undef UNUSED
#undef WARNING

#include "pin.H"

#undef UNUSED
#undef WARNING

#include "../pin_lib/message_queue_interface_lib.h"
#include "read_mem_map.h"
#include "utils.h"

// Global Variables
extern std::ostream* out;

const int checkpoints_init_capacity = 512;
extern CirBuf<ProcState, checkpoints_init_capacity> checkpoints;

extern UINT64 uid_ctr;
extern UINT64 dbg_print_start_uid;
extern UINT64 dbg_print_end_uid;
extern UINT64 heartbeat;

extern CONTEXT last_ctxt;
extern ADDRINT next_eip;

extern Client* scarab;
extern bool                      op_mailbox_full;

// PIN's next batch of ops for scarab, the op staged until the next instruction gives its next address
// (op_mailbox_full), and the op the decoder builds. In PIN, all are slots of op_ring: the staged op at tail and
// the built one after it, so staging it after pushing the previous one copies nothing.
// measurement-only (m-stack): 0 send_ops, 1 empty sends, 2 max batch, 3 stage copies, 4 stage in place, 5 push copies,
// 6 push in place, 7 pin_decoder_decoded calls, 8 non-null, 9 static runnable checks, 10 static runnable, 11 runtime
// reason calls, 12 runtime memo hits, 13 runnable size, 14 blocked_cf calls
extern uint64_t ms_ctr[16];
struct Pin_Op_Buffer {
#ifdef SCARAB_IN_PIN
  compressed_op& staged() { return op_ring.at(op_ring.tail); }
  compressed_op& build_slot() {
    ASSERTX(op_ring.tail + 1 - op_ring.head < Op_Ring::SIZE);
    return op_ring.at(op_ring.tail + 1);
  }
  void push_back(const compressed_op& op) {
    ASSERTX(op_ring.tail - op_ring.head < Op_Ring::SIZE - 1);
    compressed_op& slot = op_ring.at(op_ring.tail++);
    ms_ctr[&op != &slot ? 5 : 6]++;
    if (&op != &slot) {  // else the staged op, already in place
      ASSERTX(!op_mailbox_full);
      slot = op;
    }
  }
  compressed_op& back() { return op_ring.at(op_ring.tail - 1); }
  size_t size() const { return op_ring.tail - op_ring.published; }
  void clear() { op_ring.tail = op_ring.published; }
#else
  ScarabOpBuffer_type ops;
  compressed_op mailbox, build;
  compressed_op& staged() { return mailbox; }
  compressed_op& build_slot() { return build; }
  void push_back(const compressed_op& op) { ops.push_back(op); }
  compressed_op& back() { return ops.back(); }
  size_t size() const { return ops.size(); }
  void clear() { ops.clear(); }
#endif
  void stage(const compressed_op& op) {
    ms_ctr[&op != &staged() ? 3 : 4]++;
    if (&op != &staged())
      staged() = op;
  }
  bool empty() const { return !size(); }
};
extern Pin_Op_Buffer scarab_op_buffer;
extern bool                      pending_fetch_op;
extern bool                      pending_syscall;
extern bool                      pending_exception;
extern ADDRINT                   pending_magic_inst;
extern bool                      on_wrongpath;
extern bool                      on_wrongpath_nop_mode;
extern Wrongpath_Nop_Mode_Reason wrongpath_nop_mode_reason;
extern bool                      generate_dummy_nops;
extern bool                      wpnm_skip_ckp;
extern bool                      entered_wpnm;
extern bool                      exit_syscall_found;
extern bool                      buffer_sentinel;
extern bool                      started;

extern pageTableStruct* page_table;
// Why the wrong path cannot run the instruction at addr (WPNM_NOT_IN_WPNM: it can); counted per reason.
Wrongpath_Nop_Mode_Reason wrongpath_block(ADDRINT addr);
bool wrongpath_runnable(ADDRINT addr);
void app_image_load(IMG img, void*);
void app_image_unload(IMG img, void*);
void clear_blocked_cf();
extern UINT64 wrongpath_blocks[WPNM_NUM_REASONS];
// A wrong-path access the app could not make, or a store to a region the right path has not written (it may be
// PIN's), goes to a scratch page (reads see zeros) instead of faulting.
ADDRINT wrongpath_mem_ea(ADDRINT ea, UINT32 size, BOOL write);
bool wrongpath_access_ok(ADDRINT ea, UINT32 size, BOOL write);
extern UINT64 wrongpath_resteers;

// Excpetion handling
extern bool              seen_rightpath_exc_mode;
extern ADDRINT           saved_excp_eip;
extern ADDRINT           saved_excp_next_eip;
extern Scarab_To_Pin_Msg saved_cmd;
extern bool              excp_rewind_msg;
// Lazy context capture: batches end at control-flow ops, and a redirect captures the live context
// (the redirected op's post-execution state) instead of every branch saving one.
extern bool lazy_ctxt;
extern bool redirect_pending;
extern Scarab_To_Pin_Msg pending_redirect;
// scarab asked for ops past an undecided control-flow op: capture its post-execution state before running on
extern bool capture_pending;
extern UINT64 capture_uid;
// the current instruction carries the capture/redirect If/Then (is_capture_site)
extern bool at_capture_site;
extern bool              found_syscall;
extern bool              excp_ff;

// TODO_b: this name could be better?
extern bool     fast_forward_to_pin_start;
extern uint64_t total_ff_count;
extern bool     hyper_ff;
extern int64_t  hyper_fast_forward_delta;
extern int64_t  hyper_fast_forward_count;
extern int64_t  orig_hyper_fast_forward_count;

// Commandline arguments
extern bool     heartbeat_enabled;
extern uint32_t max_buffer_size;
extern uint64_t start_rip;

extern ADDRINT prior_rep_eip;

#endif  // PIN_EXEC_GLOBALS_H__