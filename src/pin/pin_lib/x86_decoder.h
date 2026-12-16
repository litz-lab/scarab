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

#ifndef __X86_DECODER_H__
#define __X86_DECODER_H__

#include "assert.h"

#include "../../ctype_pin_inst.h"
#include "../../table_info.h"
#include "pin_api_to_xed.h"
#include "pin_scarab_common_lib.h"
#include "x87_stack_delta.h"

#include <ostream>
#include <unordered_map>

// What the tool keeps per PC for the whole run
struct Pc_Info {
  ctype_pin_inst_static st;
  ADDRINT next_addr;            // the fall-through
  bool executed;                // st holds absolute x87 registers (create_compressed_op)
  struct DecodedInst* decoded;  // scarab's decode-cache entry, in PIN only
};

// Global static instructions map
typedef std::unordered_map<ADDRINT, Pc_Info*> inst_info_map;
typedef inst_info_map::iterator inst_info_map_p;

/**************************** Public Functions ********************************/

void init_reg_compress_map();
void init_pin_opcode_convert();
void init_x86_decoder(std::ostream* err_ostream);
void pack_inst_binary(const uint8_t* bytes, uint8_t size, uint64_t* lsb, uint64_t* msb);
void set_inst_binary(ctype_pin_inst_static* info, const uint8_t* bytes);
void fill_in_basic_info(ctype_pin_inst_static* info, const xed_decoded_inst_t* ins);
uint32_t add_dependency_info(ctype_pin_inst_static* info, const xed_decoded_inst_t* ins);
void fill_in_simd_info(ctype_pin_inst_static* info, const xed_decoded_inst_t* ins, uint32_t max_op_width);
void apply_x87_bug_workaround(ctype_pin_inst_static* info, const xed_decoded_inst_t* ins);
void fill_in_cf_info(ctype_pin_inst_static* info, const xed_decoded_inst_t* ins);

void print_err_if_invalid(ctype_pin_inst_static* info, const xed_decoded_inst_t* ins);

uint8_t is_ifetch_barrier(const xed_decoded_inst_t* ins);

enum Reg_Array_Id {
  SRC_REGS,
  DST_REGS,
  LD1_ADDR_REGS,
  LD2_ADDR_REGS,
  ST_ADDR_REGS,
  NUM_REG_ARRAYS
};
void add_reg(ctype_pin_inst_static* info, Reg_Array_Id id, uint8_t reg, uint8_t size = 0);

struct iclass_to_scarab {
  int opcode;
  int lane_width_bytes;
  int num_simd_lanes;
  MemHint mem_hint;
};

iclass_to_scarab iclass_to_scarab(xed_iclass_enum_t iclass);

#endif  //__X86_DECODER_H__
