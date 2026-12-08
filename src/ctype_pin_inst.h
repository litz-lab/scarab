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
 * File         : ctype_pin_inst.h
 * Author       : HPS Research Group
 * Date         : 11/10/2006
 * Description  :
 ***************************************************************************************/

#ifndef CTYPE_PIN_INST_H_SEEN
#define CTYPE_PIN_INST_H_SEEN

#include <inttypes.h>

#include "table_info.h"

/**************************************************************************************/
// Defines

#define REG_INVALID_VAL 0xFFFFFFFFFFFFFFFFUL
#define MAX_SRCS 24  // up to 16 for a gather instruction
#define MAX_DESTS 8
#define MAX_SRC_REGS_NUM 8
#define MAX_DST_REGS_NUM 8
#define MAX_MEM_ADDR_REGS_NUM 2
#define MAX_LD_NUM 8
#define MAX_ST_NUM 8
#define DUMMY_NOP_SIZE 3

enum reg_table_type {
  REG_TABLE_TYPE_ARCHITECTURAL,
  REG_TABLE_TYPE_PHYSICAL,
  REG_TABLE_TYPE_VIRTUAL,
  REG_TABLE_TYPE_NUM,
};

/**************************************************************************************/

typedef enum Reg_Type_enum {
  INT_REG,
  FP_REG,
  SPEC_REG,
  EXTRA_REG,
  NUM_REG_MAPS,
} Reg_Type;

typedef uint8_t compressed_reg_t;
typedef struct Pin_Reg_Val_struct {
  uint16_t id;
  uint64_t val;
  uint8_t size;
} Pin_Reg_Val;

enum MemHint {
  NONE,
  NT,  // non-temporal
  T0,
  T1,
  T2,
  W,
  WT1,
  EXCLUSIVE,
  RESERVED
};

typedef enum Wrongpath_Nop_Mode_Reason_enum {
  WPNM_NOT_IN_WPNM,
  WPNM_REASON_REDIRECT_TO_NOT_INSTRUMENTED,
  WPNM_REASON_RETURN_TO_NOT_INSTRUMENTED,
  WPNM_REASON_NONRET_CF_TO_NOT_INSTRUMENTED,
  WPNM_REASON_NOT_TAKEN_TO_NOT_INSTRUMENTED,
  WPNM_REASON_WRONG_PATH_STORE_TO_NEW_REGION,
  WPNM_REASON_WRONG_PATH_UNMAPPED,     // target not on a mapped executable page
  WPNM_REASON_WRONG_PATH_UNDECODABLE,  // target bytes do not decode (for the host's ISA)
  WPNM_REASON_WRONG_PATH_UNSUPPORTED,  // far transfer, IRET, system/interrupt/IO, or no scarab op type
  WPNM_FAKE_NOP,
  WPNM_FAKE_JMP,
  WPNM_NUM_REASONS
} Wrongpath_Nop_Mode_Reason;

// Everything decoding determines about an instruction. Trace frontends cache it per PC
// (frontend/decode_cache.h) and copy it into each instance.
typedef struct ctype_pin_inst_static_struct {
  uint64_t instruction_addr;  // 8 bytes
  uint8_t size;               // 5 bits
  uint64_t inst_binary_msb;   // x86 instr are 1-15 bytes. Store first 8B and last 8B.
  uint64_t inst_binary_lsb;
  uint8_t op_type;        // 6 bits
  uint8_t cf_type;        // 4 bits
  uint8_t is_fp;          // 1 bit
  uint16_t true_op_type;  // 1600 entires, 11-bits (round up to 16 bits)

  uint8_t num_src_regs;
  uint8_t num_dst_regs;
  uint8_t num_ld1_addr_regs;
  uint8_t num_ld2_addr_regs;
  uint8_t num_st_addr_regs;

  compressed_reg_t src_regs[MAX_SRC_REGS_NUM];
  compressed_reg_t dst_regs[MAX_DST_REGS_NUM];
  compressed_reg_t ld1_addr_regs[MAX_MEM_ADDR_REGS_NUM];
  compressed_reg_t ld2_addr_regs[MAX_MEM_ADDR_REGS_NUM];
  compressed_reg_t st_addr_regs[MAX_MEM_ADDR_REGS_NUM];

  // Number of data parallel operations in the instruction. For non-SIMD instructions, this is 1.
  uint8_t num_simd_lanes;
  // Operand width of each SIMD lane. For non-SIMD instructions, this is still set.
  uint8_t lane_width_bytes;

  uint8_t num_ld;
  uint8_t num_st;
  uint8_t ld_size;
  uint8_t st_size;

  uint8_t has_immediate;  // 1 bit

  uint64_t branch_target;  // static target; indirect branches overwrite it per instance
  uint8_t is_string : 1;
  uint8_t is_call : 1;
  uint8_t is_move : 1;
  uint8_t is_prefetch : 1;
  uint8_t has_push : 1;
  uint8_t has_pop : 1;
  uint8_t is_ifetch_barrier : 1;
  uint8_t is_lock : 1;
  uint8_t is_repeat : 1;
  uint8_t is_simd : 1;
  uint8_t is_gather_scatter : 1;
  uint8_t is_sentinel : 1;
  uint8_t fake_inst : 1;
  // used to flag scarab marker roi begin
  uint8_t scarab_marker_roi_begin : 1;
  // used to flag scarab marker roi begin
  uint8_t scarab_marker_roi_end : 1;
  // set by MEMTRACE frontend on synthetic gap-patch-jmp / ctx-switch-barrier records to
  // exclude them from trace_fe.cc's wrong-path replay
  uint8_t is_trace_patch : 1;

  Wrongpath_Nop_Mode_Reason fake_inst_reason;

  char pin_iclass[16];
} __attribute__((packed)) ctype_pin_inst_static;

typedef struct ctype_pin_inst_struct {
  ctype_pin_inst_static st;

  /* dynamic information: different for each instance */

  uint64_t inst_uid;  // unique ID produced by the frontend
  struct DecodedInst* decoded;  // the instance's decode-cache entry (frontend/decode_cache.h), NULL if none

  Pin_Reg_Val srcs[MAX_SRCS];
  Pin_Reg_Val dests[MAX_DESTS];
  uint64_t ld_vaddr[MAX_LD_NUM];
  uint64_t st_vaddr[MAX_ST_NUM];
  uint64_t ld_data[MAX_LD_NUM];  // loaded value (scalar <=8B, captured at IPOINT_BEFORE; 0 for wider)

  uint64_t instruction_next_addr;  // the original trace does not have this information
  uint8_t actually_taken : 1;
  uint8_t exit : 1;
  // for pin executable, these are zero initialized (calloc);
  // for MEMTRACE, the values are set by InstInfo in fill_in_dynamic_info,
  // whose initial values are set in processInst.
  // used by MEMTRACE frontend to flag the last inst from the trace
  uint8_t last_inst_from_trace : 1;
  // used by MEMTRACE frontend to distinguish fetched/non-fetched inst
  uint8_t fetched_instruction : 1;
} __attribute__((packed)) ctype_pin_inst;

typedef ctype_pin_inst compressed_op;

static inline void init_ctype_pin_inst(ctype_pin_inst* inst) {
  memset(inst, 0, sizeof(ctype_pin_inst));
  inst->fetched_instruction = 1;
}

// Zero an instance's dynamic part for its st: the arrays only up to st's operand counts, all uop generation reads.
static inline void clear_ctype_pin_inst_dynamic(ctype_pin_inst* inst) {
  inst->inst_uid = 0;
  inst->decoded = NULL;
  for (uint8_t i = 0; i < inst->st.num_src_regs; i++)
    inst->srcs[i].id = inst->srcs[i].val = inst->srcs[i].size = 0;
  for (uint8_t i = 0; i < inst->st.num_dst_regs; i++)
    inst->dests[i].id = inst->dests[i].val = inst->dests[i].size = 0;
  for (uint8_t i = 0; i < inst->st.num_ld; i++)
    inst->ld_vaddr[i] = inst->ld_data[i] = 0;
  for (uint8_t i = 0; i < inst->st.num_st; i++)
    inst->st_vaddr[i] = 0;
  inst->instruction_next_addr = 0;
  inst->actually_taken = inst->exit = inst->last_inst_from_trace = inst->fetched_instruction = 0;
}

static inline ctype_pin_inst create_sentinel() {
  printf("CREATE SENTINEL\n");
  ctype_pin_inst inst;
  init_ctype_pin_inst(&inst);
  inst.st.op_type = OP_INV;
  inst.st.is_sentinel = 1;
  strcpy(inst.st.pin_iclass, "SENTINEL");
  return inst;
}

static inline ctype_pin_inst create_dummy_jump(uint64_t eip, uint64_t tgt, uint16_t true_op_type) {
  ctype_pin_inst inst;
  init_ctype_pin_inst(&inst);
  inst.st.instruction_addr = eip;
  inst.st.size = 5;
  inst.st.op_type = OP_IADD;
  inst.st.cf_type = CF_BR;
  inst.st.num_simd_lanes = 1;
  inst.st.lane_width_bytes = 8;
  inst.st.branch_target = tgt;
  inst.actually_taken = 1;
  inst.st.true_op_type = true_op_type;
  inst.st.fake_inst = 1;
  inst.st.fake_inst_reason = WPNM_FAKE_JMP;
  strcpy(inst.st.pin_iclass, "JMP");
  return inst;
}

static inline ctype_pin_inst create_dummy_nop(uint64_t eip, Wrongpath_Nop_Mode_Reason reason, uint8_t size) {
  ctype_pin_inst inst;
  init_ctype_pin_inst(&inst);
  inst.st.instruction_addr = eip;
  inst.instruction_next_addr = eip + size;
  inst.st.size = size;
  inst.st.op_type = OP_NOP;
  strcpy(inst.st.pin_iclass, "DUMMY_NOP");
  inst.st.fake_inst = 1;
  inst.st.fake_inst_reason = reason;
  return inst;
}

#endif
