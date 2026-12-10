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

/***************************************************************************************
* File         : op_pool.c
* Author       : HPS Research Group
* Date         : 1/28/1998
* Description  : This file contains functions for maintaining a pool of active
Ops, thus eliminating dynamic allocation all over the place.  Basically, it
allocates them once and then hands out pointers every time 'alloc_op' is called.
***************************************************************************************/

#include "op_pool.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "debug/debug.param.h"
#include "debug/debug_macros.h"
#include "debug/pipeview.h"

#include "bp/bp.param.h"
#include "core.param.h"
#include "general.param.h"

#include "bp/bp.h"
#include "frontend/frontend_intf.h"
#include "frontend/pin_trace_fe.h"

#include "dyn_inst.h"
#include "map.h"
#include "model.h"
#include "op_info.h"
#include "sim.h"

/**************************************************************************************/
/* Macros */

#define DEBUG(proc_id, args...) _DEBUG(proc_id, DEBUG_OP_POOL, ##args)
#define DEBUGU(proc_id, args...) _DEBUGU(proc_id, DEBUG_OP_POOL, ##args)

// TODO: it should be increased to 512 to use more than 50,000 FDIP lookahead buffer entries
#define OP_POOL_ENTRIES_INC 128 /* default 128 */

/**************************************************************************************/
/* Global variables */

uns op_pool_entries = 0;
uns op_pool_active_ops = 0;
static uns op_pool_held_ops = 0;  // active ops held outside the pipeline
static Op* op_pool_free_head;

Op invalid_op;

/* Prediction/recovery state: a pooled instance, cleared on hand-out, for an op that can resteer; every other op
   points at op_pred_zero, which nothing may write. */
static Op_Pred_State op_pred_zero;
static Op_Pred_State* op_pred_free_list = NULL;

void op_pred_attach(Op* op) {
  if (!op_needs_pred_state(op)) {
#ifndef NO_DEBUG
    static const Op_Pred_State all_zero;
    ASSERTM(op->proc_id, !memcmp(&op_pred_zero, &all_zero, sizeof(all_zero)),
            "op_pred_zero was written through: an op without prediction state stored into it\n");
#endif
    op->pred = &op_pred_zero;
    return;
  }
  Op_Pred_State* st = op_pred_free_list;
  if (st) {
    op_pred_free_list = st->free_list_next;
    memset(st, 0, sizeof(*st));
  } else {
    st = (Op_Pred_State*)calloc(1, sizeof(*st));
  }
  op->pred = st;
}

/* Register ids of a uop with more registers than an Op holds inline: a pooled instance, all OP_REG_ID_INVALID. */
static Op_Reg_Ids* op_reg_ids_free_list = NULL;

void op_reg_ids_attach(Op* op) {
  if (op->uop->num_src_regs <= OP_INLINE_SRCS && op->uop->num_dest_regs <= OP_INLINE_DESTS)
    return;
  Op_Reg_Ids* ids = op_reg_ids_free_list;
  if (ids)
    op_reg_ids_free_list = ids->free_list_next;
  else
    ids = (Op_Reg_Ids*)malloc(sizeof(*ids));
  memset(ids, 0xFF, offsetof(Op_Reg_Ids, free_list_next));
  op->src_reg_id = ids->src;
  op->dst_reg_id = ids->dst;
  op->prev_dst_reg_id = ids->prev_dst;
}

static void op_reg_ids_release(Op* op) {
  if (op->src_reg_id == op->src_reg_id_inline)
    return;
  Op_Reg_Ids* ids = (Op_Reg_Ids*)((char*)op->src_reg_id - offsetof(Op_Reg_Ids, src));
  ids->free_list_next = op_reg_ids_free_list;
  op_reg_ids_free_list = ids;
}

static void op_pred_release(Op* op) {
  if (op->pred == &op_pred_zero)
    return;
  op->pred->free_list_next = op_pred_free_list;
  op_pred_free_list = op->pred;
  op->pred = &op_pred_zero;
}

/**************************************************************************************/
/* Prototypes */

static inline void expand_op_pool(void);

/**************************************************************************************/
/* init_op_pool: */

void init_op_pool() {
  DEBUGU(0, "Initializing op pool...\n");

  /* set up invalid op (for use as default value various places) */
  op_pool_init_op(&invalid_op);
  invalid_op.op_pool_valid = FALSE;
  invalid_op.pred = &op_pred_zero;
  invalid_op.op_num = 0;
  invalid_op.unique_num = 0;

  /* clear counters */
  reset_op_pool();

  /* allocate memory for op pool */
  expand_op_pool();
}

/**************************************************************************************/
/* reset_op_pool:  */

void reset_op_pool() {
  DEBUGU(0, "Resetting op pool...\n");
  op_pool_entries = 0;
  op_pool_active_ops = 0;
  op_pool_held_ops = 0;
}

/**************************************************************************************/
/* Dynamic_Inst pool: per-dynamic-macro grouping of uop ops, recycled through a simple free list
   (mirrors the op pool's reuse pattern). The instance is released when its eom uop is freed. */

static Dynamic_Inst* dyn_inst_free_list = NULL;

Dynamic_Inst* alloc_dyn_inst(void) {
  Dynamic_Inst* di = dyn_inst_free_list;
  if (di) {
    dyn_inst_free_list = di->free_list_next;
    memset(di, 0, sizeof(*di));
  } else {
    di = (Dynamic_Inst*)calloc(1, sizeof(Dynamic_Inst));
  }
  return di;
}

void dyn_inst_attach(Dynamic_Inst* di, Op* op) {
  ASSERT(op->proc_id, di && op->uop && op->uop->uop_seq_num < op->uop->num_uop);
  op->dyn_inst = di;
  di->uops[op->uop->uop_seq_num] = op;
}

void free_dyn_inst(Dynamic_Inst* di) {
  ASSERT(0, di);
  di->free_list_next = dyn_inst_free_list;
  dyn_inst_free_list = di;
}

/**************************************************************************************/
/* Per-op static part of fake ops and trace patches (see alloc_op_static_inst): recycled through a
   free list rather than malloc'd per op; the caller overwrites the whole struct. */

static ctype_pin_inst_static** op_static_free = NULL;  // stack of recycled structs
static uns op_static_free_count = 0;
static uns op_static_free_size = 0;

ctype_pin_inst_static* alloc_op_static_inst(void) {
  if (op_static_free_count)
    return op_static_free[--op_static_free_count];
  return (ctype_pin_inst_static*)malloc(sizeof(ctype_pin_inst_static));
}

void free_op_static_inst(ctype_pin_inst_static* st) {
  ASSERT(0, st);
  if (op_static_free_count == op_static_free_size) {
    op_static_free_size = op_static_free_size ? 2 * op_static_free_size : 1024;
    op_static_free = (ctype_pin_inst_static**)realloc(op_static_free, op_static_free_size * sizeof(*op_static_free));
  }
  op_static_free[op_static_free_count++] = st;
}

/* alloc_op:  returns a pointer to the next available op */

Op* alloc_op(uns proc_id) {
  Op* new_op;

  if (op_pool_free_head == NULL) {
    ASSERT(0, op_pool_active_ops == op_pool_entries);
    expand_op_pool();
  }

  new_op = op_pool_free_head;
  ASSERT(0, !new_op->op_pool_valid);
  new_op->op_pool_valid = TRUE;

  op_pool_setup_op(proc_id, new_op);

  op_pool_active_ops++;
  DEBUG(0, "Allocating op  id:%u  op_pool_active_ops:%u  op_pool_entries:%d\n", new_op->op_pool_id, op_pool_active_ops,
        op_pool_entries);
  op_pool_free_head = new_op->op_pool_next;

  return new_op;
}

/**************************************************************************************/
/* free_op:  "frees" an op */

void free_op(Op* op) {
  ASSERT(0, op);
  ASSERT(0, op->op_pool_valid);
  ASSERT(0, !op->marked);

  if (PIPEVIEW)
    pipeview_print_op(op);

  op->op_pool_valid = FALSE;
  op_pool_active_ops--;
  ASSERTM(0, op_pool_active_ops >= 0, "op_pool_active_ops:%u\n", op_pool_active_ops);
  DEBUG(0, "Freed op  id:%u  op_pool_active_ops: %u\n", op->op_pool_id, op_pool_active_ops);

  if (op->inst && op->uop->mem_type == MEM_ST)
    map_dep_remove_store(op);

  if (op->inst && (op->inst->fake_inst || op->inst->is_trace_patch)) {
    // fake ops and trace patches get their own static part; their Static_Op_Info is shared
    free_op_static_inst((ctype_pin_inst_static*)op->inst);
    op->inst = NULL;
    op->uop = NULL;
  }

  // The macro's dynamic instance is shared by all its uops; release it once, when its eom (the last
  // uop to be freed, since uops retire/free in order) goes. Other uops just drop their pointer.
  if (op->dyn_inst) {
    if (op->eom)
      free_dyn_inst(op->dyn_inst);
    op->dyn_inst = NULL;
  }

  op_sources_free(op);
  op_pred_release(op);
  op_reg_ids_release(op);

  op->op_pool_next = op_pool_free_head;
  op_pool_free_head = op;
  map_wakeup_list_free(op);
}

/**************************************************************************************/
/* op_pool_init_op: this function is called only once per op
   struct---when it is first allocated.  Intialization put in here
   should be for things that never change. */

void op_pool_init_op(Op* op) {
  op->reg_vals = OP_REG_VALUES ? (Op_Reg_Vals*)malloc(sizeof(Op_Reg_Vals)) : NULL;
}

/**************************************************************************************/
/* op_pool_init_op: this function is called every time an op is
   taken from the pool to be used */

void op_pool_setup_op(uns proc_id, Op* op) {
  /* only initialize here what is independent of the engine (the
     rest should be in the fetch stage) */
  size_t clear_off = offsetof(Op, proc_id);
  memset((char*)op + clear_off, 0, sizeof(*op) - clear_off);
  op->op_num = op_count[proc_id];
  op->unique_num = unique_count++;
  op->unique_num_per_proc = unique_count_per_core[proc_id]++;
  op->proc_id = proc_id;
  op->state = OS_FETCHED;
  op->fu_num = -1;
  /* reset the per-op cycle counters to their sentinels (op_set_<name>_cycle
   * asserts against OP_CYCLE_UNSET; rdy_cycle is the accumulator and starts at base: every
   * reader compares it with a cycle no earlier than base, so base acts like the old 1). */
  op->cycles.base = cycle_count;
  op->cycles.fetch_cycle = OP_CYCLE_UNSET;
  op->cycles.bp_cycle = OP_CYCLE_UNSET;
  op->cycles.dispatch_cycle = OP_CYCLE_UNSET;
  op->cycles.map_cycle = OP_CYCLE_UNSET;
  op->cycles.rdy_cycle = 0;
  op->cycles.sched_cycle = OP_CYCLE_UNSET;
  op->cycles.exec_cycle = OP_CYCLE_UNSET;
  op->cycles.dcache_cycle = OP_CYCLE_UNSET;
  op->cycles.done_cycle = OP_CYCLE_UNSET;
  op->cycles.retire_cycle = OP_CYCLE_UNSET;
  op->cycles.replay_cycle = OP_CYCLE_UNSET;
  op->cycles.pred_cycle = OP_CYCLE_UNSET;
  op->cycles.precommit_cycle = OP_CYCLE_UNSET;
  op->cycles.decode_cycle = OP_CYCLE_UNSET;
  op->cycles.wake_cycle = OP_CYCLE_UNSET;

  /* pipelined scheduler fields */
  op->chkpt_num = MAX_CTR;
  op->node_id = MAX_CTR;
  op->queue_id = MAX_UNS16;
  op->queue_entry_id = MAX_UNS16;

  op->bp_pred_info = NULL;
  op->pred = &op_pred_zero;  // until op_pred_attach, once the op's uop is known
  op->btb_pred_info = NULL;

  op->src_reg_id = op->src_reg_id_inline;
  op->dst_reg_id = op->dst_reg_id_inline;
  op->prev_dst_reg_id = op->prev_dst_reg_id_inline;
  memset(op->src_reg_id_inline, 0xFF, sizeof(op->src_reg_id_inline));
  memset(op->dst_reg_id_inline, 0xFF, sizeof(op->dst_reg_id_inline));
  memset(op->prev_dst_reg_id_inline, 0xFF, sizeof(op->prev_dst_reg_id_inline));
}

/**************************************************************************************/
/* op_pool_hold: exempts ops held outside the pipeline from the leak check */

void op_pool_hold(uns num_ops) {
  op_pool_held_ops += num_ops;
}

/**************************************************************************************/
/* op_pool_release: ends the leak-check exemption for ops entering the pipeline */

void op_pool_release(uns num_ops) {
  ASSERT(0, op_pool_held_ops >= num_ops);
  op_pool_held_ops -= num_ops;
}

/**************************************************************************************/
/* expand_op_pool: */

static inline void expand_op_pool() {
  Op* new_pool = (Op*)calloc(OP_POOL_ENTRIES_INC, sizeof(Op));
  uns ii;

  DEBUGU(0, "Expanding op pool to size %d\n", op_pool_entries + OP_POOL_ENTRIES_INC);
  for (ii = 0; ii < OP_POOL_ENTRIES_INC - 1; ii++) {
    new_pool[ii].op_pool_valid = FALSE;
    new_pool[ii].op_pool_next = &new_pool[ii + 1];
    new_pool[ii].op_pool_id = op_pool_entries++;
    op_pool_init_op(&new_pool[ii]);
  }
  new_pool[ii].op_pool_valid = FALSE;
  new_pool[ii].op_pool_next = op_pool_free_head;
  new_pool[ii].op_pool_id = op_pool_entries++;
  op_pool_init_op(&new_pool[ii]);

  op_pool_free_head = &new_pool[0];
  // leak check (held ops are not leaked)
  ASSERT(0, op_pool_entries <= OP_POOL_ENTRIES_INC * 128 + op_pool_held_ops);
}
