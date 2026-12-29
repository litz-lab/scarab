/* Copyright 2024 Litz Lab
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
 * File         : ft.h
 * Author       : Mingsheng Xu, Yuanpeng Liao
 * Date         :
 * Description  : Fetch Target (FT) class header
 ***************************************************************************************/

#ifndef __FT_H__
#define __FT_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include "ft_info.h"
#include "op.h"

// Forward declare FT as an opaque struct for C
typedef struct FT FT;

enum FT_Event {
  FT_EVENT_NONE,
  FT_EVENT_MISPREDICT,
  FT_EVENT_FETCH_BARRIER,
  FT_EVENT_OFFPATH_TAKEN_REDIRECT,
  FT_EVENT_BUILD_FAIL
  // ... add more as needed
};

typedef enum FT_Event FT_Event;

struct FT_PredictResult {
  uint64_t index;
  FT_Event event;
  Op* op;          // Optionally, if DFE needs to know which op
  Addr pred_addr;  // Optionally, if DFE needs the predicted address
};

// C-compatible API
bool ft_can_fetch_op(FT* ft);
Op* ft_fetch_op(FT* ft);
FT_Info ft_get_ft_info(FT* ft);
uns ft_tlb_asid(FT* ft);
uns64 ft_demand_bytes(FT* ft);
/* An FT is an on-path prefix and an optional off-path suffix: is any of its ops off-path? */
bool ft_is_off_path(FT* ft);
bool ft_recovery_addr_is_consecutive(FT* ft, Addr next_start);
Addr ft_last_op_addr(FT* ft);
void assert_ft_after_recovery(uns8 proc_id, Op* op, Addr recovery_fetch_addr);
void ft_free_op(Op* op);

/* Functional warmup (--warmup) builds on-path FTs one op at a time, so it can stop at an exact
   instruction count; FT::build only stops at the end of an FT. The ops' parent FT is what the
   branch predictors and BTB read, as in simulation. */
FT* ft_warmup_alloc(uns proc_id);
void ft_warmup_add_op(FT* ft, Op* op);  // as FT::build adds an on-path op
bool ft_warmup_ended(FT* ft);           // the op just added ends the FT
void ft_warmup_finish(FT* ft);          // the FT is complete (or cut at the warmup end): fill its info
void ft_warmup_free(FT* ft);            // frees the FT and its ops
/* Once a core's first branch has been warmed, warmup gives each op one empty FT as its parent
   instead of building FTs: in warmup only the predictors' bp_id and the block BTB's very first
   index (the start of the FT holding the core's first branch, a real FT) read the parent FT. */
void ft_warmup_attach_op(FT* ft, Op* op);  // ft_warmup_add_op without adding the op to the FT
void ft_warmup_free_empty(FT* ft);         // returns an FT that never held ops to the pool

#ifdef __cplusplus
}  // extern "C"
#endif

#ifdef __cplusplus

// C++-only includes
#include <functional>
#include <set>
#include <vector>

#include "globals/global_defs.h"
#include "globals/global_types.h"

#include "uop_cache.h"

// Matches the C-visible `typedef struct Decoupled_FE Decoupled_FE;` above.
struct Decoupled_FE;

// operator== for FT_Info_Static
inline bool operator==(const FT_Info_Static& a, const FT_Info_Static& b) {
  return a.start == b.start && a.length == b.length && a.n_uops == b.n_uops;
}

// operator< for FT_Info_Static (used for map key comparison)
inline bool operator<(const FT_Info_Static& a, const FT_Info_Static& b) {
  return std::tie(a.start, a.length, a.n_uops) < std::tie(b.start, b.length, b.n_uops);
}

// C++ definition. Declared as `struct` to match the C-visible
// `typedef struct FT FT;` forward declaration above; semantically identical
// to `class` since the definition uses explicit access specifiers.
struct FT {
 public:
  FT() = default;  // only used as the reset template in reinit()
  FT(uns _proc_id, uns _bp_id);
  FT& operator=(const FT&) = default;
  ~FT();
  void add_op(Op* op);
  bool can_fetch_op();
  Op* fetch_op();
  FT_Info get_ft_info() const;

  std::vector<Op*>& get_ops();

  /* kept as friend so that it can access FT internals like ops and op_pos */
  friend void generate_uop_cache_data_from_FT(FT* ft, std::vector<Uop_Cache_Data>& out);
  friend void ft_free_op(Op* op);
  friend void ft_warmup_finish(FT* ft);  // calls generate_ft_info()
  friend void ft_warmup_free_empty(FT* ft);

  // Change return type to FT_BuildResult
  FT_Event build(std::function<bool(uns8, uns8)> can_fetch_op_fn, std::function<bool(uns8, uns8, Op*)> fetch_op_fn,
                 bool off_path, bool conf_off_path, std::function<uint64_t()> get_next_op_id_fn,
                 bool collect_stats = true);
  void remove_op_after_exec_recover();

  FT_PredictResult predict_ft();
  std::pair<FT*, FT*> extract_off_path_ft(uns split_index);

  Op* get_last_op() const;
  Op* get_first_op() const;
  Addr get_start_addr() const;
  bool is_consecutive(const FT& previous_ft) const;
  bool has_unread_ops() const { return ops.size() - op_pos != 0; }
  bool ended_by_exit() const { return ft_info.dynamic_info.ended_by == FT_APP_EXIT; }
  bool ended() const { return ft_info.dynamic_info.ended_by != FT_NOT_ENDED; }  // Check if FT is properly ended
  bool get_first_op_off_path() const { return ft_info.dynamic_info.first_op_off_path; }
  bool get_contains_fake_nop() const { return ft_info.dynamic_info.contains_fake_nop; }
  bool get_length() const { return ft_info.static_info.length; }
  uint64_t get_op_pos() const { return op_pos; }
  void set_prebuilt(bool val) { is_prebuilt = val; }
  bool get_is_prebuilt() const { return is_prebuilt; }
  uns get_bp_id() const { return bp_id; }

  std::set<Addr> get_pcs();

  FT_Ended_By get_end_reason() const;
  void clear_recovery_info();

 private:
  uns proc_id = 0;
  uns bp_id = 0;
  uint64_t op_pos = 0;
  FT_Info ft_info = {};
  bool is_prebuilt = false;
  uns rep_iters = 0;  // iterations of the REP the last added instruction belongs to (1 if not a repeat)
  std::vector<Op*> ops = {};
  Dynamic_Inst* building_dyn_inst = nullptr;  // macro instance currently being grouped in add_op
  FT* pool_next = nullptr;                    // pool free-list link (valid only while recycled)
  void reinit(uns _proc_id, uns _bp_id);      // reset to the just-constructed state, keeping ops' capacity
  void release_ops();                         // free the ops this FT owns (shared by ~FT and the pool)
  FT_Event predict_op_ft_event(Op* op, Bp_Pred_Level pred_level);
  void generate_ft_info();
  // Common helper used by recovery/exec-recovery trimming paths.
  // Only touches unread ops [op_pos, end) from the back (youngest first).
  void trim_unread_tail(const std::function<bool(Op*)>& should_remove);
  friend struct Decoupled_FE;
  friend FT* alloc_ft(uns proc_id, uns bp_id);
  friend void free_ft(FT* ft);
};

/* One FT is built per fetch target -- on gcc_r that is roughly one per two simulated instructions,
   most of them off path -- so allocating an FT and growing its ops vector was a large share of the
   simulator's malloc traffic. FTs are recycled through a free list instead: the vector keeps its
   capacity across uses, so a warmed-up pool allocates nothing per FT. */
FT* alloc_ft(uns proc_id, uns bp_id);
void free_ft(FT* ft);

/* A recycled FT has to come back in the same state a fresh one would be in, and a hand-written
   reset silently goes stale the moment someone adds a member -- the failure mode being stale state
   leaking into the next FT, which shows up as drift rather than as a crash. reinit() therefore lets
   the compiler do it (assign from a default-constructed FT) and only names what is deliberately
   carried over, and this check fails the build if the layout changes so the carried-over list gets
   re-examined. */
static_assert(sizeof(FT) == 120, "FT layout changed -- re-check what FT::reinit() carries over");

#endif  // __cplusplus

#endif  // __FT_H__
