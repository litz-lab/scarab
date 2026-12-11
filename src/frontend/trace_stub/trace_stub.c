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
 * File         : frontend/trace_stub/trace_stub.c
 * Author       : Litz Lab
 * Date         : 12/2026
 * Description  : The trace frontend's interface for scarab inside the PIN tool, which is
 *                built without DynamoRIO (SCARAB_IN_PIN): every entry point is fatal.
 ***************************************************************************************/

#include "globals/global_defs.h"
#include "globals/utils.h"

#include "frontend/pt_memtrace/trace_fe.h"

#define NO_TRACE() FATAL_ERROR(0, "scarab inside PIN has no trace frontend (pt/memtrace)\n")

void off_path_generate_inst(uns proc_id, uint64_t inst_uid, uint64_t* off_path_addr, ctype_pin_inst* inst) {
  NO_TRACE();
}
Flag ext_trace_wp_vnop_block(uns proc_id, uns bp_id, Addr* start, Addr* scan) {
  NO_TRACE();
  return FALSE;
}
void ext_trace_wp_vnop_end(uns proc_id, uns bp_id, Addr end, Flag btb_hit) {
  NO_TRACE();
}
Flag ext_trace_wp_vnop_fetched(uns proc_id, uns bp_id, Addr pc) {
  NO_TRACE();
  return FALSE;
}
Flag buf_map_find(uns proc_id, Addr line_addr) {
  NO_TRACE();
  return FALSE;
}
Addr ext_trace_next_fetch_addr(uns proc_id) {
  NO_TRACE();
  return 0;
}
Flag ext_trace_can_fetch_op(uns proc_id, uns bp_id) {
  NO_TRACE();
  return FALSE;
}
void ext_trace_fetch_op(uns proc_id, uns bp_id, Op* op) {
  NO_TRACE();
}
void ext_trace_consume(uns proc_id, uns64 inst_uid) {
  NO_TRACE();
}
void ext_trace_redirect(uns proc_id, uns bp_id, uns64 inst_uid, Addr fetch_addr) {
  NO_TRACE();
}
void ext_trace_recover(uns proc_id, uns bp_id, uns64 inst_uid) {
  NO_TRACE();
}
void ext_trace_retire(uns proc_id, uns64 inst_uid) {
  NO_TRACE();
}
void ext_trace_init(void) {
  NO_TRACE();
}
void ext_trace_done(void) {
  NO_TRACE();
}
void ext_trace_extract_basic_block_vectors(void) {
  NO_TRACE();
}
