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

#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <unordered_map>

#include "decoder.h"
#include "gather_scatter_addresses.h"
#include "x87_stack_delta.h"

#include "pin_scarab_common_lib.h"

// PIN >=3.3x moved the register-value union out of the core API (was PIN_REGISTER
// in types_vmapi) into this tool-utils header, renamed PINTOOL_REGISTER (same layout).
#include "regvalue_utils.h"

#define REG(x) SCARAB_REG_##x,
typedef enum Reg_Id_struct {
#include "isa/x86_regs.def"
  SCARAB_NUM_REGS
} Reg_Id;
#undef REG

using namespace std;

KNOB<BOOL> Knob_debug(KNOB_MODE_WRITEONCE, "pintool", "debug", "0",
                      "always add instructions to print map");
KNOB<BOOL> Knob_translate_x87_regs(
  KNOB_MODE_WRITEONCE, "pintool", "translate_x87_regs", "1",
  "translate Pin's relative x87 regs to Scarab's absolute regs");

// the most recently filled instruction
static ctype_pin_inst* filled_inst_info;
static ctype_pin_inst  tmp_inst_info;


/************************** Data Type Definitions *****************************/

// Globals used for communication between analysis functions
uint32_t       glb_opcode, glb_actually_taken;
deque<ADDRINT> glb_ld_vaddrs, glb_st_vaddrs;
deque<uint64_t> glb_ld_data;  // loaded value per load, captured at IPOINT_BEFORE (kept aligned with glb_ld_vaddrs)
deque<Pin_Reg_Val> glb_src_vector_vals, glb_dst_vector_vals;

std::ostream*                                    glb_err_ostream;
bool                                             glb_translate_x87_regs;
std::set<std::string>                            unknown_opcodes;
inst_info_map                                    inst_info_storage;
static std::map<xed_reg_enum_t, LEVEL_BASE::REG> reg_xed_to_pin_map;
extern scatter_info_map                          scatter_info_storage;

extern uint8_t reg_compress_map[];
static std::map<uint8_t, LEVEL_BASE::REG> reg_scarab_to_pin_map;

static void init_reg_scarab_to_pin_map() {
  const xed_reg_enum_t gprs[] = {XED_REG_RAX, XED_REG_RBX, XED_REG_RCX, XED_REG_RDX, XED_REG_RBP, XED_REG_RSI,
                                 XED_REG_RDI, XED_REG_RSP, XED_REG_R8,  XED_REG_R9,  XED_REG_R10, XED_REG_R11,
                                 XED_REG_R12, XED_REG_R13, XED_REG_R14, XED_REG_R15};
  for (xed_reg_enum_t x : gprs)
    reg_scarab_to_pin_map[reg_compress_map[(int)x]] = reg_xed_to_pin_map[x];
}

/********************* Private Functions Prototypes ***************************/
ctype_pin_inst* get_inst_info_obj(const INS& ins);

void insert_analysis_functions(ctype_pin_inst* info, const INS& ins);
void print_err_if_invalid(ctype_pin_inst* info, const INS& ins);

void get_opcode(UINT32 opcode);
void get_gather_scatter_eas(bool is_gather, const CONTEXT* ctxt, PIN_MULTI_MEM_ACCESS_INFO* mem_access_info);
void get_ld_ea(ADDRINT addr, UINT32 size);
void get_ld_ea2(ADDRINT addr1, ADDRINT addr2, UINT32 size);
void get_st_ea(ADDRINT addr);
void get_branch_dir(bool taken);
void get_src_vector_vals(ADDRINT val, ADDRINT scarab_id, UINT32 size);
void get_dst_vector_vals(ADDRINT val, ADDRINT scarab_id, UINT32 size);
static inline bool is_arch_gpr(uint8_t reg_id);
static void insert_reg_val_call(const INS& ins, IPOINT ipoint, AFUNPTR fn, uint8_t scarab_id);
static const uns DEC_REG_SLOTS = 4;
static UINT32 add_reg_val_args(const INS& ins, IARGLIST args, uns* nargs, IPOINT ipoint, const uint8_t* regs,
                               uns num_regs, AFUNPTR per_reg_fn);
static void decoder_before_entry(ctype_pin_inst* info, ADDRINT iaddr, UINT32 flags, const ADDRINT* a);
static void decoder_after_entry(ctype_pin_inst* info, ADDRINT iaddr, UINT32 flags, const ADDRINT* a);
void fill_register_values(ctype_pin_inst* inst, bool is_dst, const deque<Pin_Reg_Val>& global_vals, int reg_count);
void create_compressed_op(ADDRINT iaddr, ctype_pin_inst* info);
void create_compressed_op_after(ADDRINT iaddr);

void update_gather_scatter_num_ld_or_st(const ADDRINT                   iaddr,
                                        const gather_scatter_info::type type,
                                        const uint      num_maskon_memops,
                                        ctype_pin_inst* info);

static void verify_mem_access_infos(
  const vector<PIN_MEM_ACCESS_INFO> computed_infos,
  const PIN_MULTI_MEM_ACCESS_INFO* infos_from_pin, bool base_reg_is_gr32);
std::vector<PIN_MEM_ACCESS_INFO> compute_mem_access_infos(
  const CONTEXT* ctxt, gather_scatter_info* info);
ADDRDELTA compute_base_reg_addr_contribution(const CONTEXT*       ctxt,
                                             gather_scatter_info* info);
ADDRDELTA compute_base_index_addr_contribution(const PINTOOL_REGISTER& vector_index_reg_val, const UINT32 lane_id,
                                               gather_scatter_info* info);
PIN_MEMOP_ENUM type_to_PIN_MEMOP_ENUM(gather_scatter_info* info);
bool extract_mask_on(const PINTOOL_REGISTER& mask_reg_val_buf, const UINT32 lane_id, gather_scatter_info* info);

/**************************** Public Functions ********************************/
void pin_decoder_init(bool translate_x87_regs, std::ostream* err_ostream) {
  init_x86_decoder(err_ostream);
  init_reg_xed_to_pin_map();
  init_reg_scarab_to_pin_map();
  init_x87_stack_delta();
  glb_translate_x87_regs = translate_x87_regs;
  if(err_ostream) {
    glb_err_ostream = err_ostream;
  } else {
    glb_err_ostream = &std::cout;
  }
}

void pin_decoder_insert_analysis_functions(const INS& ins) {
  insert_analysis_functions(pin_decoder_prepare(ins), ins);
}

ctype_pin_inst* pin_decoder_prepare(const INS& ins) {
  ctype_pin_inst*     info    = get_inst_info_obj(ins);
  xed_decoded_inst_t* xed_ins = INS_XedDec(ins);
  fill_in_basic_info(info, xed_ins);

  info->st.instruction_addr = INS_Address(ins);
  // Note: should be overwritten for a taken control flow instruction
  info->instruction_next_addr = INS_NextAddress(ins);
  if (INS_IsDirectControlFlow(ins)) {
    info->st.branch_target = INS_DirectControlFlowTargetAddress(ins);
  }

  if(INS_IsVgather(ins) || INS_IsVscatter(ins)) {
    xed_category_enum_t category           = XED_INS_Category(xed_ins);
    scatter_info_storage[INS_Address(ins)] = add_to_gather_scatter_info_storage(
      INS_Address(ins), INS_IsVgather(ins), INS_IsVscatter(ins), category);
  }
  uint32_t max_op_width = add_dependency_info(info, xed_ins);
  fill_in_simd_info(info, xed_ins, max_op_width);
  if(INS_IsVgather(ins) || INS_IsVscatter(ins)) {
    finalize_scatter_info(INS_Address(ins), info);
  }
  apply_x87_bug_workaround(info, xed_ins);
  fill_in_cf_info(info, xed_ins);
  print_err_if_invalid(info, xed_ins);
  return info;
}

ctype_pin_inst* pin_decoder_get_latest_inst() {
  return filled_inst_info;
}

void pin_decoder_print_unknown_opcodes() {
  for(const auto &opcode : unknown_opcodes) {
    (*glb_err_ostream) << opcode << std::endl;
  }
}

/*************************** Private Functions  *******************************/
static uint64_t m_calls, m_repeats, m_repeats_same;
static bool m_same_encoding(const ctype_pin_inst* info, const xed_decoded_inst_t* xed_ins) {
  const uint8_t size = XED_INS_Size(xed_ins);
  uint64_t lsb = 0, msb = 0;
  for (int ii = 0; ii < size; ii++) {
    if (ii < 8)
      lsb = (lsb << 8) + XED_INS_Byte(xed_ins, ii);
    msb = (msb << 8) + XED_INS_Byte(xed_ins, ii);
  }
  return info->st.size == size && info->st.inst_binary_lsb == lsb && info->st.inst_binary_msb == msb;
}

void pin_decoder_print_reuse_stats(std::ostream& o) {
  o << "DECODE_REUSE calls " << m_calls << " unique_pcs " << inst_info_storage.size() << " repeats " << m_repeats
    << " repeats_same_bytes " << m_repeats_same << " allocated " << m_calls << " bytes_allocated "
    << m_calls * sizeof(ctype_pin_inst) << " sizeof " << sizeof(ctype_pin_inst) << std::endl;
  FILE* f = fopen("/proc/self/status", "r");
  char line[256];
  while (f && fgets(line, sizeof(line), f))
    if (!strncmp(line, "VmHWM", 5) || !strncmp(line, "VmRSS", 5))
      o << "DECODE_REUSE " << line;
  if (f)
    fclose(f);
}

ctype_pin_inst* get_inst_info_obj(const INS& ins) {
  ctype_pin_inst* info = (ctype_pin_inst*)calloc(1, sizeof(ctype_pin_inst));
  init_ctype_pin_inst(info);
  inst_info_map_p lp   = inst_info_storage.find(INS_Address(ins));
  m_calls++;
  if(lp == inst_info_storage.end()) {
    inst_info_storage[INS_Address(ins)] = info;
  } else {
    m_repeats++;
    const bool same = m_same_encoding(lp->second, INS_XedDec(ins));
    m_repeats_same += same;
    static int printed;
    if (!same && printed < 40) {
      printed++;
      const xed_decoded_inst_t* x = INS_XedDec(ins);
      fprintf(stderr, "DECODE_MISMATCH pc=%lx old size %u lsb %016lx msb %016lx | new size %u bytes", (unsigned long)INS_Address(ins),
              (unsigned)lp->second->st.size, (unsigned long)lp->second->st.inst_binary_lsb,
              (unsigned long)lp->second->st.inst_binary_msb, (unsigned)XED_INS_Size(x));
      for (unsigned b = 0; b < XED_INS_Size(x); b++)
        fprintf(stderr, " %02x", XED_INS_Byte(x, b));
      fprintf(stderr, " | %s\n", INS_Disassemble(ins).c_str());
    }
    // TODO_b: should we free the existing ctype_pin_inst at
    // inst_info_storage[INS_Address(ins)]?
  }
  return info;
}

void insert_analysis_functions(ctype_pin_inst* info, const INS& ins) {
  uns nargs = 0;
  IARGLIST args = IARGLIST_Alloc();
  UINT32 flags = pin_decoder_add_before_args(ins, info, args, &nargs);
  INS_InsertCall(ins, IPOINT_BEFORE, merged_entry<decoder_before_entry>(nargs), IARG_PTR, info, IARG_INST_PTR,
                 IARG_UINT32, flags, IARG_IARGLIST, args, IARG_END);
  IARGLIST_Free(args);

  if (INS_IsValidForIpointAfter(ins)) {
    nargs = 0;
    args = IARGLIST_Alloc();
    flags = pin_decoder_add_after_args(ins, info, args, &nargs);
    INS_InsertCall(ins, IPOINT_AFTER, merged_entry<decoder_after_entry>(nargs), IARG_PTR, info, IARG_INST_PTR,
                   IARG_UINT32, flags, IARG_IARGLIST, args, IARG_END);
    IARGLIST_Free(args);
  }
}

// One BEFORE and one AFTER call per instruction: PIN's JIT cost grows with the number of analysis calls.
// Only the arguments this instruction needs, in order: ld_ea, ld_ea2, ld_size, st_ea, taken, GPR values.
UINT32 pin_decoder_add_before_args(const INS& ins, ctype_pin_inst* info, IARGLIST args, uns* nargs) {
  if (Knob_translate_x87_regs.Value())
    INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)get_opcode, IARG_UINT32, INS_Opcode(ins), IARG_END);

  const bool gather_scatter = INS_IsVgather(ins) || INS_IsVscatter(ins);
  if (gather_scatter)
    INS_InsertCall(ins, IPOINT_BEFORE, (AFUNPTR)get_gather_scatter_eas, IARG_BOOL, INS_IsVgather(ins),
                   IARG_CONST_CONTEXT, IARG_MULTI_MEMORYACCESS_EA, IARG_END);

  UINT32 flags = 0;
  if (!gather_scatter && INS_IsMemoryRead(ins)) {
    flags |= DEC_LD;
    IARGLIST_AddArguments(args, IARG_MEMORYREAD_EA, IARG_END);
    if (INS_HasMemoryRead2(ins)) {
      flags |= DEC_LD2;
      IARGLIST_AddArguments(args, IARG_MEMORYREAD2_EA, IARG_END);
      (*nargs)++;
    }
    IARGLIST_AddArguments(args, IARG_MEMORYREAD_SIZE, IARG_END);
    *nargs += 2;
  }
  if (!gather_scatter && INS_IsMemoryWrite(ins)) {
    flags |= DEC_ST;
    IARGLIST_AddArguments(args, IARG_MEMORYWRITE_EA, IARG_END);
    (*nargs)++;
  }
  if (info->st.cf_type) {
    flags |= DEC_CF;
    IARGLIST_AddArguments(args, IARG_BRANCH_TAKEN, IARG_END);
    (*nargs)++;
  }
  return flags | add_reg_val_args(ins, args, nargs, IPOINT_BEFORE, info->st.src_regs, info->st.num_src_regs,
                                  (AFUNPTR)get_src_vector_vals);
}

UINT32 pin_decoder_add_after_args(const INS& ins, ctype_pin_inst* info, IARGLIST args, uns* nargs) {
  return add_reg_val_args(ins, args, nargs, IPOINT_AFTER, info->st.dst_regs, info->st.num_dst_regs,
                          (AFUNPTR)get_dst_vector_vals);
}

bool pin_decoder_dsts_fit_slots(ADDRINT prev_addr) {
  const ctype_pin_inst* info = inst_info_storage.at(prev_addr);
  uns n = 0;
  for (uns i = 0; i < info->st.num_dst_regs; i++)
    n += is_arch_gpr(info->st.dst_regs[i]);
  return n <= DEC_REG_SLOTS && !Knob_translate_x87_regs.Value();
}

UINT32 pin_decoder_add_prev_dst_args(const INS& ins, ADDRINT prev_addr, IARGLIST args, uns* nargs) {
  const ctype_pin_inst* info = inst_info_storage.at(prev_addr);
  return add_reg_val_args(ins, args, nargs, IPOINT_BEFORE, info->st.dst_regs, info->st.num_dst_regs,
                          (AFUNPTR)get_dst_vector_vals);
}

void create_compressed_op_after(ADDRINT iaddr) {
  if (fast_forward_count)
    return;

  fill_register_values(filled_inst_info, true, glb_dst_vector_vals, filled_inst_info->st.num_dst_regs);
}

// int64_t heartbeat = 0;
void create_compressed_op(ADDRINT iaddr, ctype_pin_inst* info) {
  if(!fast_forward_count) {
    assert(inst_info_storage.count(iaddr) == 1);
    filled_inst_info = info;
    if(glb_translate_x87_regs) {
      // copy ctype_pin_inst to avoid clobbering it
      memcpy(&tmp_inst_info, filled_inst_info, sizeof(ctype_pin_inst));
      filled_inst_info = &tmp_inst_info;
      // translate registers (no need to translate agen, since they won't be
      // FP)
      for (int i = 0; i < filled_inst_info->st.num_src_regs; ++i) {
        filled_inst_info->st.src_regs[i] = absolute_reg(filled_inst_info->st.src_regs[i], glb_opcode, false);
      }
      for (int i = 0; i < filled_inst_info->st.num_dst_regs; ++i) {
        filled_inst_info->st.dst_regs[i] = absolute_reg(filled_inst_info->st.dst_regs[i], glb_opcode, true);
      }
      fill_register_values(filled_inst_info, false, glb_src_vector_vals, filled_inst_info->st.num_src_regs);
      // update x87 state
      update_x87_stack_state(glb_opcode);
    }

    uint num_lds = glb_ld_vaddrs.size();
    assert(num_lds <= MAX_LD_NUM);
    if (filled_inst_info->st.num_ld != num_lds) {
      update_gather_scatter_num_ld_or_st(iaddr, gather_scatter_info::GATHER,
                                         num_lds, filled_inst_info);
    }
    assert(filled_inst_info->st.num_ld == num_lds);
    assert(glb_ld_data.size() == glb_ld_vaddrs.size());
    for(uint ld = 0; ld < num_lds; ld++) {
      filled_inst_info->ld_vaddr[ld] = glb_ld_vaddrs[ld];
      filled_inst_info->ld_data[ld] = glb_ld_data[ld];
    }

    uint num_sts = glb_st_vaddrs.size();
    assert(num_sts <= MAX_ST_NUM);
    if (filled_inst_info->st.num_st != num_sts) {
      update_gather_scatter_num_ld_or_st(iaddr, gather_scatter_info::SCATTER,
                                         num_sts, filled_inst_info);
    }
    assert(filled_inst_info->st.num_st == num_sts);
    for(uint st = 0; st < num_sts; st++) {
      filled_inst_info->st_vaddr[st] = glb_st_vaddrs[st];
    }

    filled_inst_info->actually_taken = glb_actually_taken;
  }
  glb_opcode = 0;
  glb_dst_vector_vals.clear();
  glb_src_vector_vals.clear();
  glb_ld_vaddrs.clear();
  glb_ld_data.clear();
  glb_st_vaddrs.clear();
  glb_actually_taken = 0;

  // if (heartbeat % 100000000 == 0) {
  //  (*glb_err_ostream) << "Heartbeat: " << heartbeat << std::endl <<
  //  std::flush;
  //}
  // heartbeat += 1;
}

static uint64_t read_ld_data(ADDRINT addr, UINT32 size);

void get_gather_scatter_eas(bool is_gather, const CONTEXT* ctxt, PIN_MULTI_MEM_ACCESS_INFO* mem_access_info) {
  const vector<PIN_MEM_ACCESS_INFO> gather_scatter_mem_access_infos =
    get_gather_scatter_mem_access_infos_from_gather_scatter_info(
      ctxt, mem_access_info);
  UINT32 num_mem_accesses = gather_scatter_mem_access_infos.size();

  for(UINT32 i = 0; i < num_mem_accesses; i++) {
    ADDRINT        addr    = gather_scatter_mem_access_infos[i].memoryAddress;
    PIN_MEMOP_ENUM type    = gather_scatter_mem_access_infos[i].memopType;
    bool           mask_on = gather_scatter_mem_access_infos[i].maskOn;
    bool           is_load = (type == PIN_MEMOP_LOAD);

    ASSERTX(type == (is_gather ? PIN_MEMOP_LOAD : PIN_MEMOP_STORE));

    // TODO: get rid of the print
    // UINT32         size    =
    // gather_scatter_mem_access_infos[i].bytesAccessed;
    // (*glb_err_ostream) << (mask_on ? "(mask on) " : "(mask off)  ")
    //                    << (is_load ? "load" : "store") << " memop to "
    //                    << std::dec << size << "@" << StringFromAddrint(addr)
    //                    << std::endl;

    // only let Scarab know about it if the memop is not masked away
    if(mask_on) {
      if (is_load) {
        // Each gather element access is scalar-sized; capture it like a normal load
        // (read_ld_data zero-fills anything > 8 bytes).
        glb_ld_vaddrs.push_back(addr);
        glb_ld_data.push_back(read_ld_data(addr, gather_scatter_mem_access_infos[i].bytesAccessed));
      } else
        glb_st_vaddrs.push_back(addr);
    }
  }
}

void get_opcode(UINT32 opcode) {
  glb_opcode = opcode;
}

// Read the loaded value now (IPOINT_BEFORE), so read-modify-write loads observe the
// pre-store memory. Only scalar loads (<= 8 bytes) are captured; wider loads store 0.
static uint64_t read_ld_data(ADDRINT addr, UINT32 size) {
  uint64_t val = 0;
  if (size && size <= 8)
    PIN_SafeCopy(&val, (const void*)addr, size);
  return val;
}

void get_ld_ea(ADDRINT addr, UINT32 size) {
  glb_ld_vaddrs.push_back(addr);
  glb_ld_data.push_back(read_ld_data(addr, size));
}

void get_ld_ea2(ADDRINT addr1, ADDRINT addr2, UINT32 size) {
  glb_ld_vaddrs.push_back(addr1);
  glb_ld_vaddrs.push_back(addr2);
  glb_ld_data.push_back(read_ld_data(addr1, size));
  glb_ld_data.push_back(read_ld_data(addr2, size));
}

void get_st_ea(ADDRINT addr) {
  glb_st_vaddrs.push_back(addr);
}

void get_branch_dir(bool taken) {
  glb_actually_taken = taken;
}

// Adds up to DEC_REG_SLOTS GPR value args. An instruction with more GPR operands keeps one call per register
// (inserted here, before the merged call) and uses no slots.
static UINT32 add_reg_val_args(const INS& ins, IARGLIST args, uns* nargs, IPOINT ipoint, const uint8_t* regs,
                               uns num_regs, AFUNPTR per_reg_fn) {
  uns n = 0;
  for (uns i = 0; i < num_regs; i++)
    n += is_arch_gpr(regs[i]);
  UINT32 flags = 0;
  uns slot = 0;
  if (n <= DEC_REG_SLOTS) {
    for (uns i = 0; i < num_regs; i++) {
      if (!is_arch_gpr(regs[i]))
        continue;
      auto it = reg_scarab_to_pin_map.find(regs[i]);
      REG pin_reg = (it != reg_scarab_to_pin_map.end()) ? it->second : REG_INVALID_;
      if (REG_valid(pin_reg)) {
        IARGLIST_AddArguments(args, IARG_REG_VALUE, pin_reg, IARG_END);
        flags |= (UINT32)REG_Size(pin_reg) << (16 + 4 * slot);
      } else {
        IARGLIST_AddArguments(args, IARG_ADDRINT, (ADDRINT)0, IARG_END);
      }
      slot++;
    }
    flags |= slot << 8;
    *nargs += slot;
  } else {
    for (uns i = 0; i < num_regs; i++)
      insert_reg_val_call(ins, ipoint, per_reg_fn, regs[i]);
  }
  return flags;
}

// Pushes the slot values for the GPR operands, in operand order (fill_register_values consumes them).
static void push_reg_slots(deque<Pin_Reg_Val>& vals, const uint8_t* regs, uns num_regs, UINT32 flags,
                           const ADDRINT* slot_vals) {
  uns n = (flags >> 8) & 7, slot = 0;
  for (uns i = 0; i < num_regs && slot < n; i++) {
    if (!is_arch_gpr(regs[i]))
      continue;
    vals.push_back({(uint16_t)regs[i], (uint64_t)slot_vals[slot], (uint8_t)(((flags >> (16 + 4 * slot)) & 0xF) * 8)});
    slot++;
  }
}

// a: the arguments selected by flags, in instrumentation order. 32-bit args (ld_size, taken) arrive in
// ADDRINT slots, so only their low bits are read.
Dec_Vals pin_decoder_parse(UINT32 flags, const ADDRINT* a) {
  Dec_Vals v = {};
  if (flags & DEC_LD) {
    v.ld_ea = *a++;
    v.ld_ea2 = (flags & DEC_LD2) ? *a++ : 0;
    v.ld_size = (UINT32)*a++;
  }
  if (flags & DEC_ST)
    v.st_ea = *a++;
  if (flags & DEC_CF)
    v.taken = (UINT32)*a++ != 0;
  v.regs = a;
  v.end = a + ((flags >> 8) & 7);
  return v;
}

void pin_decoder_before(ctype_pin_inst* info, ADDRINT iaddr, UINT32 flags, const Dec_Vals& v) {
  if (!fast_forward_count) {
    if (flags & DEC_LD) {
      if (flags & DEC_LD2)
        get_ld_ea2(v.ld_ea, v.ld_ea2, v.ld_size);
      else
        get_ld_ea(v.ld_ea, v.ld_size);
    }
    if (flags & DEC_ST)
      get_st_ea(v.st_ea);
    if (flags & DEC_CF)
      get_branch_dir(v.taken);
    push_reg_slots(glb_src_vector_vals, info->st.src_regs, info->st.num_src_regs, flags, v.regs);
  }
  create_compressed_op(iaddr, info);
}

const ADDRINT* pin_decoder_after(ADDRINT iaddr, UINT32 flags, const ADDRINT* a) {
  if (!fast_forward_count) {
    push_reg_slots(glb_dst_vector_vals, filled_inst_info->st.dst_regs, filled_inst_info->st.num_dst_regs, flags, a);
    create_compressed_op_after(iaddr);
  }
  return a + ((flags >> 8) & 7);
}

static void decoder_before_entry(ctype_pin_inst* info, ADDRINT iaddr, UINT32 flags, const ADDRINT* a) {
  pin_decoder_before(info, iaddr, flags, pin_decoder_parse(flags, a));
}

static void decoder_after_entry(ctype_pin_inst* info, ADDRINT iaddr, UINT32 flags, const ADDRINT* a) {
  pin_decoder_after(iaddr, flags, a);
}

// Only GPR values reach the op (fill_register_values), so only GPR operands are captured.
static void insert_reg_val_call(const INS& ins, IPOINT ipoint, AFUNPTR fn, uint8_t scarab_id) {
  if (!is_arch_gpr(scarab_id))
    return;
  auto it = reg_scarab_to_pin_map.find(scarab_id);
  REG pin_reg = (it != reg_scarab_to_pin_map.end()) ? it->second : REG_INVALID_;
  if (REG_valid(pin_reg))
    INS_InsertCall(ins, ipoint, fn, IARG_REG_VALUE, pin_reg, IARG_ADDRINT, (ADDRINT)scarab_id, IARG_UINT32,
                   (UINT32)(REG_Size(pin_reg) * 8), IARG_END);
  else
    INS_InsertCall(ins, ipoint, fn, IARG_ADDRINT, (ADDRINT)0, IARG_ADDRINT, (ADDRINT)scarab_id, IARG_UINT32, 0,
                   IARG_END);
}

void get_src_vector_vals(ADDRINT val, ADDRINT scarab_id, UINT32 size) {
  glb_src_vector_vals.push_back({(uint16_t)scarab_id, (uint64_t)val, (uint8_t)size});
}

void get_dst_vector_vals(ADDRINT val, ADDRINT scarab_id, UINT32 size) {
  glb_dst_vector_vals.push_back({(uint16_t)scarab_id, (uint64_t)val, (uint8_t)size});
}

static inline bool is_arch_gpr(uint8_t reg_id) {
  return reg_id >= SCARAB_REG_RAX && reg_id <= SCARAB_REG_R15;
}

void fill_register_values(ctype_pin_inst* inst, bool is_dst, const deque<Pin_Reg_Val>& global_vals, int reg_count) {
  // global_vals holds the GPR operands only, in operand order
  uns k = 0;
  for (int i = 0; i < reg_count; ++i) {
    uint8_t id = is_dst ? inst->st.dst_regs[i] : inst->st.src_regs[i];
    if (!is_arch_gpr(id))
      continue;
    ASSERTX(k < global_vals.size() && global_vals[k].id == id);
    (is_dst ? inst->dests : inst->srcs)[i] = global_vals[k++];
  }
  ASSERTX(k == global_vals.size());
}

void update_gather_scatter_num_ld_or_st(const ADDRINT                   iaddr,
                                        const gather_scatter_info::type type,
                                        const uint      num_maskon_memops,
                                        ctype_pin_inst* info) {
  ASSERTX(info->st.is_simd);
  ASSERTX(info->st.is_gather_scatter);
  ASSERTX(1 == scatter_info_storage.count(iaddr));
  ASSERTX(type == scatter_info_storage[iaddr].get_type());
  // number of actual mask on loads/stores should be less or equal to total of
  // mem ops (both mask on and off) in the gather/scatter instruction
  UINT32 total_mask_on_and_off_mem_ops =
    scatter_info_storage[iaddr].get_num_mem_ops();
  switch(type) {
    case gather_scatter_info::GATHER:
      assert(num_maskon_memops <= total_mask_on_and_off_mem_ops);
      info->st.num_ld = num_maskon_memops;
      break;
    case gather_scatter_info::SCATTER:
      assert(num_maskon_memops <= total_mask_on_and_off_mem_ops);
      info->st.num_st = num_maskon_memops;
      break;
    default:
      ASSERTX(false);
      break;
  }
}

vector<PIN_MEM_ACCESS_INFO>
  get_gather_scatter_mem_access_infos_from_gather_scatter_info(
    const CONTEXT* ctxt, const PIN_MULTI_MEM_ACCESS_INFO* infos_from_pin) {
  ADDRINT iaddr;
  PIN_GetContextRegval(ctxt, REG_INST_PTR, (UINT8*)&iaddr);
  ASSERTX(1 == scatter_info_storage.count(iaddr));
  vector<PIN_MEM_ACCESS_INFO> computed_infos = compute_mem_access_infos(
    ctxt, &scatter_info_storage[iaddr]);
  verify_mem_access_infos(computed_infos, infos_from_pin,
                          scatter_info_storage[iaddr].base_reg_is_gr32());

  return computed_infos;
}

static void verify_mem_access_infos(
  const vector<PIN_MEM_ACCESS_INFO> computed_infos,
  const PIN_MULTI_MEM_ACCESS_INFO* infos_from_pin, bool base_reg_is_gr32) {
  for(UINT32 lane_id = 0; lane_id < infos_from_pin->numberOfMemops; lane_id++) {
    ADDRINT        addr_from_pin = infos_from_pin->memop[lane_id].memoryAddress;
    PIN_MEMOP_ENUM type_from_pin = infos_from_pin->memop[lane_id].memopType;
    UINT32         size_from_pin = infos_from_pin->memop[lane_id].bytesAccessed;
    bool           mask_on_from_pin = infos_from_pin->memop[lane_id].maskOn;

    // as late as PIN 3.13, there is a bug where PIN will not correctly compute
    // the full 64 addresses of gathers/scatters if the base register is a
    // 32-bit register and holds a negative value. The low 32 bits, however,
    // appear to be correct, so we check against that
    ADDRINT addr_mask;
    if(base_reg_is_gr32) {
      addr_mask = 0xFFFFFFFF;
    } else {
      addr_mask = -1;
    }
    ASSERTX((computed_infos[lane_id].memoryAddress & addr_mask) ==
            (addr_from_pin & addr_mask));
    ASSERTX(computed_infos[lane_id].memopType == type_from_pin);
    ASSERTX(computed_infos[lane_id].bytesAccessed == size_from_pin);
    ASSERTX(computed_infos[lane_id].maskOn == mask_on_from_pin);
  }
}

// TODO: extract displacement information
vector<PIN_MEM_ACCESS_INFO> compute_mem_access_infos(
  const CONTEXT* ctxt, gather_scatter_info* info) {
  info->verify_fields_for_mem_access_info_generation();

  vector<PIN_MEM_ACCESS_INFO> mem_access_infos;
  ADDRINT base_addr_contribution = compute_base_reg_addr_contribution(ctxt,
                                                                      info);
  PIN_MEMOP_ENUM memop_type      = type_to_PIN_MEMOP_ENUM(info);

  PINTOOL_REGISTER vector_index_reg_val_buf;
  assert(reg_xed_to_pin_map.find(info->get_index_reg()) !=
         reg_xed_to_pin_map.end());
  PIN_GetContextRegval(ctxt, reg_xed_to_pin_map[info->get_index_reg()],
                       (UINT8*)&vector_index_reg_val_buf);
  PINTOOL_REGISTER mask_reg_val_buf;
  assert(reg_xed_to_pin_map.find(info->get_mask_reg()) !=
         reg_xed_to_pin_map.end());
  PIN_GetContextRegval(ctxt, reg_xed_to_pin_map[info->get_mask_reg()],
                       (UINT8*)&mask_reg_val_buf);
  for(UINT32 lane_id = 0; lane_id < info->get_num_mem_ops(); lane_id++) {
    ADDRDELTA index_val = compute_base_index_addr_contribution(
      vector_index_reg_val_buf, lane_id, info);
    ADDRINT final_addr = base_addr_contribution +
                         (index_val * info->get_scale()) +
                         info->get_displacement();
    bool mask_on = extract_mask_on(mask_reg_val_buf, lane_id, info);
    PIN_MEM_ACCESS_INFO access_info = {
      .memoryAddress = final_addr,
      .memopType     = memop_type,
      .bytesAccessed = info->get_data_lane_width_bytes(),
      .maskOn        = mask_on};

    mem_access_infos.push_back(access_info);
  }

  return mem_access_infos;
}

ADDRDELTA compute_base_reg_addr_contribution(const CONTEXT*       ctxt,
                                             gather_scatter_info* info) {
  ADDRDELTA base_addr_contribution = 0;
  if(XED_REG_valid(info->get_base_reg())) {
    PINTOOL_REGISTER buf;
    ASSERTX(reg_xed_to_pin_map.find(info->get_base_reg()) !=
            reg_xed_to_pin_map.end());
    PIN_GetContextRegval(ctxt, reg_xed_to_pin_map[info->get_base_reg()],
                         (UINT8*)&buf);
    // need to do this to make sure a 32-bit base register holding a negative
    // value is properly sign-extended into a 64-bit ADDRDELTA value
    if(XED_REG_is_gr32(info->get_base_reg())) {
      base_addr_contribution = buf.s_dword[0];
    } else if(XED_REG_is_gr64(info->get_base_reg())) {
      base_addr_contribution = buf.s_qword[0];
    } else {
      ASSERTX(false);
    }
  }
  return base_addr_contribution;
}

ADDRDELTA compute_base_index_addr_contribution(const PINTOOL_REGISTER& vector_index_reg_val, const UINT32 lane_id,
                                               gather_scatter_info* info) {
  ADDRDELTA index_val;
  switch(info->get_index_lane_width_bytes()) {
    case 4:
      index_val = vector_index_reg_val.s_dword[lane_id];
      break;
    case 8:
      index_val = vector_index_reg_val.s_qword[lane_id];
      break;
    default:
      ASSERTX(false);
      break;
  }
  return index_val;
}

PIN_MEMOP_ENUM type_to_PIN_MEMOP_ENUM(gather_scatter_info* info) {
  switch(info->get_type()) {
    case gather_scatter_info::GATHER:
      return PIN_MEMOP_LOAD;
    case gather_scatter_info::SCATTER:
      return PIN_MEMOP_STORE;
    default:
      ASSERTX(false);
      return PIN_MEMOP_LOAD;
  }
}

bool extract_mask_on(const PINTOOL_REGISTER& mask_reg_val_buf, const UINT32 lane_id, gather_scatter_info* info) {
  bool   mask_on  = false;
  UINT64 msb_mask = ((UINT64)1) << (info->get_data_lane_width_bytes() * 8 - 1);

  switch(info->get_mask_reg_type()) {
    case gather_scatter_info::K:
      mask_on = (mask_reg_val_buf.word[0] & (1 << lane_id));
      break;
    case gather_scatter_info::XYMM:
      // Conditionality is specified by the most significant bit of each data
      // element of the mask register. The width of data element in the
      // destination register and mask register are identical.
      switch(info->get_data_lane_width_bytes()) {
        case 4:
          mask_on = (mask_reg_val_buf.dword[lane_id] & msb_mask);
          break;

        case 8:
          mask_on = (mask_reg_val_buf.qword[lane_id] & msb_mask);
          break;

        default:
          ASSERT(false, "expecting data lane width to be 4 or 8 bytes");
          break;
      }
      break;
    default:
      ASSERTX(false);
      break;
  }
  return mask_on;
}

void init_reg_xed_to_pin_map() {
  reg_xed_to_pin_map[XED_REG_INVALID] = REG_INVALID_;
  reg_xed_to_pin_map[XED_REG_RDI] = LEVEL_BASE::REG_RDI;
  reg_xed_to_pin_map[XED_REG_EDI]     = REG_EDI;
  reg_xed_to_pin_map[XED_REG_ESI]     = REG_ESI;
  reg_xed_to_pin_map[XED_REG_RSI] = LEVEL_BASE::REG_RSI;
  reg_xed_to_pin_map[XED_REG_EBP]     = REG_EBP;
  reg_xed_to_pin_map[XED_REG_RBP] = LEVEL_BASE::REG_RBP;
  reg_xed_to_pin_map[XED_REG_ESP]     = REG_ESP;
  reg_xed_to_pin_map[XED_REG_RSP] = LEVEL_BASE::REG_RSP;
  reg_xed_to_pin_map[XED_REG_EBX]     = REG_EBX;
  reg_xed_to_pin_map[XED_REG_RBX] = LEVEL_BASE::REG_RBX;
  reg_xed_to_pin_map[XED_REG_EDX]     = REG_EDX;
  reg_xed_to_pin_map[XED_REG_RDX] = LEVEL_BASE::REG_RDX;
  reg_xed_to_pin_map[XED_REG_ECX]     = REG_ECX;
  reg_xed_to_pin_map[XED_REG_RCX] = LEVEL_BASE::REG_RCX;
  reg_xed_to_pin_map[XED_REG_EAX]     = REG_EAX;
  reg_xed_to_pin_map[XED_REG_RAX] = LEVEL_BASE::REG_RAX;
  reg_xed_to_pin_map[XED_REG_R8] = LEVEL_BASE::REG_R8;
  reg_xed_to_pin_map[XED_REG_R9] = LEVEL_BASE::REG_R9;
  reg_xed_to_pin_map[XED_REG_R10] = LEVEL_BASE::REG_R10;
  reg_xed_to_pin_map[XED_REG_R11] = LEVEL_BASE::REG_R11;
  reg_xed_to_pin_map[XED_REG_R12] = LEVEL_BASE::REG_R12;
  reg_xed_to_pin_map[XED_REG_R13] = LEVEL_BASE::REG_R13;
  reg_xed_to_pin_map[XED_REG_R14] = LEVEL_BASE::REG_R14;
  reg_xed_to_pin_map[XED_REG_R15] = LEVEL_BASE::REG_R15;

  /*
  //  reg_xed_to_pin_map[XED_REG_GR_LAST]   = REG_RAX;
  reg_xed_to_pin_map[XED_REG_FSBASE]  = REG_CS;
  //todo: Not sure about the next
  reg_xed_to_pin_map[XED_REG_GSBASE]  = REG_CS;
  reg_xed_to_pin_map[XED_REG_CS]    = REG_CS;
  reg_xed_to_pin_map[XED_REG_SS]    = REG_SS;
  reg_xed_to_pin_map[XED_REG_DS]    = REG_DS;
  reg_xed_to_pin_map[XED_REG_ES]    = REG_ES;
  reg_xed_to_pin_map[XED_REG_FS]    = REG_FS;
  reg_xed_to_pin_map[XED_REG_GS]    = REG_GS;
  //reg_xed_to_pin_map[XED_REG_SEG_LAST]  = REG_GS;
  // Treating any flag dependency as ZPS because we could not
  // get finer grain dependicies from PIN
  reg_xed_to_pin_map[XED_REG_EFLAGS]   = REG_ZPS;
  reg_xed_to_pin_map[XED_REG_RFLAGS]   = REG_ZPS;
  reg_xed_to_pin_map[XED_REG_EIP]      = REG_RIP;
  reg_xed_to_pin_map[XED_REG_RIP] = REG_RIP;
  reg_xed_to_pin_map[XED_REG_AL]       = REG_RAX;
  reg_xed_to_pin_map[XED_REG_AH]       = REG_RAX;
  reg_xed_to_pin_map[XED_REG_AX]       = REG_RAX;
  reg_xed_to_pin_map[XED_REG_CL]       = REG_RCX;
  reg_xed_to_pin_map[XED_REG_CH]       = REG_RCX;
  reg_xed_to_pin_map[XED_REG_CX]       = REG_RCX;
  reg_xed_to_pin_map[XED_REG_DL]       = REG_RDX;
  reg_xed_to_pin_map[XED_REG_DH]       = REG_RDX;
  reg_xed_to_pin_map[XED_REG_DX]       = REG_RDX;
  reg_xed_to_pin_map[XED_REG_BL]       = REG_RBX;
  reg_xed_to_pin_map[XED_REG_BH]       = REG_RBX;
  reg_xed_to_pin_map[XED_REG_BX]       = REG_RBX;
  reg_xed_to_pin_map[XED_REG_BP]       = REG_RBX;
  reg_xed_to_pin_map[XED_REG_SI]       = REG_RSI;
  reg_xed_to_pin_map[XED_REG_DI]       = REG_RDI;
  reg_xed_to_pin_map[XED_REG_SP]       = REG_RSP;
  reg_xed_to_pin_map[XED_REG_FLAGS]    = REG_ZPS;
  reg_xed_to_pin_map[XED_REG_IP]       = REG_RIP;
  reg_xed_to_pin_map[XED_REG_MMX_FIRST]  = REG_ZMM0;
  reg_xed_to_pin_map[XED_REG_MMX0]      = REG_ZMM0;
  reg_xed_to_pin_map[XED_REG_MMX1]      = REG_ZMM1;
  reg_xed_to_pin_map[XED_REG_MMX2]      = REG_ZMM2;
  reg_xed_to_pin_map[XED_REG_MMX3]      = REG_ZMM3;
  reg_xed_to_pin_map[XED_REG_MMX4]      = REG_ZMM4;
  reg_xed_to_pin_map[XED_REG_MMX5]      = REG_ZMM5;
  reg_xed_to_pin_map[XED_REG_MMX6]      = REG_ZMM6;
  reg_xed_to_pin_map[XED_REG_MMX7]      = REG_ZMM7;
  reg_xed_to_pin_map[XED_REG_MMX_LAST]  = REG_ZMM7;

  reg_xed_to_pin_map[XED_REG_XMM_FIRST]       = REG_ZMM0;
  reg_xed_to_pin_map[XED_REG_XMM0]            = REG_ZMM0;
  reg_xed_to_pin_map[XED_REG_XMM1]            = REG_ZMM1;
  reg_xed_to_pin_map[XED_REG_XMM2]            = REG_ZMM2;
  reg_xed_to_pin_map[XED_REG_XMM3]            = REG_ZMM3;
  reg_xed_to_pin_map[XED_REG_XMM4]            = REG_ZMM4;
  reg_xed_to_pin_map[XED_REG_XMM5]            = REG_ZMM5;
  reg_xed_to_pin_map[XED_REG_XMM6]            = REG_ZMM6;
  reg_xed_to_pin_map[XED_REG_XMM7]            = REG_ZMM7;
  //reg_xed_to_pin_map[XED_REG_XMM_SSE_LAST]    = REG_ZMM7;
  //reg_xed_to_pin_map[XED_REG_XMM_AVX_LAST]    = REG_ZMM7;
  //reg_xed_to_pin_map[XED_REG_XMM_AVX512_LAST] = REG_ZMM7;
  reg_xed_to_pin_map[XED_REG_XMM_LAST]        = REG_ZMM7;

  reg_xed_to_pin_map[XED_REG_YMM_FIRST]        = REG_ZMM0;
  reg_xed_to_pin_map[XED_REG_YMM0]            = REG_ZMM0;
  reg_xed_to_pin_map[XED_REG_YMM1]            = REG_ZMM1;
  reg_xed_to_pin_map[XED_REG_YMM2]            = REG_ZMM2;
  reg_xed_to_pin_map[XED_REG_YMM3]            = REG_ZMM3;
  reg_xed_to_pin_map[XED_REG_YMM4]            = REG_ZMM4;
  reg_xed_to_pin_map[XED_REG_YMM5]            = REG_ZMM5;
  reg_xed_to_pin_map[XED_REG_YMM6]            = REG_ZMM6;
  reg_xed_to_pin_map[XED_REG_YMM7]            = REG_ZMM7;
  //reg_xed_to_pin_map[XED_REG_YMM_AVX_LAST]    = REG_ZMM7;
  //reg_xed_to_pin_map[XED_REG_YMM_AVX512_LAST] = REG_ZMM7;
  reg_xed_to_pin_map[XED_REG_YMM_LAST]        = REG_ZMM7;

  reg_xed_to_pin_map[XED_REG_ZMM_FIRST]              = REG_ZMM0;
  reg_xed_to_pin_map[XED_REG_ZMM0]                  = REG_ZMM0;
  reg_xed_to_pin_map[XED_REG_ZMM1]                  = REG_ZMM1;
  reg_xed_to_pin_map[XED_REG_ZMM2]                  = REG_ZMM2;
  reg_xed_to_pin_map[XED_REG_ZMM3]                  = REG_ZMM3;
  reg_xed_to_pin_map[XED_REG_ZMM4]                  = REG_ZMM4;
  reg_xed_to_pin_map[XED_REG_ZMM5]                  = REG_ZMM5;
  reg_xed_to_pin_map[XED_REG_ZMM6]                  = REG_ZMM6;
  reg_xed_to_pin_map[XED_REG_ZMM7]                  = REG_ZMM7;
  //reg_xed_to_pin_map[XED_REG_ZMM_AVX512_SPLIT_LAST] = REG_ZMM7;
  //reg_xed_to_pin_map[XED_REG_ZMM_AVX512_LAST]       = REG_ZMM7;
  reg_xed_to_pin_map[XED_REG_ZMM_LAST]              = REG_ZMM7;

  //reg_xed_to_pin_map[XED_REG_MASK_FIRST]             = REG_K0;
  //reg_xed_to_pin_map[XED_REG_IMPLICIT_FULL_MASK] = REG_K0;
  reg_xed_to_pin_map[XED_REG_K0]                 = REG_K0;
  reg_xed_to_pin_map[XED_REG_K1]                 = REG_K1;
  reg_xed_to_pin_map[XED_REG_K2]                 = REG_K2;
  reg_xed_to_pin_map[XED_REG_K3]                 = REG_K3;
  reg_xed_to_pin_map[XED_REG_K4]                 = REG_K4;
  reg_xed_to_pin_map[XED_REG_K5]                 = REG_K5;
  reg_xed_to_pin_map[XED_REG_K6]                 = REG_K6;
  reg_xed_to_pin_map[XED_REG_K7]                 = REG_K7;
  //reg_xed_to_pin_map[XED_REG_MASK_LAST]             = REG_K7;

  reg_xed_to_pin_map[XED_REG_MXCSR]     = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_MXCSRMASK] = REG_OTHER;

  reg_xed_to_pin_map[XED_REG_X87CONTROL] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87STATUS] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87TAG] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87PUSH] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87POP] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87POP2] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87OPCODE] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87LASTCS] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87LASTIP] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87LASTDS] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_X87LASTDP] = REG_OTHER;

  //reg_xed_to_pin_map[XED_REG_FPST_BASE]     = REG_FPCW;
  //reg_xed_to_pin_map[XED_REG_FPSTATUS_BASE] = REG_FPCW;
  //reg_xed_to_pin_map[XED_REG_FPCW]          = REG_FPCW;
  //reg_xed_to_pin_map[XED_REG_FPSW]          = REG_FPST;
  //reg_xed_to_pin_map[XED_REG_FPTAG]         = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_FPIP_OFF]      = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_FPIP_SEL]      = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_FPOPCODE]      = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_FPDP_OFF]      = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_FPDP_SEL]      = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_FPSTATUS_LAST] = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_FPTAG_FULL]    = REG_OTHER;

  //  reg_xed_to_pin_map[XED_REG_ST_BASE]   = REG_FP0;
  reg_xed_to_pin_map[XED_REG_ST0]       = REG_FP0;
  reg_xed_to_pin_map[XED_REG_ST1]       = REG_FP1;
  reg_xed_to_pin_map[XED_REG_ST2]       = REG_FP2;
  reg_xed_to_pin_map[XED_REG_ST3]       = REG_FP3;
  reg_xed_to_pin_map[XED_REG_ST4]       = REG_FP4;
  reg_xed_to_pin_map[XED_REG_ST5]       = REG_FP5;
  reg_xed_to_pin_map[XED_REG_ST6]       = REG_FP6;
  reg_xed_to_pin_map[XED_REG_ST7]       = REG_FP7;
  //reg_xed_to_pin_map[XED_REG_ST_LAST]   = REG_FP7;
  //reg_xed_to_pin_map[XED_REG_FPST_LAST] = REG_FP7;

  //reg_xed_to_pin_map[XED_REG_DR_BASE] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_DR0]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_DR1]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_DR2]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_DR3]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_DR4]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_DR5]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_DR6]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_DR7]     = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_DR_LAST] = REG_OTHER;

  //reg_xed_to_pin_map[XED_REG_CR_BASE] = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_TSC]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_TSCAUX]  = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_XCR0]    = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR0]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR1]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR2]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR3]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR4]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR5]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR6]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR7]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR8]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR9]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR10]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR11]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR12]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR13]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR14]     = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_CR15]     = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_CR_LAST] = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TSSR]    = REG_OTHER;
  reg_xed_to_pin_map[XED_REG_LDTR]    = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TR_BASE] = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TR]      = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TR3]     = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TR4]     = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TR5]     = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TR6]     = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TR7]     = REG_OTHER;
  //reg_xed_to_pin_map[XED_REG_TR_LAST] = REG_OTHER;

  reg_xed_to_pin_map[XED_REG_STACKPUSH] = REG_RSP;
  reg_xed_to_pin_map[XED_REG_STACKPOP] = REG_RSP;
  reg_xed_to_pin_map[XED_REG_RDI]     = REG_RDI;
  reg_xed_to_pin_map[XED_REG_RSI]     = REG_RSI;
  reg_xed_to_pin_map[XED_REG_RBP]     = REG_RBP;
  reg_xed_to_pin_map[XED_REG_RSP]     = REG_RSP;
  reg_xed_to_pin_map[XED_REG_RBX]     = REG_RBX;
  reg_xed_to_pin_map[XED_REG_RDX]     = REG_RDX;
  reg_xed_to_pin_map[XED_REG_RCX]     = REG_RCX;
  reg_xed_to_pin_map[XED_REG_RAX]     = REG_RAX;
  reg_xed_to_pin_map[XED_REG_R8]      = REG_R8;
  reg_xed_to_pin_map[XED_REG_R9]      = REG_R9;
  reg_xed_to_pin_map[XED_REG_R10]     = REG_R10;
  reg_xed_to_pin_map[XED_REG_R11]     = REG_R11;
  reg_xed_to_pin_map[XED_REG_R12]     = REG_R12;
  reg_xed_to_pin_map[XED_REG_R13]     = REG_R13;
  reg_xed_to_pin_map[XED_REG_R14]     = REG_R14;
  reg_xed_to_pin_map[XED_REG_R15]     = REG_R15;
  //reg_xed_to_pin_map[XED_REG_GR_LAST] = REG_R15;
  reg_xed_to_pin_map[XED_REG_RFLAGS]  = REG_ZPS;
  reg_xed_to_pin_map[XED_REG_RIP]     = REG_RIP;

  reg_xed_to_pin_map[XED_REG_DIL]  = REG_RDI;
  reg_xed_to_pin_map[XED_REG_SIL]  = REG_RSI;
  reg_xed_to_pin_map[XED_REG_BPL]  = REG_RBP;
  reg_xed_to_pin_map[XED_REG_SPL]  = REG_RSP;
  reg_xed_to_pin_map[XED_REG_R8B]  = REG_R8;
  reg_xed_to_pin_map[XED_REG_R8W]  = REG_R8;
  reg_xed_to_pin_map[XED_REG_R8D]  = REG_R8;
  reg_xed_to_pin_map[XED_REG_R9B]  = REG_R9;
  reg_xed_to_pin_map[XED_REG_R9W]  = REG_R9;
  reg_xed_to_pin_map[XED_REG_R9D]  = REG_R9;
  reg_xed_to_pin_map[XED_REG_R10B] = REG_R10;
  reg_xed_to_pin_map[XED_REG_R10W] = REG_R10;
  reg_xed_to_pin_map[XED_REG_R10D] = REG_R10;
  reg_xed_to_pin_map[XED_REG_R11B] = REG_R11;
  reg_xed_to_pin_map[XED_REG_R11W] = REG_R11;
  reg_xed_to_pin_map[XED_REG_R11D] = REG_R11;
  reg_xed_to_pin_map[XED_REG_R12B] = REG_R12;
  reg_xed_to_pin_map[XED_REG_R12W] = REG_R12;
  reg_xed_to_pin_map[XED_REG_R12D] = REG_R12;
  reg_xed_to_pin_map[XED_REG_R13B] = REG_R13;
  reg_xed_to_pin_map[XED_REG_R13W] = REG_R13;
  reg_xed_to_pin_map[XED_REG_R13D] = REG_R13;
  reg_xed_to_pin_map[XED_REG_R14B] = REG_R14;
  reg_xed_to_pin_map[XED_REG_R14W] = REG_R14;
  reg_xed_to_pin_map[XED_REG_R14D] = REG_R14;
  reg_xed_to_pin_map[XED_REG_R15B] = REG_R15;
  reg_xed_to_pin_map[XED_REG_R15W] = REG_R15;
  reg_xed_to_pin_map[XED_REG_R15D] = REG_R15;

  reg_xed_to_pin_map[XED_REG_XMM8]                  = REG_ZMM8;
  reg_xed_to_pin_map[XED_REG_XMM9]                  = REG_ZMM9;
  reg_xed_to_pin_map[XED_REG_XMM10]                 = REG_ZMM10;
  reg_xed_to_pin_map[XED_REG_XMM11]                 = REG_ZMM11;
  reg_xed_to_pin_map[XED_REG_XMM12]                 = REG_ZMM12;
  reg_xed_to_pin_map[XED_REG_XMM13]                 = REG_ZMM13;
  reg_xed_to_pin_map[XED_REG_XMM14]                 = REG_ZMM14;
  reg_xed_to_pin_map[XED_REG_XMM15]                 = REG_ZMM15;
  //reg_xed_to_pin_map[XED_REG_XMM_SSE_LAST]          = REG_ZMM15;
  //reg_xed_to_pin_map[XED_REG_XMM_AVX_LAST]          = REG_ZMM15;
  reg_xed_to_pin_map[XED_REG_XMM16]                 = REG_ZMM16;
  //reg_xed_to_pin_map[XED_REG_XMM_AVX512_HI16_FIRST] = REG_ZMM16;
  reg_xed_to_pin_map[XED_REG_XMM17]                 = REG_ZMM17;
  reg_xed_to_pin_map[XED_REG_XMM18]                 = REG_ZMM18;
  reg_xed_to_pin_map[XED_REG_XMM19]                 = REG_ZMM19;
  reg_xed_to_pin_map[XED_REG_XMM20]                 = REG_ZMM20;
  reg_xed_to_pin_map[XED_REG_XMM21]                 = REG_ZMM21;
  reg_xed_to_pin_map[XED_REG_XMM22]                 = REG_ZMM22;
  reg_xed_to_pin_map[XED_REG_XMM23]                 = REG_ZMM23;
  reg_xed_to_pin_map[XED_REG_XMM24]                 = REG_ZMM24;
  reg_xed_to_pin_map[XED_REG_XMM25]                 = REG_ZMM25;
  reg_xed_to_pin_map[XED_REG_XMM26]                 = REG_ZMM26;
  reg_xed_to_pin_map[XED_REG_XMM27]                 = REG_ZMM27;
  reg_xed_to_pin_map[XED_REG_XMM28]                 = REG_ZMM28;
  reg_xed_to_pin_map[XED_REG_XMM29]                 = REG_ZMM29;
  reg_xed_to_pin_map[XED_REG_XMM30]                 = REG_ZMM30;
  reg_xed_to_pin_map[XED_REG_XMM31]                 = REG_ZMM31;
  //reg_xed_to_pin_map[XED_REG_XMM_AVX512_HI16_LAST]  = REG_ZMM31;
  //reg_xed_to_pin_map[XED_REG_XMM_AVX512_LAST]       = REG_ZMM31;
  reg_xed_to_pin_map[XED_REG_XMM_LAST]              = REG_ZMM31;

  reg_xed_to_pin_map[XED_REG_YMM8]                  = REG_ZMM8;
  reg_xed_to_pin_map[XED_REG_YMM9]                  = REG_ZMM9;
  reg_xed_to_pin_map[XED_REG_YMM10]                 = REG_ZMM10;
  reg_xed_to_pin_map[XED_REG_YMM11]                 = REG_ZMM11;
  reg_xed_to_pin_map[XED_REG_YMM12]                 = REG_ZMM12;
  reg_xed_to_pin_map[XED_REG_YMM13]                 = REG_ZMM13;
  reg_xed_to_pin_map[XED_REG_YMM14]                 = REG_ZMM14;
  reg_xed_to_pin_map[XED_REG_YMM15]                 = REG_ZMM15;
  //reg_xed_to_pin_map[XED_REG_YMM_AVX_LAST]          = REG_ZMM15;
  reg_xed_to_pin_map[XED_REG_YMM16]                 = REG_ZMM16;
  //reg_xed_to_pin_map[XED_REG_YMM_AVX512_HI16_FIRST] = REG_ZMM16;
  reg_xed_to_pin_map[XED_REG_YMM17]                 = REG_ZMM17;
  reg_xed_to_pin_map[XED_REG_YMM18]                 = REG_ZMM18;
  reg_xed_to_pin_map[XED_REG_YMM19]                 = REG_ZMM19;
  reg_xed_to_pin_map[XED_REG_YMM20]                 = REG_ZMM20;
  reg_xed_to_pin_map[XED_REG_YMM21]                 = REG_ZMM21;
  reg_xed_to_pin_map[XED_REG_YMM22]                 = REG_ZMM22;
  reg_xed_to_pin_map[XED_REG_YMM23]                 = REG_ZMM23;
  reg_xed_to_pin_map[XED_REG_YMM24]                 = REG_ZMM24;
  reg_xed_to_pin_map[XED_REG_YMM25]                 = REG_ZMM25;
  reg_xed_to_pin_map[XED_REG_YMM26]                 = REG_ZMM26;
  reg_xed_to_pin_map[XED_REG_YMM27]                 = REG_ZMM27;
  reg_xed_to_pin_map[XED_REG_YMM28]                 = REG_ZMM28;
  reg_xed_to_pin_map[XED_REG_YMM29]                 = REG_ZMM29;
  reg_xed_to_pin_map[XED_REG_YMM30]                 = REG_ZMM30;
  reg_xed_to_pin_map[XED_REG_YMM31]                 = REG_ZMM31;
  //reg_xed_to_pin_map[XED_REG_YMM_AVX512_HI16_LAST]  = REG_ZMM31;
  //reg_xed_to_pin_map[XED_REG_YMM_AVX512_LAST]       = REG_ZMM31;
  reg_xed_to_pin_map[XED_REG_YMM_LAST]              = REG_ZMM31;

  reg_xed_to_pin_map[XED_REG_ZMM8]                  = REG_ZMM8;
  reg_xed_to_pin_map[XED_REG_ZMM9]                  = REG_ZMM9;
  reg_xed_to_pin_map[XED_REG_ZMM10]                 = REG_ZMM10;
  reg_xed_to_pin_map[XED_REG_ZMM11]                 = REG_ZMM11;
  reg_xed_to_pin_map[XED_REG_ZMM12]                 = REG_ZMM12;
  reg_xed_to_pin_map[XED_REG_ZMM13]                 = REG_ZMM13;
  reg_xed_to_pin_map[XED_REG_ZMM14]                 = REG_ZMM14;
  reg_xed_to_pin_map[XED_REG_ZMM15]                 = REG_ZMM15;
  //reg_xed_to_pin_map[XED_REG_ZMM_AVX512_SPLIT_LAST] = REG_ZMM15;
  reg_xed_to_pin_map[XED_REG_ZMM16]                 = REG_ZMM16;
  //reg_xed_to_pin_map[XED_REG_ZMM_AVX512_HI16_FIRST] = REG_ZMM16;
  reg_xed_to_pin_map[XED_REG_ZMM17]                 = REG_ZMM17;
  reg_xed_to_pin_map[XED_REG_ZMM18]                 = REG_ZMM18;
  reg_xed_to_pin_map[XED_REG_ZMM19]                 = REG_ZMM19;
  reg_xed_to_pin_map[XED_REG_ZMM20]                 = REG_ZMM20;
  reg_xed_to_pin_map[XED_REG_ZMM21]                 = REG_ZMM21;
  reg_xed_to_pin_map[XED_REG_ZMM22]                 = REG_ZMM22;
  reg_xed_to_pin_map[XED_REG_ZMM23]                 = REG_ZMM23;
  reg_xed_to_pin_map[XED_REG_ZMM24]                 = REG_ZMM24;
  reg_xed_to_pin_map[XED_REG_ZMM25]                 = REG_ZMM25;
  reg_xed_to_pin_map[XED_REG_ZMM26]                 = REG_ZMM26;
  reg_xed_to_pin_map[XED_REG_ZMM27]                 = REG_ZMM27;
  reg_xed_to_pin_map[XED_REG_ZMM28]                 = REG_ZMM28;
  reg_xed_to_pin_map[XED_REG_ZMM29]                 = REG_ZMM29;
  reg_xed_to_pin_map[XED_REG_ZMM30]                 = REG_ZMM30;
  reg_xed_to_pin_map[XED_REG_ZMM31]                 = REG_ZMM31;
  //reg_xed_to_pin_map[XED_REG_ZMM_AVX512_HI16_LAST]  = REG_ZMM31;
  //reg_xed_to_pin_map[XED_REG_ZMM_AVX512_LAST]       = REG_ZMM31;
  reg_xed_to_pin_map[XED_REG_ZMM_LAST]              = REG_ZMM31;
  */
};
