/*
 * Copyright 2026 University of California Santa Cruz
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
 * File         : warm_inst.h
 * Author       : Litz Lab
 * Date         : 12/2026
 * Description  : An on-path instruction that functional warmup consumes without ops
 ***************************************************************************************/

#ifndef __WARM_INST_H__
#define __WARM_INST_H__

#include "globals/global_types.h"

#include "static_inst_info.h"
#include "table_info.h"

/* What the model's warmup reads from an instruction with no control-flow uop: its
   address and, uop by uop, the memory access each uop's op would make. */
typedef struct Warm_Inst_struct {
  uns proc_id;
  Addr ia;                   // as op->inst->instruction_addr
  uns64 inst_uid;            // for frontend_retire
  Flag fetched_instruction;  // as op->fetched_instruction (FALSE for a repeated REP iteration)
  Flag exit;                 // as the last uop's op->exit
  uns num_uop;
  struct {
    Mem_Type mem_type;
    Addr va;  // as op->oracle_info.va
  } uops[STATIC_INST_MAX_UOPS];
} Warm_Inst;

#endif /* #ifndef __WARM_INST_H__ */
