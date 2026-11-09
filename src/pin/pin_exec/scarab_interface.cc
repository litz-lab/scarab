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

#include "scarab_interface.h"

Scarab_To_Pin_Msg get_scarab_cmd() {
  Scarab_To_Pin_Msg cmd = {};

  while(true) {
    DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
              "START: Receiving from Scarab\n");
    cmd = scarab->receive<Scarab_To_Pin_Msg>();
    DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
              "END: %d Received from Scarab\n", cmd.type);
    if(cmd.type != FE_READ_MEM)
      return cmd;

    // A memory read for Scarab (the IMP prefetcher reading a future index
    // value): the app's memory as of Pin's current execution point. Answered
    // here so it never becomes a saved/replayed command.
    uint64_t value = 0;
    size_t   size  = cmd.inst_uid > sizeof(value) ? sizeof(value) : cmd.inst_uid;
    if(PIN_SafeCopy(&value, (void*)cmd.inst_addr, size) != size)
      value = 0;
    scarab->send(Message<uint64_t>(value));
  }
}

void insert_scarab_op_in_buffer(compressed_op& cop) {
  scarab_op_buffer.push_back(cop);
}

bool scarab_buffer_ends_at_cf() {
  return lazy_ctxt && !scarab_op_buffer.empty() &&
         (scarab_op_buffer.back().st.cf_type != NOT_CF || scarab_op_buffer.back().st.is_repeat);
}

bool scarab_buffer_full() {
  if (scarab_buffer_ends_at_cf())
    return true;
  return scarab_op_buffer.size() > (max_buffer_size - 2);
  // Two spots are always reserved in the buffer just in case the
  // exit syscall and sentinel nullop are
  // the last two elements of a packet sent to Scarab.
}

void scarab_send_buffer() {
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "START: Sending message to Scarab.\n");
#ifdef SCARAB_IN_PIN
  in_pin::send_ops(scarab_op_buffer);
#else
  static Message<ScarabOpBuffer_type> message;  // reused: keeps its buffer across sends
  message = scarab_op_buffer;
  scarab->send(message);
#endif
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "END: Sending message to Scarab.\n");
  scarab_op_buffer.clear();
}

void scarab_clear_all_buffers() {
  scarab_op_buffer.clear();
  op_mailbox_full = false;
}
