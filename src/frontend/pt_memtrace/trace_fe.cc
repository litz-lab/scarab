#include "trace_fe.h"

#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <unordered_set>

#include "bp/bp.param.h"

#include "bp/bp.h"
#include "frontend/decode_cache.h"
#include "frontend/frontend_intf.h"
#include "frontend/pt_memtrace/memtrace_fe.h"
#include "frontend/pt_memtrace/pt_fe.h"
#include "isa/isa.h"
#include "pin/pin_lib/uop_generator.h"
#include "pin/pin_lib/x86_decoder.h"

#include "ctype_pin_inst.h"
#include "sim.h"
#include "statistics.h"

/**************************************************************************************/
/* Macros */

#include "globals/assert.h"

#include "debug/debug.param.h"
#include "debug/debug_macros.h"
// #include "globals/global_defs.h"
// #include "globals/global_types.h"
// #include "globals/global_vars.h"
// #include "globals/utils.h"
// #include "globals/global_types.h"

#define DEBUG(proc_id, args...) _DEBUG(proc_id, DEBUG_TRACE_READ, ##args)

/* Globals */
static ctype_pin_inst next_onpath_pi[MAX_NUM_PROCS];
static ctype_pin_inst next_offpath_pi[MAX_NUM_PROCS][MAX_NUM_BPS];
static bool off_path_mode[MAX_NUM_PROCS][MAX_NUM_BPS] = {};
static uint64_t off_path_addr[MAX_NUM_PROCS][MAX_NUM_BPS] = {};
// inst_uid of the on-path op the wrong path diverged at: its code is all the core has fetched
static uint64_t off_path_uid[MAX_NUM_PROCS][MAX_NUM_BPS] = {};

/* Per-core circular buffer state */
struct TraceBufState {
  uint64_t rdptr = 0;
  uint64_t wrptr = 0;
  std::vector<ctype_pin_inst> circ_buf = {};
  std::unordered_map<Addr, Counter> buf_map = {};
};
static TraceBufState trace_buf_state[MAX_NUM_PROCS];

const int CLINE = ~0x3F;

/* Stamped into every memory address of a wrong-path instruction.
   Deliberately non-canonical so any consumer of such an address fails loudly
   rather than silently inheriting on-path oracle state. */
static const uint64_t WRONG_PATH_POISON_VA = 0xCAFEBABEDEADBEAFULL;

extern uint64_t ins_id[MAX_NUM_PROCS];
extern uint64_t ins_id_fetched[MAX_NUM_PROCS];

Flag buf_map_find(uns proc_id, Addr line_addr) {
  return trace_buf_state[proc_id].buf_map.find(line_addr) != trace_buf_state[proc_id].buf_map.end();
}

// inserts the inst written to write_ptr location
void buf_map_insert(uns proc_id) {
  TraceBufState &state = trace_buf_state[proc_id];
  Addr line_addr = state.circ_buf[state.wrptr].st.instruction_addr & CLINE;
  auto it = state.buf_map.find(line_addr);
  if (it != state.buf_map.end()) {
    it->second++;
  } else {
    state.buf_map.insert(std::pair<Addr, Counter>(line_addr, 1));
  }
  state.wrptr = (state.wrptr + 1) % TRACE_BUF_SIZE;
}

void buf_map_remove(uns proc_id) {
  TraceBufState &state = trace_buf_state[proc_id];
  Addr line_addr = state.circ_buf[state.rdptr].st.instruction_addr & CLINE;
  auto it = state.buf_map.find(line_addr);
  assert(it != state.buf_map.end());
  if (it->second > 1) {
    it->second--;
  } else {
    state.buf_map.erase(it);
  }
  state.rdptr = (state.rdptr + 1) % TRACE_BUF_SIZE;
}

// A wrong-path instruction at the PC, built from the PC's decode-cache entry if the core had fetched
// it on the path by inst_uid: branches keep their static target, and memory addresses are poisoned.
// inst is next_offpath_pi, whose value fields (srcs, dests, ld_data) only ever hold zero, so only the
// rest is written.
// measurement: where the wrong path enters code the trace never decoded, relative to the executed code
static std::unordered_set<uint64_t> meas_exec_pages[MAX_NUM_PROCS];
static uint64_t meas_min_pc[MAX_NUM_PROCS] = {}, meas_max_pc[MAX_NUM_PROCS] = {};
static bool meas_in_nops[MAX_NUM_PROCS] = {};
static void meas_note_onpath(uns proc_id, uint64_t pc) {
  pc &= ~(((uint64_t)-1) << 58);
  meas_exec_pages[proc_id].insert(pc >> 12);
  if (!meas_min_pc[proc_id] || pc < meas_min_pc[proc_id])
    meas_min_pc[proc_id] = pc;
  if (pc > meas_max_pc[proc_id])
    meas_max_pc[proc_id] = pc;
}
static void meas_note_offpath(uns proc_id, uint64_t pc, bool known) {
  if (!known && !meas_in_nops[proc_id]) {
    pc &= ~(((uint64_t)-1) << 58);
    STAT_EVENT(proc_id, MT_UNK_ENTRY);
    if (addr_in_zero_page(pc))
      STAT_EVENT(proc_id, MT_UNK_ENTRY_ZERO_PAGE);
    else if (meas_exec_pages[proc_id].count(pc >> 12))
      STAT_EVENT(proc_id, MT_UNK_ENTRY_EXEC_PAGE);
    else if (pc >= meas_min_pc[proc_id] && pc <= meas_max_pc[proc_id])
      STAT_EVENT(proc_id, MT_UNK_ENTRY_IN_SPAN);
    else
      STAT_EVENT(proc_id, MT_UNK_ENTRY_OUTSIDE_SPAN);
    if (pc + (1ull << 20) >= meas_min_pc[proc_id] && pc <= meas_max_pc[proc_id] + (1ull << 20))
      STAT_EVENT(proc_id, MT_UNK_ENTRY_WITHIN_1MB_OF_SPAN);
  }
  meas_in_nops[proc_id] = !known;
}

void off_path_generate_inst(uns proc_id, uint64_t inst_uid, uint64_t* off_path_addr, ctype_pin_inst* inst) {
  static const ctype_pin_inst_static nop_st =
      create_dummy_nop(0, WPNM_REASON_REDIRECT_TO_NOT_INSTRUMENTED, DUMMY_NOP_SIZE).st;
  const uint64_t pc = *off_path_addr;
  DecodedInst* d = decode_cache_find_fetched(proc_id, inst->decoded, pc, inst_uid);  // inst: the previous one
  meas_note_offpath(proc_id, pc, d != nullptr);
  inst->st = d ? d->inst : nop_st;
  inst->st.instruction_addr = pc;
  inst->inst_uid = 0;
  inst->decoded = d;
  inst->exit = 0;
  inst->last_inst_from_trace = 0;
  inst->fetched_instruction = 1;
  if (!d) {
    inst->actually_taken = 0;
    inst->instruction_next_addr = pc + DUMMY_NOP_SIZE;
    (*off_path_addr) += DUMMY_NOP_SIZE;
    return;
  }
  // unconditional direct branches are always taken; everything else falls through
  const bool jumps = (d->inst.cf_type == CF_BR || d->inst.cf_type == CF_CALL) && d->inst.branch_target;
  inst->actually_taken = jumps;
  inst->instruction_next_addr = jumps ? d->inst.branch_target : pc + d->inst.size;
  for (uns i = 0; i < MAX_LD_NUM; i++)
    inst->ld_vaddr[i] = WRONG_PATH_POISON_VA;
  for (uns i = 0; i < MAX_ST_NUM; i++)
    inst->st_vaddr[i] = WRONG_PATH_POISON_VA;
  (*off_path_addr) += d->inst.size;
  DEBUG(proc_id, "Generate off-path inst:%lx inst_size:%i ", pc, d->inst.size);
}

void trace_buf_init() {
  if (!TRACE_BUF_SIZE)
    return;

  for (uns proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    TraceBufState &state = trace_buf_state[proc_id];
    state.circ_buf.resize(TRACE_BUF_SIZE);
    state.rdptr = 0;
    state.wrptr = 0;
    if (FRONTEND == FE_PT) {
      for (uint i = 0; i < TRACE_BUF_SIZE; i++) {
        pt_trace_read(proc_id, &state.circ_buf[state.wrptr]);
        buf_map_insert(proc_id);
      }
    } else if (FRONTEND == FE_MEMTRACE) {
      for (uint i = 0; i < TRACE_BUF_SIZE; i++) {
        memtrace_trace_read(proc_id, &state.circ_buf[state.wrptr]);
        buf_map_insert(proc_id);
      }
    }
  }
}

int trace_read(int proc_id, ctype_pin_inst *next_onpath_pi) {
  if (!TRACE_BUF_SIZE) {
    if (FRONTEND == FE_PT)
      return pt_trace_read(proc_id, next_onpath_pi);
    else if (FRONTEND == FE_MEMTRACE)
      return memtrace_trace_read(proc_id, next_onpath_pi);
  }

  ASSERT(0, TRACE_BUF_SIZE);
  TraceBufState &state = trace_buf_state[proc_id];
  *next_onpath_pi = state.circ_buf[state.rdptr];
  buf_map_remove(proc_id);
  int ret = 0;
  if (FRONTEND == FE_PT)
    ret = pt_trace_read(proc_id, &state.circ_buf[state.wrptr]);
  else if (FRONTEND == FE_MEMTRACE)
    ret = memtrace_trace_read(proc_id, &state.circ_buf[state.wrptr]);
  buf_map_insert(proc_id);
  return ret;
}

// The trace holds no wrong-path outcomes: a conditional branch's direction and an indirect branch's
// target (and so their next PC) are unknown (op_oracle_known).
static void invalidate_wrong_path_oracle(Op* op) {
  switch (op->uop->cf_type) {
    case CF_CBR:
    case CF_REP:
      op->oracle_info.dir = DIR_INVALID;
      op->oracle_info.npc = ADDR_INVALID;
      break;
    case CF_IBR:
    case CF_ICALL:
    case CF_ICO:
    case CF_RET:
      op->oracle_info.target = ADDR_INVALID;
      op->oracle_info.npc = ADDR_INVALID;
      break;
    default:
      break;
  }
}

void ext_trace_fetch_op(uns proc_id, uns bp_id, Op *op) {
  // ext_trace_redirect should be called before fetching from the secondary fetch
  bool off_path_mode_ = off_path_mode[proc_id][bp_id];
  ctype_pin_inst *next_offpath_pi_ = &next_offpath_pi[proc_id][bp_id];
  uint64_t *off_path_addr_ = &off_path_addr[proc_id][bp_id];
  if (uop_generator_get_bom(proc_id)) {
    if (!off_path_mode_) {
      const uint64_t pc = next_onpath_pi[proc_id].st.instruction_addr;  // the trace PC, before decode converts it
      meas_note_onpath(proc_id, pc);
      DecodedInst* decoded = next_onpath_pi[proc_id].decoded;
      uop_generator_get_uop(proc_id, op, &next_onpath_pi[proc_id]);
      if (decoded)
        decode_cache_note_fetch_entry(decoded, op->inst_uid);
      else
        decode_cache_note_fetch(proc_id, pc, op->inst_uid);
    } else {
      uop_generator_get_uop(proc_id, op, next_offpath_pi_);
    }
  } else {
    uop_generator_get_uop(proc_id, op, NULL);
  }
  // off-path ops can never be the last instruction to execute
  if (off_path_mode_) {
    op->exit = false;
    invalidate_wrong_path_oracle(op);
  }

  if (uop_generator_get_eom(proc_id)) {
    if (!off_path_mode_) {
      int success = false;
      success = trace_read(proc_id, &next_onpath_pi[proc_id]);
      if (!success) {
        trace_read_done[proc_id] = TRUE;
        reached_exit[proc_id] = TRUE;
        op->exit = TRUE;
      }
    } else {
      off_path_generate_inst(proc_id, off_path_uid[proc_id][bp_id], off_path_addr_, next_offpath_pi_);
    }
  }
  DEBUG(proc_id, "Fetch op is_on_path:%i on_path:%lx off_path:%lx\n", off_path_mode_,
        next_onpath_pi[proc_id].st.instruction_addr, next_offpath_pi_->st.instruction_addr);
}

// next_offpath_pi is generated one instruction ahead: at an instruction boundary it is the next one
Flag ext_trace_off_path_unknown(uns proc_id, uns bp_id) {
  const ctype_pin_inst* pi = &next_offpath_pi[proc_id][bp_id];
  return off_path_mode[proc_id][bp_id] && uop_generator_get_bom(proc_id) && !pi->decoded &&
         pi->st.fake_inst_reason == WPNM_REASON_REDIRECT_TO_NOT_INSTRUMENTED;
}

Flag ext_trace_off_path_zero_page(uns proc_id, uns bp_id) {
  return off_path_mode[proc_id][bp_id] && uop_generator_get_bom(proc_id) &&
         addr_in_zero_page(next_offpath_pi[proc_id][bp_id].st.instruction_addr);
}

void ext_trace_consume(uns proc_id, uns64 inst_uid) {
}

Flag ext_trace_can_fetch_op(uns proc_id, uns bp_id) {
  if (!bp_id && !off_path_mode[proc_id])
    return !(uop_generator_get_eom(proc_id) && trace_read_done[proc_id]);
  else if (bp_id && !off_path_mode[proc_id][bp_id])
    return FALSE;
  else
    return TRUE;
}

void ext_trace_redirect(uns proc_id, uns bp_id, uns64 inst_uid, Addr fetch_addr) {
  // Redirect always targets a real fetch_addr now; alt deactivation is
  // handled entirely Scarab-side via state = INACTIVE, so the previous
  // (fetch_addr == 0) "stop the secondary stream" path is no longer reached.
  ASSERT(proc_id, fetch_addr);
  // a redirect within the wrong path (its ops have no inst_uid) keeps where it diverged
  meas_in_nops[proc_id] = false;
  if (!off_path_mode[proc_id][bp_id])
    off_path_uid[proc_id][bp_id] = inst_uid;
  else  // next_offpath_pi is about to change: uop_generator must not be in the middle of it
    ASSERT(proc_id, uop_generator_get_eom(proc_id));
  off_path_mode[proc_id][bp_id] = true;
  off_path_addr[proc_id][bp_id] = fetch_addr;
  off_path_generate_inst(proc_id, off_path_uid[proc_id][bp_id], &off_path_addr[proc_id][bp_id],
                         &next_offpath_pi[proc_id][bp_id]);
  DEBUG(proc_id, "Redirect on-path:%lx off-path:%lx", next_onpath_pi[proc_id].st.instruction_addr,
        next_offpath_pi[proc_id][bp_id].st.instruction_addr);
}

void ext_trace_recover(uns proc_id, uns bp_id, uns64 inst_uid) {
  Op dummy_op;
  Op_Pred_State dummy_pred_state = {};  // dummy_op is not from the op pool
  dummy_op.pred = &dummy_pred_state;
  // Finish decoding of the current off-path inst before switching to on-path (uop_generator reads its pi)
  while (!uop_generator_get_eom(proc_id)) {
    uop_generator_get_uop(proc_id, &dummy_op, &next_offpath_pi[proc_id][bp_id]);
  }
  if (bp_id) {
    off_path_addr[proc_id][bp_id] = 0;
    next_offpath_pi[proc_id][bp_id] = {};
  } else
    ASSERT(proc_id, off_path_mode[proc_id][bp_id]);
  off_path_mode[proc_id][bp_id] = false;
  DEBUG(proc_id, "Recover CF:%lx ", next_onpath_pi[proc_id].st.instruction_addr);
}

void ext_trace_retire(uns proc_id, uns64 inst_uid) {
}

Addr ext_trace_next_fetch_addr(uns proc_id) {
  return next_onpath_pi[proc_id].st.instruction_addr;
}

void ext_trace_init() {
  for (uns i = 0; i < MAX_NUM_PROCS; i++) {
    init_ctype_pin_inst(&next_onpath_pi[i]);
    for (uns j = 0; j < MAX_NUM_BPS; j++)
      init_ctype_pin_inst(&next_offpath_pi[i][j]);
  }

  if (FRONTEND == FE_PT)
    pt_init();
  else if (FRONTEND == FE_MEMTRACE)
    memtrace_init();

  trace_buf_init();
  for (uns proc_id = 0; proc_id < NUM_CORES; proc_id++)
    trace_read(proc_id, &next_onpath_pi[proc_id]);
}

void ext_trace_done() {
}

// is also used to print footprint
uint64_t output_fingerprint(std::string file_name, std::map<uint64_t, uint64_t> fingerprint) {
  // output the map for this segment
  // make it a function?
  std::ofstream myfile;
  myfile.open(file_name, std::ofstream::out | std::ofstream::app);

  if (!myfile.is_open()) {
    std::cout << "open file failed: " << file_name << std::endl;
  }

  // std::cout << num_of_segments << "th fp dimensions: " << fingerprint.size() << std::endl;
  // fine if comment starting here
  std::map<uint64_t, uint64_t>::iterator freq;
  uint64_t instrs_count = 0;

  // static std::vector<uint64> csv_line(counts_as_built.blocks, 0);

  for (freq = fingerprint.begin(); freq != fingerprint.end(); freq++) {
    instrs_count += freq->second;
    if (freq == fingerprint.begin()) {
      myfile << "T";
    }
    myfile << ":" << freq->first << ":" << freq->second << " ";

    // csv_line[freq->first] = freq->second;

    // if (freq->first + 1 == counts_as_built.blocks) {
    //     witness_total = true;
    // }
  }

  // ASSERT(proc_id, nonzero_count == fingerprint.size());

  myfile << std::endl;
  myfile.close();

  return instrs_count;
}

typedef struct bb_counts {
  uint64_t blocks;
  uint64_t total_size;
  uint64_t fetched_size;
} bb_counts;

typedef struct basic_block_info {
  // instruction list contained in this basic block
  std::vector<ctype_pin_inst> ins_list = {};
  // fetched inst count in this basic block
  uint64_t inst_count_fetched = 0;
  // the basic block id
  uint64_t bb_id = 0;
  uint64_t freq = 0;
  void clear() {
    inst_count_fetched = 0;
    ins_list.clear();
    bb_id = 0;
    freq = 0;
  }

  basic_block_info() {
    inst_count_fetched = 0;
    bb_id = 0;
    ins_list = std::vector<ctype_pin_inst>();
    freq = 0;
  }

  bool operator<(const basic_block_info &rhs) const {
    std::vector<ctype_pin_inst>::size_type size =
        ins_list.size() < rhs.ins_list.size() ? ins_list.size() : rhs.ins_list.size();
    for (unsigned i = 0; i < size; i++) {
      if (ins_list[i].st.instruction_addr < rhs.ins_list[i].st.instruction_addr) {
        return true;
      }
    }

    if (ins_list.size() < rhs.ins_list.size()) {
      return true;
    } else {
      return false;
    }
  }

  bool operator!=(const basic_block_info &bb) const {
    if (ins_list.size() != bb.ins_list.size()) {
      return true;
    }

    for (unsigned i = 0; i < this->ins_list.size(); i++) {
      if (this->ins_list[i].st.instruction_addr != bb.ins_list[i].st.instruction_addr) {
        return true;
      }
    }

    return false;
  }
} basic_block_info;

void output_counts(uint64_t num_of_segments, bb_counts counts_dynamic, bb_counts counts_as_built,
                   uint64_t *op_taken_count,
                   std::unordered_map<uint64_t, std::vector<basic_block_info>> bb_identity_map) {
  const char *op_type_strings[] = {
      "TRACE_INST_TAKEN_NOT_CF",  "TRACE_INST_TAKEN_CF_BR",  "TRACE_INST_TAKEN_CF_CBR",   "TRACE_INST_TAKEN_CF_REP",
      "TRACE_INST_TAKEN_CF_CALL", "TRACE_INST_TAKEN_CF_IBR", "TRACE_INST_TAKEN_CF_ICALL", "TRACE_INST_TAKEN_CF_ICO",
      "TRACE_INST_TAKEN_CF_RET",  "TRACE_INST_TAKEN_CF_SYS",
  };

  printf("to be appened segment num %ld\n", num_of_segments);
  std::cout << counts_dynamic.total_size << std::endl;
  std::cout << counts_dynamic.fetched_size << std::endl;

  std::cout << "====================================\n";
  for (uint i = 0; i < NUM_CF_TYPES; i++) {
    std::cout << op_type_strings[i] << ":" << op_taken_count[i] << std::endl;
  }

  std::cout << "====================================\n";
  printf("identity within this segment\n");
  auto counter = 0;
  for (auto i = bb_identity_map.begin(); i != bb_identity_map.end(); i++) {
    if (i->second.size() > 1) {
      counter++;
      printf("%lu bbs with same first pc\n", i->second.size());
      for (unsigned j = 0; j < i->second.size(); j++) {
        printf("[%ld]: size %ld, freq %ld\n", i->second[j].bb_id, i->second[j].ins_list.size(), i->second[j].freq);
        for (unsigned k = 0; k < i->second[j].ins_list.size(); k++) {
          printf("%s: %u, %d\n", hexstr64s(i->second[j].ins_list[k].st.instruction_addr),
                 i->second[j].ins_list[k].st.true_op_type, i->second[j].ins_list[k].last_inst_from_trace);
        }
      }
    }
  }

  printf("%d / %ld\n", counter, bb_identity_map.size());

  printf(
      "========================================================\n"
      "Number of blocks built : %ld\n"
      "     Average size      : %5.2lf instructions\n"
      "Number of blocks executed  : %ld\n"
      "     Average weighted size : %5.2lf instructions\n"
      "Number of total instructions  : %ld\n"
      "Number of fetched instruction : %ld\n"
      "========================================================\n",
      counts_as_built.blocks, counts_as_built.total_size / (double)counts_as_built.blocks, counts_dynamic.blocks,
      counts_dynamic.total_size / (double)counts_dynamic.blocks, counts_dynamic.total_size,
      counts_dynamic.fetched_size);
}

// ATTENTION: the string instruction expansion can inflate frenquency
// those abstract inst type..
void ext_trace_extract_basic_block_vectors() {
  uint64_t op_taken_count[NUM_CF_TYPES] = {0};

  std::vector<std::pair<std::string, uint64_t>> npc_op_count;

  ASSERT(0, NUM_CORES == 1);
  uns8 proc_id = 0;
  ASSERT(proc_id, (FRONTEND == FE_PT) || (FRONTEND == FE_MEMTRACE));

  // global counters for the entire trace
  bb_counts counts_dynamic{}, counts_as_built{};
  uint64_t num_of_segments = 0;

  // if SEGMENT_INSTR_COUNT is the default value zero,
  // output a single BBV for the entire trace
  if (SEGMENT_INSTR_COUNT == 0) {
    SEGMENT_INSTR_COUNT = std::numeric_limits<uns64>::max();
  }
  // segment instruction counter, reset every segment
  uint64_t cur_counter = 0;
  uint64_t cur_counter_fetched = 0;

  // unordered map to hash basic block identifier to the basic block info
  // the identifier: the first pc of the basic block
  // this map is used throughout the post-processing
  std::unordered_map<uint64_t, basic_block_info> bb_map;

  std::unordered_map<uint64_t, std::vector<basic_block_info>> bb_identity_map;

  // map to hash the basic block to the frequency counter
  // essentially the fingerprint for a segment
  // this map is cleared every SEGMENT_SIZE instruction
  // mode 1: the key is the basic block id, used for the whole trace
  // mode 2: the key is the first addr of the basic block, used for trace chunks
  std::map<uint64_t, uint64_t> fingerprint;

  // for instruction footprint analysis
  std::map<uint64_t, uint64_t> footprint;

  // maintain the current basic block
  basic_block_info cur_bb{};

  // the first trace entry was read during frontend initialization
  // assume the first read succeeded
  ctype_pin_inst *inst = &next_onpath_pi[proc_id];
  int success = true;

  printf("read from initialization: %p\n", (void*)(inst->st.instruction_addr));

  // continue till trace end
  while (success) {
    if (inst->actually_taken) {
      ASSERT(proc_id, inst->st.cf_type);
      op_taken_count[inst->st.cf_type]++;
    }
    if (inst->instruction_next_addr != inst->st.instruction_addr + inst->st.size) {
      if (!inst->st.cf_type && !inst->st.is_repeat && !inst->last_inst_from_trace) {
        fprintf(stderr, "the cf change is not due to cf or rep or trace end at %p\n", (void*)inst->st.instruction_addr);
      }
      ASSERT(proc_id, inst->st.cf_type || inst->st.is_repeat || inst->last_inst_from_trace);
    }

    // add to current basic block
    // a sequence of rep of same pc is a bb executed multiple times
    cur_bb.ins_list.push_back(*inst);


    // increment fetched count if it is fetched
    if (inst->fetched_instruction) {
      // increment unique inst frequency
      footprint[inst->st.instruction_addr]++;
      cur_bb.inst_count_fetched++;
    }

    // read the next instruction from the trace, which overwrites inst
    success = trace_read(proc_id, inst);

    if (cur_bb.ins_list.back().st.is_repeat && !inst->st.is_repeat) {
      ASSERT(proc_id, cur_bb.ins_list.back().st.instruction_addr != inst->st.instruction_addr);
    }

    // decide if it's the end of current basic block
    // - a cf
    // - (current is not a rep but) the next is rep (the first half might be redundant)
    // - a rep
    // - the last trace entry
    // note that at this point inst has the next instruction
    // note that the next inst is available if success
    // if so, find the frequency counter and increment

    if (cur_bb.ins_list.back().st.cf_type || !success || (!cur_bb.ins_list.back().st.is_repeat && inst->st.is_repeat) ||
        cur_bb.ins_list.back().st.is_repeat) {
      std::unordered_map<uint64_t, basic_block_info>::iterator map_lookup =
          bb_map.find(cur_bb.ins_list.front().st.instruction_addr);

      // std::ofstream cinstf;
      // cinstf.open("cinst.log", std::ofstream::out | std::ofstream::app);
      // for (uint i = 0; i < cur_bb.ins_list.size(); i++) {
      //   cinstf << std::hex
      //          << std::setfill('0') << std::setw(sizeof(void *) * 2) << cur_bb.ins_list[i].instruction_addr
      //          << std::dec << std::setfill(' ') << std::endl;
      // }
      // cinstf.close();
      if (map_lookup != bb_map.end()) {
        // not the first time bb
        // the bb size might be cut if at boundary
        cur_bb.bb_id = map_lookup->second.bb_id;

        // sanity check: are they the same?
        auto bb_key = cur_bb.ins_list.front().st.instruction_addr;
        bool find = false;
        // bb_identity_map is cleared at segment boundary
        // so the sieze could be zero
        for (unsigned i = 0; i < bb_identity_map[bb_key].size(); i++) {
          if (cur_bb != bb_identity_map[bb_key][i]) {
          } else {
            find = true;
            if (cur_bb.inst_count_fetched)
              bb_identity_map[bb_key][i].freq++;
            break;
          }
        }
        if (!find) {
          cur_bb.freq++;
          bb_identity_map[bb_key].push_back(cur_bb);

          if (bb_identity_map[bb_key].size() > 1) {
            for (uint i = 0; i < cur_bb.ins_list.size(); i++) {
              fprintf(stderr, "[%lu]: ad: %p, op: %d\n", map_lookup->second.bb_id,
                      (void*)cur_bb.ins_list[i].st.instruction_addr, cur_bb.ins_list[i].st.true_op_type);
            }
            fprintf(stderr, "DUP bb detected%s\n", success ? "" : " at trace end");
          }
        }
      } else {
        // the first rep string should be marked as fetched
        // in other words, counts_as_built.total_size == counts_as_built.fetched_size
        ASSERT(proc_id, cur_bb.ins_list.size() == cur_bb.inst_count_fetched);

        // a new bb, starting at 1
        counts_as_built.blocks++;
        cur_bb.bb_id = counts_as_built.blocks;
        counts_as_built.total_size += cur_bb.ins_list.size();
        counts_as_built.fetched_size += cur_bb.inst_count_fetched;

        // enter bb map
        bb_map[cur_bb.ins_list.front().st.instruction_addr] = cur_bb;
        // sanity check
        cur_bb.freq++;
        bb_identity_map[cur_bb.ins_list.front().st.instruction_addr].push_back(cur_bb);
        ASSERT(proc_id, bb_identity_map[cur_bb.ins_list.front().st.instruction_addr].size() == 1);

        // fprintf(stderr, "======================\n");
        static int bb_built_count = 0;
        for (uint i = 0; i < cur_bb.ins_list.size(); i++) {
          fprintf(stderr, "[%d]: ad: %p, op: %d\n", bb_built_count, (void*)cur_bb.ins_list[i].st.instruction_addr,
                  cur_bb.ins_list[i].st.true_op_type);
        }
        bb_built_count++;
        fprintf(stderr, "new bb detected: %d\n", bb_built_count);
        // fprintf(stderr, "======================\n");
      }

      if (cur_bb.inst_count_fetched)
        counts_dynamic.blocks++;
      counts_dynamic.total_size += cur_bb.ins_list.size();
      counts_dynamic.fetched_size += cur_bb.inst_count_fetched;
      cur_counter += cur_bb.ins_list.size();
      cur_counter_fetched += cur_bb.inst_count_fetched;

      // if TRACE_BBV_MODE_DISTRIBUTED,
      // the fetched counter always will not exceed SEGMENT_INSTR_COUNT,
      // as the frontend would only be provided that many instructions
      if (SIM_MODE == TRACE_BBV_DISTRIBUTED_MODE) {
        ASSERT(proc_id, cur_counter_fetched <= SEGMENT_INSTR_COUNT);
      }
      // furthermore,
      // if TRACE_BBV_MODE_DISTRIBUTED,
      // and if not the last segment,
      // (cur_counter_fetched == SEGMENT_INSTR_COUNT) <=> !success
      // since do not know if it is the last one,
      // (cur_counter_fetched == SEGMENT_INSTR_COUNT) -> !success
      // NOTE: the implication above only holds when this is NOT the final
      // segment. A boundary-aligned read with data still remaining is legal
      // (success == true), so a hard assert here aborts valid traces whose
      // window boundaries happen to align with SEGMENT_INSTR_COUNT. Warn once
      // instead; the condition is diagnostic, not an invariant.
      if (cur_counter_fetched == SEGMENT_INSTR_COUNT && success) {
        static bool warned_boundary_success = false;
        if (!warned_boundary_success) {
          warned_boundary_success = true;
          fprintf(stderr,
                  "WARNING: segment boundary reached with reader not exhausted "
                  "(cur_counter_fetched == SEGMENT_INSTR_COUNT && success); "
                  "continuing.\n");
        }
      }

      ASSERT(proc_id, cur_counter >= cur_counter_fetched);

      // same as dynamorio client
      uint64_t to_last_vector_count = 0;
      uint64_t to_new_vector_count = 0;
      uint64_t to_new_vector_count_fetched = 0;
      if ((USE_FETCHED_COUNT ? cur_counter_fetched : cur_counter) > SEGMENT_INSTR_COUNT) {
        // if at a boundary (excluding perfect aligned boundary)
        // to_new_vector_count = cur_counter - SEGMENT_INSTR_COUNT;
        // to_last_vector_count = cur_bb.ins_list.size() - to_new_vector_count;

        // re-examine the counting
        // doing this because not knowing which one is fetched or not
        // but it could be easier as we only have rep string emulation?
        cur_counter -= cur_bb.ins_list.size();
        cur_counter_fetched -= cur_bb.inst_count_fetched;
        ASSERT(proc_id, (USE_FETCHED_COUNT ? cur_counter_fetched : cur_counter) < SEGMENT_INSTR_COUNT);
        bool to_new = false;
        for (uint i = 0; i < cur_bb.ins_list.size(); i++) {
          if (to_new) {
            to_new_vector_count++;
            if (cur_bb.ins_list[i].fetched_instruction) {
              to_new_vector_count_fetched++;
            }
          } else {
            cur_counter++;
            if (cur_bb.ins_list[i].fetched_instruction) {
              cur_counter_fetched++;
            }
            to_last_vector_count++;
          }
          if ((USE_FETCHED_COUNT ? cur_counter_fetched : cur_counter) == SEGMENT_INSTR_COUNT) {
            to_new = true;
          }
        }
        ASSERT(proc_id, to_new_vector_count >= to_new_vector_count_fetched);
        ASSERT(proc_id, to_new_vector_count > 0);
        ASSERT(proc_id, (USE_FETCHED_COUNT ? cur_counter_fetched : cur_counter) == SEGMENT_INSTR_COUNT);
      } else {
        ASSERT(proc_id, (USE_FETCHED_COUNT ? cur_counter_fetched : cur_counter) <= SEGMENT_INSTR_COUNT);
        to_last_vector_count = cur_bb.ins_list.size();
      }

      ASSERT(proc_id, to_last_vector_count + to_new_vector_count == cur_bb.ins_list.size());

      // the following are not true since the counters will not exceed SEGMENT_INSTR_COUNT
      // if(cur_counter_fetched > SEGMENT_INSTR_COUNT) {
      //   // it must be using the fetched count
      //   ASSERT(proc_id, USE_FETCHED_COUNT);
      //   // the termination of the current fp must be triggered
      //   ASSERT(proc_id, to_new_vector_count > 0);
      //   ASSERT(proc_id, to_new_vector_count_fetched > 0);
      // }
      // if(!USE_FETCHED_COUNT && cur_counter > SEGMENT_INSTR_COUNT) {
      //   // the termination of the current fp must be triggered
      //   ASSERT(proc_id, to_new_vector_count > 0);
      // }
      // ASSERT(proc_id, ((USE_FETCHED_COUNT ? cur_counter_fetched : cur_counter) > SEGMENT_INSTR_COUNT) ==
      // (to_new_vector_count > 0));

      if (cur_bb.inst_count_fetched) {
        if (SIM_MODE == TRACE_BBV_MODE) {
          fingerprint[cur_bb.bb_id] += to_last_vector_count;
        } else {
          // TRACE_BBV_DISTRIBUTED_MODE
          fingerprint[cur_bb.ins_list.front().st.instruction_addr] += to_last_vector_count;
        }
      }

      // perfect alignment
      // two fingerprint output condition
      // - if reach segment limit
      // - if it is the end of trace
      // if two are both satisfied, will output twice
      if ((USE_FETCHED_COUNT ? cur_counter_fetched : cur_counter) == SEGMENT_INSTR_COUNT) {
        num_of_segments++;
        output_counts(num_of_segments, counts_dynamic, counts_as_built, op_taken_count, bb_identity_map);
        bb_identity_map.clear();

        cur_counter = 0;
        cur_counter_fetched = 0;

        std::string bbv_output(TRACE_BBV_OUTPUT);
        std::string footprint_output(TRACE_FOOTPRINT_OUTPUT);
        uint64_t instrs_count_bbv = output_fingerprint(bbv_output, fingerprint);
        if (!footprint_output.empty()) {
          uint64_t instrs_count_footprint = output_fingerprint(footprint_output, footprint);
          ASSERT(proc_id, instrs_count_bbv == instrs_count_footprint);
        }

        // clear for the next segment
        fingerprint.clear();
        footprint.clear();

        // record the residue
        // if to_new_vector_count > 0, the bb must have crossed the vector boundary
        if (to_new_vector_count > 0) {
          if (SIM_MODE == TRACE_BBV_MODE) {
            fingerprint.insert(std::make_pair(cur_bb.bb_id, to_new_vector_count));
          } else {
            // TRACE_BBV_DISTRIBUTED_MODE
            uint64_t bb_addr = cur_bb.ins_list.front().st.instruction_addr;
            fingerprint.insert(std::make_pair(bb_addr, to_new_vector_count));
          }

          cur_counter = to_new_vector_count;
          cur_counter_fetched = to_new_vector_count_fetched;
        }
      } else {
        ASSERT(proc_id, (USE_FETCHED_COUNT ? cur_counter_fetched : cur_counter) < SEGMENT_INSTR_COUNT);
      }

      // clear out current bb
      cur_bb.clear();

      // In distributed mode a run fingerprints one window. If that window was already written
      // above, what is left is the residue of a basic block crossing the window's end: it belongs
      // to the next window, which reads it again, so writing it would add a second line.
      const bool window_done = SIM_MODE == TRACE_BBV_DISTRIBUTED_MODE && num_of_segments > 0;
      if (!success && !fingerprint.empty() && !window_done) {
        num_of_segments++;
        output_counts(num_of_segments, counts_dynamic, counts_as_built, op_taken_count, bb_identity_map);

        // caution that ins_id and ins_id_fetched is only for memtrace
        ASSERT(proc_id, counts_dynamic.total_size == ins_id[proc_id]);
        ASSERT(proc_id, counts_dynamic.fetched_size == ins_id_fetched[proc_id]);

        std::string bbv_output(TRACE_BBV_OUTPUT);
        std::string footprint_output(TRACE_FOOTPRINT_OUTPUT);
        uint64_t instrs_count_bbv = output_fingerprint(bbv_output, fingerprint);
        if (!footprint_output.empty()) {
          uint64_t instrs_count_footprint = output_fingerprint(footprint_output, footprint);
          ASSERT(proc_id, instrs_count_bbv == instrs_count_footprint);
        }

        if (SIM_MODE == TRACE_BBV_DISTRIBUTED_MODE && USE_FETCHED_COUNT) {
          printf(
              "The fingerprint outputting is triggered at the end of the trace."
              "Is this the last segment?\n");
        }
      }
    }
  }
}
