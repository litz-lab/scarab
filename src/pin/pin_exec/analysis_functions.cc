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

#include "analysis_functions.h"

#include <map>
#include <sys/mman.h>
#include <unordered_set>

#include "../pin_lib/decoder.h"
#include "../pin_lib/gather_scatter_addresses.h"
#include "../pin_lib/x86_decoder.h"

#include "main_loop.h"
// 256 bytes, safe for any realistic cache line size
static const ADDRINT DUMMY_NOP_BASE = (ADDRINT)0x100;

UINT64 wrongpath_blocks[WPNM_NUM_REASONS];

// Images the app loaded (low -> high). PIN never reports its own or the tool's, so no wrong path runs them.
static std::map<ADDRINT, ADDRINT> app_images;
void app_image_load(IMG img, void*) {
  app_images[IMG_LowAddress(img)] = IMG_HighAddress(img);
}
void app_image_unload(IMG img, void*) {
  app_images.erase(IMG_LowAddress(img));
}
static bool in_app_image(ADDRINT addr) {
  auto it = app_images.upper_bound(addr);
  return it != app_images.begin() && addr <= std::prev(it)->second;
}

static bool ends_trace(const xed_decoded_inst_t* xedd) {
  switch (xed_decoded_inst_get_category(xedd)) {
    case XED_CATEGORY_UNCOND_BR:
    case XED_CATEGORY_CALL:
    case XED_CATEGORY_RET:
    case XED_CATEGORY_SYSCALL:
    case XED_CATEGORY_SYSTEM:
    case XED_CATEGORY_INTERRUPT:
      return true;
    default:
      return false;
  }
}

// The wrong path runs code PIN and scarab can run: on a mapped executable page of an app image, decoding for the host's
// ISA (PIN raises SIGILL on undecodable bytes before any analysis call), and neither a far transfer, IRET,
// system/interrupt/IO instruction nor one without a scarab op type. Addresses that passed are remembered.
static Wrongpath_Nop_Mode_Reason wrongpath_reason(ADDRINT addr) {
  static std::unordered_set<ADDRINT> runnable;
  addr = ADDR_MASK(addr);
  if (runnable.count(addr))
    return WPNM_NOT_IN_WPNM;
  Wrongpath_Nop_Mode_Reason reason = WPNM_NOT_IN_WPNM;
  pageTableEntryStruct* entry;
  UINT8 bytes[XED_MAX_INSTRUCTION_BYTES];
  xed_decoded_inst_t xedd;
  auto decodes = [&bytes, &xedd](ADDRINT a) {
    xed_decoded_inst_zero(&xedd);
    xed_decoded_inst_set_mode(&xedd, XED_MACHINE_MODE_LONG_64, XED_ADDRESS_WIDTH_64b);
    xed_decoded_inst_set_input_chip(&xedd, XED_CHIP_SAPPHIRE_RAPIDS);
    const size_t n = PIN_SafeCopy(bytes, (void*)a, sizeof(bytes));
    return n && xed_decode(&xedd, bytes, (unsigned)n) == XED_ERROR_NONE;
  };
  auto fetchable = [&entry](ADDRINT a) {  // /proc maps 'x'
    return in_app_image(a) && page_table->get_entry(a, &entry) && (entry->permissions & 1);
  };
  if (!fetchable(addr)) {
    reason = WPNM_REASON_WRONG_PATH_UNMAPPED;
  } else if (!decodes(addr)) {
    reason = WPNM_REASON_WRONG_PATH_UNDECODABLE;
  } else if (!fetchable(addr + xed_decoded_inst_get_length(&xedd) - 1)) {  // ends on the next page
    reason = WPNM_REASON_WRONG_PATH_UNMAPPED;
  } else {
    const xed_category_enum_t cat = xed_decoded_inst_get_category(&xedd);
    if (xed_decoded_inst_get_attribute(&xedd, XED_ATTRIBUTE_FAR_XFER) ||
        xed_decoded_inst_get_attribute(&xedd, XED_ATTRIBUTE_RING0) || cat == XED_CATEGORY_SYSTEM ||
        cat == XED_CATEGORY_INTERRUPT || cat == XED_CATEGORY_IO || cat == XED_CATEGORY_IOSTRINGOP ||
        iclass_to_scarab(xed_decoded_inst_get_iclass(&xedd)).opcode == OP_INV)
      reason = WPNM_REASON_WRONG_PATH_UNSUPPORTED;
    // PIN compiles the trace (past conditional branches, up to an unconditional transfer) before running any of
    // it, and asserts translating a 32-bit IRET: no IRET may follow in the trace
    for (ADDRINT a = addr + xed_decoded_inst_get_length(&xedd); reason == WPNM_NOT_IN_WPNM && !ends_trace(&xedd);
         a += xed_decoded_inst_get_length(&xedd)) {
      if (!fetchable(a) || !decodes(a))  // PIN ends the trace here
        break;
      const xed_iclass_enum_t ic = xed_decoded_inst_get_iclass(&xedd);
      if (ic == XED_ICLASS_IRET || ic == XED_ICLASS_IRETD || ic == XED_ICLASS_IRETQ)
        reason = WPNM_REASON_WRONG_PATH_UNSUPPORTED;
    }
  }
  if (reason == WPNM_NOT_IN_WPNM)
    runnable.insert(addr);
  return reason;
}

Wrongpath_Nop_Mode_Reason wrongpath_block(ADDRINT addr) {
  const Wrongpath_Nop_Mode_Reason reason = wrongpath_reason(addr);
  if (reason != WPNM_NOT_IN_WPNM)
    wrongpath_blocks[reason]++;
  return reason;
}

// A control-flow target in memory as the instruction reads it: on the wrong path wrongpath_mem_ea sends a read the app
// cannot make to a zero page. 0 (unmapped) if unreadable.
static ADDRINT read_cf_target(ADDRINT ea, UINT32 size) {
  ADDRINT target = 0;
  if (!on_wrongpath || wrongpath_access_ok(ea, size, false))
    PIN_SafeCopy(&target, (void*)ea, size);
  return target;
}

static CONTEXT blocked_cf_ctxt;
static ADDRINT dbg_bcf_ea, dbg_bcf_target, dbg_chk_ea, dbg_chk_target;
static UINT64 dbg_bcf_uid, dbg_chk_uid = ~0ull;
static int dbg_bcf_mem, dbg_chk_kind, dbg_chk_size, dbg_chk_taken;
static bool blocked_cf_pending;
static INT32 blocked_cf_sp_delta;
static ADDRINT blocked_cf_push;

// A wrong-path branch to code that cannot run enters WPNM unexecuted; keep its context so that a redirect
// to a runnable target can still resume after it (redirect_to_inst). The test runs first so that PIN builds
// the context only for such a branch.
ADDRINT blocked_cf(ADDRINT target, BOOL target_in_mem, BOOL taken) {
  if (!on_wrongpath || fast_forward_count || !taken)
    return 0;
  dbg_bcf_ea = target;
  dbg_bcf_mem = target_in_mem;
  if (target_in_mem)
    target = read_cf_target(target, sizeof(target));
  dbg_bcf_target = target;
  dbg_bcf_uid = uid_ctr;
  return wrongpath_reason(target) != WPNM_NOT_IN_WPNM;
}

void capture_blocked_cf(const CONTEXT* ctxt, ADDRINT sp_delta, ADDRINT push) {
  PIN_SaveContext(ctxt, &blocked_cf_ctxt);
  blocked_cf_pending = true;
  blocked_cf_sp_delta = (INT32)sp_delta;
  blocked_cf_push = push;
}

UINT64 wrongpath_resteers;
static bool wrongpath_store_resteered;  // this instruction's stores went through wrongpath_mem_ea

void clear_blocked_cf() {
  blocked_cf_pending = false;
  wrongpath_store_resteered = false;  // a redirect drops the instruction before finish_before_ins_all
}

bool wrongpath_access_ok(ADDRINT ea, UINT32 size, BOOL write) {
  const UINT8 perm = write ? 2 : 4;  // /proc maps 'w' / 'r'
  pageTableEntryStruct *first, *last;
  return page_table->get_entry(ea, &first) && (first->permissions & perm) &&
         page_table->get_entry(ea + size - 1, &last) && (last->permissions & perm) &&
         (!write || (first->writtenToOnRightPath && last->writtenToOnRightPath));
}

ADDRINT wrongpath_mem_ea(ADDRINT ea, UINT32 size, BOOL write) {
  // two pages each: a page offset plus an access of up to a page
  static void* const zeros = mmap(NULL, 2 * 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  static void* const sink = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  wrongpath_store_resteered |= write;
  if (wrongpath_access_ok(ea, size, write))
    return ea;
  wrongpath_resteers++;
  return (ADDRINT)(write ? sink : zeros) + (ea & 4095);
}

#define ENABLE_HYPER_FF_HEARTBEAT
void PIN_FAST_ANALYSIS_CALL docount(UINT32 c) {
  int64_t temp = hyper_fast_forward_count - c;
  // Saturating subtract: temp &= -(temp <= hyper_fast_forward_count);
  hyper_fast_forward_count = temp;

#ifdef ENABLE_HYPER_FF_HEARTBEAT
  total_ff_count += c;
  if(!(total_ff_count & 0x7FFFFFF0)) {
    *out << "Hyper FF Heartbeat: inst_count=" << total_ff_count << " ("
         << setprecision(2)
         << (100.0 *
             (orig_hyper_fast_forward_count - hyper_fast_forward_count)) /
              orig_hyper_fast_forward_count
         << "%)" << endl;
  }
#endif

  if(hyper_fast_forward_count <= 0) {
    if (!hyper_ff)
      return;
    hyper_ff = false;
    prior_rep_eip = 0;
    *out << "Exiting Hyper Fast Forward Mode." << endl;

    if(hyper_fast_forward_delta > 0) {
      fast_forward_count += (hyper_fast_forward_count +
                             hyper_fast_forward_delta);
      if(fast_forward_count > 0) {
        *out << "Entering Fast Forward Mode: " << fast_forward_count
             << " ins remaining" << endl;
      }
    }
    PIN_RemoveInstrumentation();
  }
}

#if defined(TARGET_IA32E)
#define EXIT_SYSCALL_NUM1 231
#define EXIT_SYSCALL_NUM2 60
#else
#define EXIT_SYSCALL_NUM1 1
#define EXIT_SYSCALL_NUM2 1
#endif

void process_syscall(ADDRINT ip, ADDRINT num, ADDRINT arg0, ADDRINT arg1,
                     ADDRINT arg2, ADDRINT arg3, ADDRINT arg4, ADDRINT arg5,
                     CONTEXT* ctxt, bool real_syscall) {
  if(!fast_forward_count) {
    pending_syscall = true;
    if(real_syscall &&
       ((EXIT_SYSCALL_NUM1 == num) || (EXIT_SYSCALL_NUM2 == num))) {
      exit_syscall_found = true;
    }

    next_eip = ADDR_MASK(next_eip);

    checkpoints.append_to_cir_buf();
    checkpoints.get_tail().init(uid_ctr, false, on_wrongpath,
                                on_wrongpath_nop_mode, next_eip, 0);
#ifndef ASSUME_PERFECT
    save_context(ctxt, CTXT_PRE);
#endif
    // Because syscalls uniquely are sent to scarab BEFORE their execution,
    // we do NOT update the global uid_ctr until the syscall compressed_op
    // is actually created and buffered for sending.

    main_loop();
    if (redirect_pending)
      return;
    finish_before_ins_all(true);
  }
}

void save_context(const CONTEXT* ctxt, CtxtKind kind) {
  PIN_SaveContext(ctxt, checkpoints.get_tail().ctxt_buf());
  checkpoints.get_tail().ctxt_kind = kind;
}

void save_branch_context(const CONTEXT* ctxt) {
  if (fast_forward_count)
    return;
  ASSERTM(0, checkpoints.get_tail().uid == uid_ctr - 1, "Branch checkpoint is not the tail (uid=%" PRIu64 ")\n",
          uid_ctr);
#ifndef ASSUME_PERFECT
  save_context(ctxt, CTXT_POST);
#endif
}

ADDRINT rightpath_exc_pending() {
  return !fast_forward_count && seen_rightpath_exc_mode;
}

void handle_rightpath_exc(const CONTEXT* ctxt) {
  add_right_path_exec_br(ctxt);
  seen_rightpath_exc_mode = false;
  saved_excp_eip = 0;
}

void check_if_region_written_to(ADDRINT write_addr) {
  pageTableEntryStruct* p_entry = NULL;
  if(on_wrongpath) {
    if (wrongpath_store_resteered)
      return;
    if(page_table->get_entry(write_addr, &p_entry)) {
      if(!p_entry->writtenToOnRightPath) {
        if(p_entry->permissions & 2) {
          // here is where we detect it's a wrong path
          // write to a previously unwritten region
          on_wrongpath_nop_mode = true;
          wrongpath_nop_mode_reason =
            WPNM_REASON_WRONG_PATH_STORE_TO_NEW_REGION;
        }
      }
    } else {
      // not in the table: mapped after the last snapshot (e.g. PIN's own heap)
      on_wrongpath_nop_mode = true;
      wrongpath_nop_mode_reason = WPNM_REASON_WRONG_PATH_STORE_TO_NEW_REGION;
    }
  } else {
    bool hitInPageTable = page_table->get_entry(write_addr, &p_entry);
    if(!hitInPageTable) {
      pageTableStruct* new_page_table = new pageTableStruct();
      update_page_table(new_page_table);

      hitInPageTable = new_page_table->get_entry(write_addr, &p_entry);
      // some applications like gcc will store to an unmapped address on the
      // right path, so we will not hit

      // check if each new entry has overlapping entries in the old page_table
      for(auto new_entry = new_page_table->entries.begin();
          new_entry != new_page_table->entries.end(); ++new_entry) {
        bool foundOverlapping = false;
        bool allWrittenTo     = true;
        bool allPathsMatch    = true;

        auto overlapping_old_entries = equal_range(
          page_table->entries.begin(), page_table->entries.end(), *new_entry);

        for(auto old_entry = overlapping_old_entries.first;
            old_entry != overlapping_old_entries.second; ++old_entry) {
          foundOverlapping = true;

          allWrittenTo &= old_entry->writtenToOnRightPath;
          allPathsMatch &= (new_entry->path == old_entry->path);
        }

        if(foundOverlapping && allWrittenTo && allPathsMatch) {
          new_entry->writtenToOnRightPath = true;
        }
      }

      delete page_table;
      page_table = new_page_table;
    }

    if(hitInPageTable) {
      p_entry->writtenToOnRightPath = true;
    }
  }
}

void save_mem(ADDRINT write_addr, UINT32 write_size, UINT write_index) {
#ifndef ASSUME_PERFECT
  write_addr = ADDR_MASK(write_addr);

  check_if_region_written_to(write_addr);
  // write_addr is the store's own address (IARG_MEMORYWRITE_EA): one sent to the sink must not be undone there
  if (on_wrongpath && wrongpath_store_resteered && !wrongpath_access_ok(write_addr, write_size, true))
    write_size = 0;

  checkpoints.get_tail().mem_state_list[write_index].init(write_addr,
                                                          write_size);
  PIN_SafeCopy(checkpoints.get_tail().mem_state_list[write_index].mem_data_ptr, (void*)write_addr, write_size);
#endif
}

void finish_before_ins_all(bool from_syscall) {
  entered_wpnm = false;
  wrongpath_store_resteered = false;
  if (blocked_cf_pending) {
    blocked_cf_pending = false;
    if (!on_wrongpath_nop_mode)
      *out << "DBG_BCF ea=" << hex << dbg_bcf_ea << " mem=" << dbg_bcf_mem << " target=" << dbg_bcf_target
           << " bcf_uid=" << dec << dbg_bcf_uid << " | chk_uid=" << dbg_chk_uid << " kind=" << dbg_chk_kind
           << " ea=" << hex << dbg_chk_ea << " size=" << dec << dbg_chk_size << " taken=" << dbg_chk_taken
           << " target=" << hex << dbg_chk_target << dec << " reason_now=" << wrongpath_reason(dbg_chk_target)
           << " uid_ctr=" << uid_ctr << " pc=" << hex << pin_decoder_get_latest_inst()->st.instruction_addr << dec
           << " cf=" << (int)pin_decoder_get_latest_inst()->st.cf_type << " on_wp=" << on_wrongpath << endl;
    ASSERTM(0, on_wrongpath_nop_mode, "Blocked branch at uid %" PRIu64 " did not enter WPNM\n", uid_ctr - 1);
    ProcState& tail = checkpoints.get_tail();
    PIN_SaveContext(&blocked_cf_ctxt, tail.ctxt_buf());
    tail.ctxt_kind = CTXT_PRE;
    tail.blocked_cf = true;
    tail.cf_sp_delta = blocked_cf_sp_delta;
    tail.cf_push = blocked_cf_push;
  }
  // Entered WPNM in its own analysis call (e.g. a wrong-path store to an unwritten page): it never
  // executes, so recovering to it resumes in WPNM. (A syscall's checkpoint may already be retired here.)
  if (!from_syscall && on_wrongpath_nop_mode) {
    ProcState& tail = checkpoints.get_tail();
    if (!tail.wrongpath_nop_mode && tail.ctxt_kind == CTXT_NONE) {
      tail.wrongpath_nop_mode = true;
      tail.wpnm_eip = ADDR_MASK(next_eip);
    }
  }
  while(on_wrongpath_nop_mode) {
    entered_wpnm = true;
    DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
              "WPNM Curr uid=%" PRIu64 ", wrongpath=%d\n", uid_ctr,
              on_wrongpath);
    generate_dummy_nops = true;
    main_loop();
    if (redirect_pending)
      return;  // do_pending_redirect continues
    if(!wpnm_skip_ckp) {
      next_eip = ADDR_MASK(next_eip);

      checkpoints.append_to_cir_buf();
      checkpoints.get_tail().init(uid_ctr, false, on_wrongpath,
                                  on_wrongpath_nop_mode, next_eip, 0);
      uid_ctr++;
      next_eip = ADDR_MASK(next_eip + DUMMY_NOP_SIZE);
    }
    wpnm_skip_ckp = false;
  }
  if(entered_wpnm) {
    ASSERTM(0, false, "Entered WPNM, but did not recover (uid=%" PRIu64 ")\n",
            uid_ctr);
  }
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "Falling into application\n");
}

void add_right_path_exec_br(const CONTEXT* ctxt) {
  // Create dummy jmp
  ADDRINT eip;
  PIN_GetContextRegval(ctxt, REG_INST_PTR, (UINT8*)&eip);
  compressed_op cop = create_dummy_jump(saved_excp_next_eip, eip, 0);
  cop.inst_uid      = uid_ctr;
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "Prev EIPs %lx, %lx\n", saved_excp_eip, saved_excp_next_eip);
  DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
            "At EIP %" PRIx64 "\n", eip);

  // Mailbox will be empty as we clear it before a rightpath excpetion
  ASSERTM(0, !op_mailbox_full,
          "Expected empty mailbox for rightpath exception op @ %" PRIu64 ".\n",
          uid_ctr);

  // Insert in mailbox
  op_mailbox      = cop;
  op_mailbox_full = true;

  // Save checkpoint
  checkpoints.append_to_cir_buf();
  checkpoints.get_tail().init(uid_ctr, false, on_wrongpath,
                              on_wrongpath_nop_mode, next_eip, 0);
  uid_ctr++;
#ifndef ASSUME_PERFECT
  save_context(ctxt, CTXT_POST);
#endif
}

// The op is staged into op_mailbox at IPOINT_BEFORE, before its destination register values exist
// (they are produced only at IPOINT_AFTER, by create_compressed_op_after). Re-stage the mailbox here,
// after that, so the staged copy picks up the dst values directly -- no separate copy at send time.
// Inserted only for INS_IsValidForIpointAfter instructions; the op still waits for the next
// instruction to supply instruction_next_addr, and a faulting op (whose AFTER never runs) simply
// keeps its BEFORE snapshot, which the exception path already handles.
void after_ins_restage_op(ADDRINT iaddr) {
  if (fast_forward_count)
    return;
  if (op_mailbox_full && op_mailbox.st.instruction_addr == iaddr)
    op_mailbox = *pin_decoder_get_latest_inst();
}

void before_ins_no_mem(const CONTEXT* ctxt) {
  if(!fast_forward_count) {
    main_loop();
    if (redirect_pending)
      return;

    next_eip = ADDR_MASK(next_eip);

    checkpoints.append_to_cir_buf();
    checkpoints.get_tail().init(uid_ctr, false, on_wrongpath,
                                on_wrongpath_nop_mode, next_eip, 0);
    uid_ctr++;
#ifndef ASSUME_PERFECT
    if (ctxt)
      save_context(ctxt, CTXT_PRE);
#endif
    finish_before_ins_all(false);
  }
}

void before_ins_one_mem(const CONTEXT* ctxt, ADDRINT write_addr, UINT32 write_size) {
  write_addr = ADDR_MASK(write_addr);
  if(!fast_forward_count) {
    main_loop();
    if (redirect_pending)
      return;

    next_eip = ADDR_MASK(next_eip);

    checkpoints.append_to_cir_buf();
    checkpoints.get_tail().init(uid_ctr, false, on_wrongpath,
                                on_wrongpath_nop_mode, next_eip, 1);
    uid_ctr++;
#ifndef ASSUME_PERFECT
    if (ctxt)
      save_context(ctxt, CTXT_PRE);
#endif
    save_mem(write_addr, write_size, 0);
    finish_before_ins_all(false);
  }
}

void before_ins_multi_mem(const CONTEXT* ctxt, PIN_MULTI_MEM_ACCESS_INFO* mem_access_info_from_pin, bool is_scatter,
                          bool save_ctxt) {
  if(!fast_forward_count) {
    main_loop();
    if (redirect_pending)
      return;

    next_eip = ADDR_MASK(next_eip);

    UINT32                      numMemOps;
    vector<PIN_MEM_ACCESS_INFO> scatter_maskon_mem_access_info;

    if(is_scatter) {
      // don't care about stores in lanes that are disabled by k mask
      for(auto mem_access :
          get_gather_scatter_mem_access_infos_from_gather_scatter_info(
            ctxt, mem_access_info_from_pin)) {
        if(mem_access.maskOn) {
          scatter_maskon_mem_access_info.push_back(mem_access);
        }
      }
      numMemOps = scatter_maskon_mem_access_info.size();
    } else {
      numMemOps = mem_access_info_from_pin->numberOfMemops;
    }

    checkpoints.append_to_cir_buf();
    checkpoints.get_tail().init(uid_ctr, false, on_wrongpath,
                                on_wrongpath_nop_mode, next_eip, numMemOps);
    uid_ctr++;
#ifndef ASSUME_PERFECT
    if (save_ctxt)
      save_context(ctxt, CTXT_PRE);
#endif
    for(UINT32 i = 0; i < numMemOps; i++) {
      ADDRINT write_addr;
      UINT32  write_size;

      if(is_scatter) {
        ASSERTX(PIN_MEMOP_STORE == scatter_maskon_mem_access_info[i].memopType);
        ASSERTX(scatter_maskon_mem_access_info[i].maskOn);
        write_addr = ADDR_MASK(scatter_maskon_mem_access_info[i].memoryAddress);
        write_size = scatter_maskon_mem_access_info[i].bytesAccessed;
      } else {
        write_addr = ADDR_MASK(
          mem_access_info_from_pin->memop[i].memoryAddress);
        write_size = mem_access_info_from_pin->memop[i].bytesAccessed;
      }

      save_mem(write_addr, write_size, i);
    }
    finish_before_ins_all(false);
  }
}

void redirect(CONTEXT* ctx) {
  std::cout << "Inside redirect analysis\n";
  started = true;
  std::cout << "About to redirect to " << std::hex << start_rip << "\n";
  PIN_SetContextRegval(ctx, REG_INST_PTR, (const UINT8*)(&start_rip));
  PIN_RemoveInstrumentation();
  PIN_ExecuteAt(ctx);
}

void logging(ADDRINT n_eip, ADDRINT curr_eip, BOOL check_next_addr,
             BOOL taken) {
  static bool first = true;
  if(fast_forward_count) {
    if(!(fast_forward_count & 0xFFFFF)) {
      *out << "Heartbeat: Fast Forwarding (ins. remain=" << fast_forward_count
           << ")" << endl;
    }
    fast_forward_count -= !fast_forward_to_pin_start;
    total_ff_count++;

    if(first && fast_forward_count == 0) {
      first = false;
      *out << "Exiting Fast Forward mode: inst_count=" << total_ff_count
           << endl;
    }
  }

  n_eip    = ADDR_MASK(n_eip);
  next_eip = ADDR_MASK(n_eip);

  if(!fast_forward_count) {
    if(heartbeat_enabled && !(uid_ctr & 0x7FFFF)) {
      *out << "Heartbeat (uid=" << uid_ctr << ")" << endl;
    }

    if (on_wrongpath && check_next_addr && !taken) {
      if (const Wrongpath_Nop_Mode_Reason reason = wrongpath_block(n_eip)) {
        on_wrongpath_nop_mode = true;
        wrongpath_nop_mode_reason = reason;
      }
    }

    DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
              "Curr EIP=%" PRIx64 ", next EIP=%" PRIx64 ", Curr uid=%" PRIu64 ", wrongpath=%d, wpnm=%d\n",
              (uint64_t)curr_eip, (uint64_t)n_eip, uid_ctr, on_wrongpath, on_wrongpath_nop_mode);
  }
}

void check_ret_control_ins(ADDRINT read_addr, UINT32 read_size) {
  read_addr = ADDR_MASK(read_addr);
  if(!fast_forward_count) {
    ASSERTM(0, read_size <= 8,
            "RET pops more than 8 bytes off the stack as ESP: %" PRIx64
            ", size: %u\n",
            (uint64_t)read_addr, read_size);
#ifndef ASSUME_PERFECT
    ADDRINT target_addr = read_cf_target(read_addr, read_size);
    dbg_chk_uid = uid_ctr; dbg_chk_kind = 1; dbg_chk_ea = read_addr; dbg_chk_size = read_size; dbg_chk_target = target_addr;
    DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
              "Ret Control targetaddr=%" PRIx64 "\n", (uint64_t)target_addr);

    Wrongpath_Nop_Mode_Reason reason;
    if (on_wrongpath && (reason = wrongpath_block(target_addr))) {
      DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                "Entering from ret WPNM targetaddr=%" PRIx64 "\n",
                (uint64_t)target_addr);
      on_wrongpath_nop_mode     = true;
      wrongpath_nop_mode_reason = reason;
      target_addr = ADDR_MASK(target_addr);  // 48 bit canonical VA
      if(!target_addr) {
        next_eip = DUMMY_NOP_BASE;
      } else {
        next_eip = ADDR_MASK(target_addr);
        if (next_eip < DUMMY_NOP_BASE || next_eip > USER_SPACE_ADDR_MAX) {
          next_eip = DUMMY_NOP_BASE;
        }
      }
    }
#endif
  }
}

void check_nonret_control_ins(BOOL taken, ADDRINT target_addr) {
  target_addr = ADDR_MASK(target_addr);
  if (dbg_chk_uid != uid_ctr || dbg_chk_kind != 2) { dbg_chk_uid = uid_ctr; dbg_chk_kind = 3; dbg_chk_target = target_addr; }
  dbg_chk_taken = taken;
  if(!fast_forward_count) {
    DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
              "Non Ret Control targetaddr=%" PRIx64 "\n",
              (uint64_t)target_addr);
    Wrongpath_Nop_Mode_Reason reason;
    if (on_wrongpath && taken && (reason = wrongpath_block(target_addr))) {
      DBG_PRINT(uid_ctr, dbg_print_start_uid, dbg_print_end_uid,
                "Entering from nonret WPNM targetaddr=%" PRIx64 "\n",
                (uint64_t)target_addr);
      on_wrongpath_nop_mode     = true;
      wrongpath_nop_mode_reason = reason;
      target_addr = ADDR_MASK(target_addr);  // 48 bit canonical VA
      if(!target_addr) {
        next_eip = DUMMY_NOP_BASE;
      } else {
        next_eip = ADDR_MASK(target_addr);
        if (next_eip < DUMMY_NOP_BASE || next_eip > USER_SPACE_ADDR_MAX) {
          next_eip = DUMMY_NOP_BASE;
        }
      }
    }
  }
}

void check_nonret_control_mem_target(BOOL taken, ADDRINT addr, UINT32 ld_size) {
  addr = ADDR_MASK(addr);
  if(!fast_forward_count) {
    ADDRINT target_addr = 0;
#ifndef ASSUME_PERFECT
    if (ld_size == 8)
      target_addr = read_cf_target(addr, ld_size);
#endif
    dbg_chk_uid = uid_ctr; dbg_chk_kind = 2; dbg_chk_ea = addr; dbg_chk_size = ld_size; dbg_chk_target = target_addr;
    check_nonret_control_ins(taken, target_addr);
  }
}

void handle_scarab_marker(ADDRINT op) {
  switch(op) {
    case SCARAB_START:
      fast_forward_to_pin_start = (fast_forward_count = 0);
      break;
    case SCARAB_END:
      pending_magic_inst = SCARAB_END;
      break;
    default:
      *out << "Error: Found Scarab Marker that does not have known code."
           << endl;
  }
}

void PIN_FAST_ANALYSIS_CALL docount_rep(ADDRINT iaddr) {
  if (iaddr != prior_rep_eip) {
    docount(1);
    prior_rep_eip = iaddr;
  }
}
