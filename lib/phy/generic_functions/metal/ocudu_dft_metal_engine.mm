// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "ocudu_dft_metal_engine.h"
#include "ocudu_metal_lane_probe.h"

#include "ocudu_metal_burst.h"
#include "ocudu_metal_queue.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "ocudu/ocudulog/ocudulog.h"
#include "ocudu/phy/phy_pipeline_contract.h"
#include "ocudu/phy/phy_pipeline_report.h"
#include "ocudu/phy/phy_pipeline_crossings.h"
#include "ocudu/phy/phy_pipeline_grid_ready.h"

#include "ocudu/support/executors/ul_pipeline_probe.h"
#include "ocudu/support/macos_compat.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifndef OCUDU_DFT_METALLIB_PATH
#define OCUDU_DFT_METALLIB_PATH "ocudu_dft.metallib"
#endif

using namespace ocudu;

/// \brief P0-2's clock: the same one the lane probe and the estimator's lane clock read
/// (`std::chrono::steady_clock`, see ocudu_metal_lane_clock.h), named here so a token's hold is comparable
/// with the [ul_gpu_lane] series without this translation unit taking a dependency on that header.
using hold_clock = std::chrono::steady_clock;

namespace ocudu {
namespace metal {

namespace {

/// Transform slots covered by the input/output buffers (dft_processor_metal::max_batch).
static constexpr unsigned max_batch_slots = 16;

/// \name Q9-F4 (dev doc 6.30): the parameter blocks one dispatch binds, and the batched front end.
///
/// The layouts mirror the kernel's `grid_write_params` / `input_params` (ocudu_dft.metal) exactly, because
/// what the engine writes here is what the kernel reads: a per-element table when the dispatch carries
/// several transforms (`batch` > 1, the kernel's `pad` field) and a single block when it carries one.
///@{
struct dft_grid_write_block {
  uint32_t active;
  uint32_t nof_subc;
  uint32_t dst_offset;
  uint32_t map_offset;
  float    phase_re;
  float    phase_im;
  uint32_t apply_window;
  /// Kernel's `pad`: 0 = this dispatch carries ONE transform (the historical form), N > 1 = it carries N
  /// transforms, one threadgroup each, and both parameter blocks are tables of N entries indexed by the
  /// threadgroup's position in the grid.
  uint32_t batch;
};
static_assert(sizeof(dft_grid_write_block) == 8 * sizeof(uint32_t),
              "dft_grid_write_block must match the kernel's grid_write_params");

struct dft_input_block {
  uint32_t is_ci16;
  uint32_t offset;
  float    gain;
  uint32_t pad;
};
static_assert(sizeof(dft_input_block) == 4 * sizeof(uint32_t),
              "dft_input_block must match the kernel's input_params");
///@}

// ---- Process-wide dispatch/wait statistics (same accounting as the LDPC/MMSE engines) ----
// Compile-time debug aid (ENABLE_METAL_STATS=ON defines OCUDU_METAL_STATS); off by default
// with zero overhead. Reported at process exit.
/// \brief Q9-F4 (dev doc 6.30/6.31): what `OCUDU_DFT_BATCH_SYMBOLS` OVERRIDES, 0 meaning AUTO.
///
/// * **unset, or 0 -> AUTO**: the front end batches ONE SLOT's transforms, and how many that is comes from
///   the cell (`set_slot_symbols()`: 14 with a normal cyclic prefix, **12 with an extended one**). This is
///   the shipped default since the A/B measured `[ul_gpu_pipeline]` 2440 -> 1513/1497 us (-38%, the V1
///   criterion is <= 2150) with the hop's own command-buffer window down ~430 us, its input hold down 40%,
///   and no cost anywhere the contract can see (8/8, `cbs/lane` unchanged, 0 gaps).
/// * **1 -> the per-symbol CONTROL arm** (the historical one-dispatch-per-symbol), which an A/B leg must now
///   set explicitly.
/// * **N >= 2 -> an explicit cap** (diagnostic; clamped to max_batch_slots, the ring the transforms are
///   counted in and the setBytes budget).
///
/// WHY NOT A LITERAL 14 (user correction, dev doc 6.33): the mechanism's unit is one SLOT, and a slot does
/// not always carry 14 symbols - an extended cyclic prefix carries 12. A constant would be a claim about the
/// cell's numerology hidden inside the front end; taking the number from the caller that knows the slot keeps
/// "one slot, one dispatch" true by construction.
static unsigned front_end_batch_override()
{
  const char* env = std::getenv("OCUDU_DFT_BATCH_SYMBOLS");
  if (env == nullptr) {
    return 0; // AUTO
  }
  char*               end = nullptr;
  const unsigned long v   = std::strtoul(env, &end, 10);
  if ((end == env) || (*end != '\0')) {
    // Not a number: say so once and use AUTO, rather than silently reading it as the control arm (=0 is the
    // AUTO value, but "abc" is not a request for anything) - the same choice `grid_handover_armed()` makes.
    static bool warned = false;
    if (!warned) {
      warned = true;
      std::fprintf(stderr,
                   "[phy_pipeline] OCUDU_DFT_BATCH_SYMBOLS is not a number - using AUTO (one slot's own "
                   "symbol count). Use 1 for the per-symbol control arm.\n");
    }
    return 0;
  }
  if (v == 0ul) {
    return 0; // explicit AUTO
  }
  if (v == 1ul) {
    return 1; // the control arm
  }
  return (v > max_batch_slots) ? max_batch_slots : static_cast<unsigned>(v);
}

/// \brief How many transforms ONE dispatch may carry: the override, or (AUTO) one slot's own symbol count.
///
/// \param told_slot_symbols What the receiving chain said one slot carries (`set_slot_symbols()`), 0 when it
///        never said. **AUTO with no answer does NOT batch**: the unit is a slot, and a front end that was
///        never told how big a slot is has no basis for choosing a batch - inventing 14 here is exactly the
///        assumption dev doc 6.33 removed.
static unsigned front_end_batch_cap(unsigned told_slot_symbols)
{
  const unsigned forced = front_end_batch_override();
  if (forced != 0u) {
    return forced;
  }
  return (told_slot_symbols >= 2u) ? std::min(told_slot_symbols, max_batch_slots) : 1u;
}

#if defined(OCUDU_METAL_STATS)
struct dft_stats_t {
  std::atomic<uint64_t> commits{0};
  /// Transforms encoded. Equal to commits while every transform gets its own command buffer; larger
  /// once a block of them shares one (see begin_block()), which is why the contract check counts
  /// transforms and not commits.
  std::atomic<uint64_t> transforms{0};
  std::atomic<uint64_t> waits{0};
  /// Peak PIPELINE DEPTH: how many of the batch slots held an un-waited transform at once. Tracked by
  /// dft_stats_note_depth() from the engine's own slot_pending[] flags - never from commits minus waits,
  /// which grows without bound now that the wait policy does not wait for every transform.
  std::atomic<uint64_t> in_flight_max{0};
  /// Transforms whose input came straight from the radio's int16 buffer instead of the engine's
  /// float2 ring (see grid_write::time_samples). Zero means every transform is staging its input on
  /// the host - either the caller never asks for it, or the engine refused the samples and the
  /// caller fell back, which it warns about once.
  std::atomic<uint64_t> radio_inputs{0};
  /// \brief The subset of \c radio_inputs that read the radio's pages ZERO-COPY (the wrap succeeded).
  ///
  /// A DIAGNOSTIC, and the one that settles "which memory did the transforms actually read": `wrap_copies`
  /// cannot answer it (it counts EVERY wrap that fell back to a copy in this engine, the grid's and the
  /// engine's own tables included - two different units), and `radio_inputs` alone cannot either (it counts
  /// both routes). Read against the mode: the fused lane is expected to have `radio_zero_copy ==
  /// radio_inputs`, and an arm flown with OCUDU_DFT_STAGE_INPUT=1 is expected to have zero of them - that
  /// is exactly how leg p111 proved the (since withdrawn) cpu_gpu staging default had fired.
  std::atomic<uint64_t> radio_zero_copy{0};
  /// Wraps of this engine that could not be zero-copy and were staged instead (see wrap_buffer): the
  /// engine's own tables when they are not page aligned, or a caller's buffer the registry does not
  /// describe. Counted because a silent copy here is exactly how "the transform reads the radio
  /// buffer" stops being true without any counter saying so.
  std::atomic<uint64_t> wrap_copies{0};
  /// WHY a plain-route transform got a command buffer of its own (5.9.113). The plain route (`submit_at`)
  /// either joins an OPEN BLOCK - one command buffer per slot, which is the batching the block API exists
  /// for - or commits a buffer carrying just its own transform. Measuring which of the two happens, and
  /// whether the engine had even been told a slot, is what separates "nobody told the front end which slot
  /// these samples belong to" from "a block was open and the transform did not join it": two different
  /// defects with two different fixes, and no way to tell them apart from the commit count alone.
  std::atomic<uint64_t> plain_with_block{0};
  std::atomic<uint64_t> plain_without_block{0};
  /// Of the above, the ones submitted before any slot was ever told (see set_lane_slot()).
  ///
  /// MEASURED, and it settles an item that was open for two sessions (design document 5.9.99 -> 5.9.111 ->
  /// 5.9.119, leg s69-a12-n78 on the n78 cell): the plain route on a TDD cell is populated ENTIRELY by the
  /// PRACH demodulator's OWN engine instances, which are never told a lane slot, plus the one process-wide
  /// warm-up run() - `plain_without_block == plain_without_lane_slot == 12 x (radio frames) + 1`, the 12
  /// being PRACH format B4 (index 159: one occasion per 10 ms radio frame, 12 symbols each; the demodulator
  /// calls run() once per symbol). The puxch instance is told its slot BEFORE its first submit, so not one of
  /// its transforms can land in this bucket - and none does: every one of them rides the slot-grid-write
  /// route (`radio_inputs == handed x 14` on that leg, including the slots no hop ever claimed).
  ///
  /// So a large value here is NOT the coverage gap 5.9.99 once suspected, and it is not a defect to fix by
  /// "letting the hop-less UL slots into the block path": they are already there. Read it as "another engine
  /// instance is doing synchronous transforms by design" - and only a SMALL plain_without_lane_slot next to a
  /// large plain_without_block would mean a slotted front end failed to open its block.
  std::atomic<uint64_t> plain_without_lane_slot{0};
  /// Blocks HANDED OVER instead of committed (see release_block()). Zero on every run that does not arm
  /// OCUDU_DFT_RELEASE_BLOCK, which is what makes "the factory path never takes this route" a counter and
  /// not a reading of the code.
  std::atomic<uint64_t> released{0};
  /// wait_slot() calls that named a slot whose transform went out with a released block. A correctly
  /// wired release run reads 0 here: the host wait it removes is the point of the change, so a non-zero
  /// value is a wiring defect (the wait was skipped, and the caller's data may not be there yet).
  std::atomic<uint64_t> released_waits{0};
  /// Tokens the receiving chain attached to a block so its INPUT outlives the dispatches that read it, and
  /// how many of them have been released (see dft_metal_engine::retain_for_block()).
  ///
  /// READING RULE (measured 2026-09-23, milestone audit 5.9.120): `attached - released` is the number of
  /// tokens held by blocks STILL IN FLIGHT, not a leak - they are released by the adopting command
  /// buffer's completion handler, which runs on the GPU's clock, so any single reading of the pair is a
  /// snapshot. On the one leg whose build printed the pair every hop (s47-d1default, 884 prints) the gap
  /// OSCILLATES between 0 and 84 tokens (histogram 14:375, 28:114, 42:57, 56:292, 70:41, 84:4), with the
  /// same maximum in the first half of the run as in the second - a leak would grow monotonically with
  /// the hop count instead. So "the two must end equal" (this comment used to say exactly that) holds
  /// only when the shutdown happened to drain the pipeline: s62/s64b end 384846/384846 and 301658/301658
  /// (equal, nothing in flight), while s69 ends 368186/368200 (one slot in flight). The distinguishing
  /// number is therefore the MAXIMUM GAP over the run - printed next to the pair - and not the pair.
  std::atomic<uint64_t> keepalives{0};
  std::atomic<uint64_t> keepalives_released{0};
  /// Largest `keepalives - keepalives_released` seen at any attach: the in-flight high-water mark. A leak
  /// makes the gap grow without bound, so this is what tells "in flight" from "leaked" (see above).
  std::atomic<uint64_t> keepalives_in_flight_max{0};
  /// \name P2-E: WHEN the input tokens come back.
  ///
  /// The pair above says whether they come back; these three say from WHICH end of the command buffer, which
  /// is the whole of P2-E: with `OCUDU_DFT_RELEASE_TOKENS_EARLY=1` the block signals a shared event right
  /// after its last input-reading dispatch, and the tokens are released by that event instead of by the
  /// command buffer's completion - which on the fused lane is the END OF THE WHOLE HOP (design document
  /// 5.9.129 (2)), i.e. an input held for a span in which only its first dispatch reads it.
  ///
  /// `token_early_signals` counts the signals ENCODED, `token_sets_by_event` the sets the event actually
  /// released, `token_sets_by_complete` the sets a completion handler released instead. The last two make the
  /// mechanism readable on a leg: switch on with `by_event == 0` means the signal was encoded and never
  /// reached the tokens (a wiring defect the counters say out loud, instead of leaving it to the pool numbers
  /// to imply), while `by_event > 0` is the direct evidence that the release really moved to the front end.
  std::atomic<uint64_t> token_early_signals{0};
  std::atomic<uint64_t> token_sets_by_event{0};
  std::atomic<uint64_t> token_sets_by_complete{0};

  /// Q9-F4: what the receiving chain said one slot carries (0 = never told), so the exit report can print
  /// the EFFECTIVE cap next to the knob that produced it (see set_slot_symbols()).
  std::atomic<unsigned> slot_symbols{0};

  /// \name Q9-F4 (dev doc 6.30): the front end's BATCHED dispatches.
  ///
  /// `batch_dispatches` counts the dispatches that carried more than one transform (one threadgroup each)
  /// and `batch_transforms` how many transforms they carried in total. A run with
  /// OCUDU_DFT_BATCH_SYMBOLS=14 must show `batch_transforms` equal to the transforms of the slots that took
  /// the radio-input path (roughly 14 per hop) and `batch_dispatches` about a fourteenth of it - which is
  /// what makes "the front end really batched" a reading rather than a reading of the code. Both stay 0
  /// with the knob off, and that is the A/B arm's control.
  std::atomic<uint64_t> batch_dispatches{0};
  std::atomic<uint64_t> batch_transforms{0};
  ///@}

  /// \name P0-2: HOW LONG the input was held (attach -> release), per token.
  ///
  /// The quantity the receive pool actually feels. One token keeps one SYMBOL's samples (and a whole slot's
  /// buffer is referenced by its 14 tokens, released together), so the hold distribution is what says whether
  /// the pool was drained by "the hop's own span" (the multi-hold the design accepted, ~ms) or by something
  /// that kept a block from completing for SECONDS (the stall Q9 is about).
  ///
  /// Samples are kept (not only a histogram) so the report can print real percentiles in the same shape as
  /// every other series here; a 200 s leg at 1 ms slots attaches ~2.8 M tokens, i.e. ~22 MB, which is the
  /// price of reading the tail by eye instead of guessing it.
  ///@{
  std::mutex           token_hold_mutex;
  std::vector<float>   token_hold_us;
  double               token_hold_sum_us = 0.0;
  double               token_hold_max_us = 0.0;
  uint64_t             token_hold_max_slot = 0;
  bool                 token_hold_max_has_slot = false;
  const void*          token_hold_max_cb = nullptr;
  ///@}
};

static dft_stats_t& dft_stats()
{
  // NEVER DESTROYED ON PURPOSE, and that is now load-bearing: dft_stats_report() is an atexit handler, so it
  // runs AFTER this translation unit's static destructors - and P0-2 put a `std::mutex` (and vectors) in this
  // struct, whose destructor would run first. Measured the moment it was introduced: the metal test aborted at
  // exit with `mutex lock failed: Invalid argument`. The same reasoning, and the same deliberate leak, as the
  // lane probe's stats() (lib/phy/metal/ocudu_metal_lane_probe.mm).
  static dft_stats_t* s = new dft_stats_t();
  return *s;
}

static void dft_stats_note_depth(uint64_t depth)
{
  dft_stats_t& s = dft_stats();
  uint64_t     prev = s.in_flight_max.load(std::memory_order_relaxed);
  while (depth > prev && !s.in_flight_max.compare_exchange_weak(prev, depth, std::memory_order_relaxed)) {
  }
}

static void dft_stats_commit(uint64_t nof_transforms)
{
  dft_stats_t& s = dft_stats();
  s.commits.fetch_add(1, std::memory_order_relaxed);
  s.transforms.fetch_add(nof_transforms, std::memory_order_relaxed);
}

static void dft_stats_wait()
{
  dft_stats_t& s = dft_stats();
  s.waits.fetch_add(1, std::memory_order_relaxed);
}

/// Counts one block handed over instead of committed (see release_block()).
static void dft_stats_release()
{
  dft_stats().released.fetch_add(1, std::memory_order_relaxed);
}

/// Counts one wait that named a slot whose transform went out with a released block: the wait was NOT
/// honoured, and the caller has to be told (see release_block()).
static void dft_stats_released_wait()
{
  dft_stats().released_waits.fetch_add(1, std::memory_order_relaxed);
}

/// Counts the tokens attached to a block (see retain_for_block()), and notes how many are in flight.
static void dft_stats_keepalive()
{
  dft_stats_t& s = dft_stats();
  const uint64_t attached = s.keepalives.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint64_t held     = attached - s.keepalives_released.load(std::memory_order_relaxed);
  uint64_t       prev     = s.keepalives_in_flight_max.load(std::memory_order_relaxed);
  while (held > prev && !s.keepalives_in_flight_max.compare_exchange_weak(prev, held, std::memory_order_relaxed)) {
  }
}

/// Counts the tokens released - by the block's completion, or by the drop of a handover nobody claimed.
static void dft_stats_keepalives_released(uint64_t nof)
{
  dft_stats().keepalives_released.fetch_add(nof, std::memory_order_relaxed);
}

/// \brief P0-2: folds one block's token holds (attach -> release) into the statistics.
///
/// \param[in] attached_at When each token of the set was attached (parallel to the set's token list); a set
///            whose times do not line up with its tokens is skipped rather than paired by guess - the two are
///            built together and MUST have the same length.
/// \param[in] slot        Lane slot the block belonged to (0 when the block never named one).
///
/// Called from the release path, which runs on a Metal completion thread or on whoever dropped the block, so
/// the statistics have their own mutex (the release itself stays outside it - see release_block_tokens()).
static void
dft_stats_token_holds(const std::vector<hold_clock::time_point>& attached_at,
                      uint64_t                                                        slot,
                      bool                                                            has_slot)
{
  if (attached_at.empty()) {
    return;
  }
  const auto                                     now = hold_clock::now();
  std::vector<float>                             holds;
  holds.reserve(attached_at.size());
  double                                         sum = 0.0;
  double                                         max = 0.0;
  for (const auto& at : attached_at) {
    const double us = std::chrono::duration<double, std::micro>(now - at).count();
    // A negative hold is impossible (monotonic clock, attach before release): clamped rather than dropped, so
    // a clock mistake shows up as a pile at 0 instead of quietly changing the sample count.
    const float h = static_cast<float>(us < 0.0 ? 0.0 : us);
    holds.push_back(h);
    sum += h;
    max = (h > max) ? h : max;
  }
  dft_stats_t& s = dft_stats();
  std::lock_guard<std::mutex> lock(s.token_hold_mutex);
  s.token_hold_us.insert(s.token_hold_us.end(), holds.begin(), holds.end());
  s.token_hold_sum_us += sum;
  if (max > s.token_hold_max_us) {
    s.token_hold_max_us       = max;
    s.token_hold_max_slot     = slot;
    s.token_hold_max_has_slot = has_slot;
  }
}

/// Counts one early token-release signal ENCODED into a block (P2-E, see release_tokens_early_requested()).
static void dft_stats_token_early_signal()
{
  dft_stats().token_early_signals.fetch_add(1, std::memory_order_relaxed);
}

/// Counts one token set released, and from which end: the front end's event (P2-E) or a command buffer's
/// completion. Counted per SET rather than per token because the question is which of the two paths won the
/// race for a block, and every token of a block travels together.
static void dft_stats_token_set_released(bool by_event)
{
  dft_stats_t& s = dft_stats();
  if (by_event) {
    s.token_sets_by_event.fetch_add(1, std::memory_order_relaxed);
  } else {
    s.token_sets_by_complete.fetch_add(1, std::memory_order_relaxed);
  }
}

/// Counts one transform whose input came straight from the radio's int16 buffer (the zero-copy
/// path). Wrapped like the commit/wait counters so the call site never names the struct: the
/// accessor only exists when the probe is compiled in.
static void dft_stats_radio_input()
{
  dft_stats().radio_inputs.fetch_add(1, std::memory_order_relaxed);
}

/// Counts one radio input that read the radio's pages through the zero-copy wrap (see dft_stats_t::radio_zero_copy).
static void dft_stats_radio_zero_copy()
{
  dft_stats().radio_zero_copy.fetch_add(1, std::memory_order_relaxed);
}

/// Counts one plain-route transform by WHY it did or did not get a command buffer of its own (5.9.113).
static void dft_stats_plain_submit(bool with_block, bool with_lane_slot)
{
  dft_stats_t& s = dft_stats();
  if (with_block) {
    s.plain_with_block.fetch_add(1, std::memory_order_relaxed);
  } else {
    s.plain_without_block.fetch_add(1, std::memory_order_relaxed);
    if (!with_lane_slot) {
      s.plain_without_lane_slot.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

/// Counts one wrap that had to stage a copy (see dft_stats_t::wrap_copies).
static void dft_stats_wrap_copy()
{
  dft_stats().wrap_copies.fetch_add(1, std::memory_order_relaxed);
}

/// Counts one BATCHED front-end dispatch and the transforms it carried (Q9-F4, dev doc 6.30).
static void dft_stats_batch(uint64_t nof_transforms)
{
  dft_stats_t& s = dft_stats();
  s.batch_dispatches.fetch_add(1, std::memory_order_relaxed);
  s.batch_transforms.fetch_add(nof_transforms, std::memory_order_relaxed);
}

static void dft_stats_report()
{
  // NOT const: P0-2's hold statistics live behind a mutex (the release path runs on Metal's completion threads),
  // and a const reference cannot be locked. Nothing else here writes to the statistics.
  dft_stats_t& s = dft_stats();
  std::fprintf(stderr,
               // slots_in_flight is the DEPTH OF THE PIPELINE (how many of the max_pipeline_depth slots
               // hold an un-waited transform), not commits minus waits: the wait policy stopped waiting for
               // every transform (see ofdm_demodulator_impl::finish_symbol()), so that difference grows
               // without bound and would read like a backlog that is not there.
               "[metal_stats] dft commits=%llu transforms=%llu waits=%llu slots_in_flight=%llu radio_inputs=%llu "
               "wrap_copies=%llu radio_zero_copy=%llu released=%llu released_waits=%llu batched=%llu/%llu "
               "batch_max=%u "
               "batch_src=%s slot_symbols=%u\n",
               static_cast<unsigned long long>(s.commits.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.transforms.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.waits.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.in_flight_max.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.radio_inputs.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.wrap_copies.load(std::memory_order_relaxed)),
               // radio_zero_copy: the subset that read the radio's pages zero-copy. Which of the two the
               // contract requires is the MODE's question (6.151⑨): the fused lane requires this count to be
               // the whole of radio_inputs (zero copies), the split mode requires it to be ZERO.
               static_cast<unsigned long long>(s.radio_zero_copy.load(std::memory_order_relaxed)),
               // released / released_waits: the release path of D1 step 1. Both are 0 unless the run armed
               // OCUDU_DFT_RELEASE_BLOCK, and released_waits must stay 0 even then (see the struct).
               static_cast<unsigned long long>(s.released.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.released_waits.load(std::memory_order_relaxed)),
               // Q9-F4 (dev doc 6.30): the batched front-end dispatches / the transforms they carried, and
               // the knob the run asked for. `batch_max=1` with a zero pair is the A/B control arm; a
               // `batch_max>1` whose pair is still zero means the deferral never happened (nothing took the
               // radio-input path inside an open block), which is a finding, not a silent no-op.
               static_cast<unsigned long long>(s.batch_dispatches.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(s.batch_transforms.load(std::memory_order_relaxed)),
               // The EFFECTIVE cap and where it came from: `auto` = one slot's own symbol count as the
               // receiving chain told it, `knob=N` = the diagnostic override, `off` = the control arm.
               front_end_batch_cap(s.slot_symbols.load(std::memory_order_relaxed)),
               (front_end_batch_override() == 1u) ? "off"
                                                  : ((front_end_batch_override() >= 2u) ? "knob" : "auto"),
               s.slot_symbols.load(std::memory_order_relaxed));

  // D1 step 2: the handover's own counters, printed by the ENGINE rather than by the registry's own
  // translation unit: the engine is in every build that can arm the release, so an armed leg always sees
  // the line - and a line with handed=0 is then a finding (the demodulator's guard refused, or no slot
  // reached its last symbol), not an absent instrument. A run that did not arm it and never handed
  // anything over stays silent.
  //
  // superseded and evicted are kept apart on purpose (see handed_counters): the first is the expected
  // "that slot had no hop, and its grid came back through the pool", the second is a backlog.
  const metal::shared_burst::handed_counters   hand = metal::shared_burst::handed_stats();
  const metal::shared_burst::handshake_counters shake = metal::shared_burst::handshake_stats();
  const bool                                   release_armed = grid_handover_armed();
  if (release_armed || (hand.handed != 0) || (hand.taken != 0)) {
    std::fprintf(stderr,
                 "[metal_stats] dft handover handed=%llu taken=%llu superseded=%llu evicted=%llu "
                 "evicted_unproduced=%llu over_bound=%llu unproduced=%zu "
                 "fallback=%llu late=%llu late_time=%llu not_found=%llu timeouts=%llu keepalives=%llu/%llu (max in flight "
                 "%llu) (armed=%d) tokens_early=signals:%llu,by_event:%llu,by_complete:%llu "
                 "handshake=waits:%llu,timeouts:%llu,max:%lluus\n",
                 static_cast<unsigned long long>(hand.handed),
                 static_cast<unsigned long long>(hand.taken),
                 static_cast<unsigned long long>(hand.superseded),
                 static_cast<unsigned long long>(hand.evicted),
                 static_cast<unsigned long long>(hand.evicted_unproduced),
                 static_cast<unsigned long long>(hand.over_bound),
                 hand.unproduced,
                 static_cast<unsigned long long>(hand.fallback_commits),
                 static_cast<unsigned long long>(hand.late_commits),
                 // Q9: the part of `late` the TIME deadline claimed, i.e. what the SLOT window did not cover -
                 // printed next to the total on purpose, because that pair is what says whether the 10 ms
                 // deadline is doing work or the slot rule is still the one reaping (see handed_counters).
                 static_cast<unsigned long long>(hand.late_commits_time),
                 static_cast<unsigned long long>(hand.grid_not_found),
                 static_cast<unsigned long long>(hand.ready_timeouts),
                 // keepalives = released/attached, plus the in-flight HIGH-WATER MARK. The gap between the
                 // two is the number of tokens held by blocks still in flight (they are released by the
                 // adopting buffer's completion handler), NOT a leak: on s47 the pair was printed every hop
                 // and the gap oscillated 0..84 with the same maximum in both halves of the run, while a
                 // leak would grow with the hop count. The high-water mark is what separates the two, and
                 // "equal at exit" only holds when the shutdown happened to drain the pipeline.
                 static_cast<unsigned long long>(s.keepalives_released.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(s.keepalives.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(s.keepalives_in_flight_max.load(std::memory_order_relaxed)),
                 static_cast<int>(release_armed),
                 // P2-E: WHEN the input came back. Printed on this line rather than on one of its own so a
                 // reader comparing two legs sees the release site next to the release count it belongs to.
                 static_cast<unsigned long long>(s.token_early_signals.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(s.token_sets_by_event.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(s.token_sets_by_complete.load(std::memory_order_relaxed)),
                 // Dev doc 6.20: the commit handshake. `waits` > 0 says the Q9-G window IS reached on air (a
                 // consumer was handed a generation whose carrier had not been committed yet, and the wait is
                 // what closed it); `timeouts` must stay 0 (a non-zero value means a consumer had to be
                 // ordered on the HOST because the commit never came).
                 static_cast<unsigned long long>(shake.waits),
                 static_cast<unsigned long long>(shake.timeouts),
                 static_cast<unsigned long long>(shake.wait_max_us));
    // ... and, when the switch was on and the event did NOT win, say what that means, because the numbers
    // above are the only thing that separates "the release moved to the front end" from "the input is still
    // held for the whole hop" - and a reader who takes a leg's pool numbers as evidence either way without
    // this line would be reading a mechanism that never fired (measured on macOS 26.6.2: a signal encoded
    // after an encoder has been created is published only when the command buffer completes).
    // P0-2: how long the input was actually held, and the longest one with the slot it belonged to. Printed
    // with its OWN percentiles (not folded into the handover line) because it is the one reading that says
    // whether the pool was drained by the hop's own span or by a block that would not complete.
    {
      std::vector<float> holds;
      {
        std::lock_guard<std::mutex> lock(s.token_hold_mutex);
        holds = s.token_hold_us;
      }
      if (!holds.empty()) {
        std::sort(holds.begin(), holds.end());
        const auto pct = [&holds](double p) { return holds[static_cast<size_t>((holds.size() - 1) * p)]; };
        const double total = s.token_hold_sum_us;
        std::fprintf(stderr,
                     "[metal_stats] input hold (P0-2): tokens=%zu mean=%.1fus median=%.1fus p95=%.1fus "
                     "p99=%.1fus max=%.1fus at slot=%llu (slot named=%d)\n",
                     holds.size(),
                     total / static_cast<double>(holds.size()),
                     pct(0.5),
                     pct(0.95),
                     pct(0.99),
                     holds.back(),
                     static_cast<unsigned long long>(s.token_hold_max_slot),
                     static_cast<int>(s.token_hold_max_has_slot));
        // A hold of seconds is the stall: say it in words, with the count, so a leg cannot be read as
        // "the hold is the hop's span" when a handful of tokens were held for whole seconds.
        size_t over_100ms = 0;
        size_t over_1s    = 0;
        for (float h : holds) {
          over_100ms += (h > 100000.0F) ? 1U : 0U;
          over_1s += (h > 1000000.0F) ? 1U : 0U;
        }
        std::fprintf(stderr,
                     "[metal_stats] input hold (P0-2) tail: over 100ms=%zu (%.4f%%), over 1s=%zu (%.4f%%) of "
                     "%zu token(s)%s\n",
                     over_100ms,
                     100.0 * static_cast<double>(over_100ms) / static_cast<double>(holds.size()),
                     over_1s,
                     100.0 * static_cast<double>(over_1s) / static_cast<double>(holds.size()),
                     holds.size(),
                     (over_1s != 0) ? " - tokens held for SECONDS: that is the stall, not the hop's span" : "");
      }
    }
    // ---- P0-7: the block's OWN timeline (deposit -> claim -> completion) --------------------------------
    //
    // P0-2's `input hold` says how long an input was kept out of the pool; this says WHO kept it: a deposit
    // that no hop claims has only two ways out (the sweep commits it once the chain has moved on, or the
    // eviction loop drops it - and only PRODUCED entries are ever evicted), and until then its transforms'
    // tokens are held. So "the oldest unclaimed block reached N seconds" is the reading that decides whether
    // the hand-over itself is where the uplink parks (measured on `q9-conc2`: holds up to 61.4 s).
    if (hand.handed != 0) {
      const double claimed_n = static_cast<double>(std::max<uint64_t>(1, hand.claim_count));
      const double produced_n = static_cast<double>(std::max<uint64_t>(1, hand.produced_count));
      std::fprintf(stderr,
                   "[metal_stats] block lifecycle (P0-7): claimed=%llu wait max=%.1fus mean=%.1fus; produced=%llu "
                   "deposit->completion max=%.1fus mean=%.1fus; unclaimed at once max=%llu, oldest unclaimed "
                   "age max=%.1fus at slot=%llu; registry commit->completion=%llu max=%.1fus mean=%.1fus "
                   "(Q9-B); dry-pool reaps=%llu recovering %llu block(s); take sweeps=%llu recovering %llu "
                   "block(s); handler lag=%llu max=%.1fus mean=%.1fus "
                   "at slot=%llu (Q9-E: GPU done -> handler ran)\n",
                   static_cast<unsigned long long>(hand.claim_count),
                   static_cast<double>(hand.claim_wait_max_us),
                   static_cast<double>(hand.claim_wait_sum_us) / claimed_n,
                   static_cast<unsigned long long>(hand.produced_count),
                   static_cast<double>(hand.produced_wait_max_us),
                   static_cast<double>(hand.produced_wait_sum_us) / produced_n,
                   static_cast<unsigned long long>(hand.unclaimed_now_max),
                   static_cast<double>(hand.unclaimed_age_max_us),
                   static_cast<unsigned long long>(hand.unclaimed_age_max_slot),
                   // Q9-B: the half of the completion wait that came after the registry had committed the
                   // block - see handed_counters. Read against `deposit->completion` above: equal maxima mean
                   // the commit was never the problem and the command buffer's own life was.
                   static_cast<unsigned long long>(hand.commit_count),
                   static_cast<double>(hand.commit_wait_max_us),
                   static_cast<double>(hand.commit_wait_sum_us) / static_cast<double>(std::max<uint64_t>(1, hand.commit_count)),
                   // Q9-A: how often a DRY receive pool drove the sweep itself, and how many unclaimed
                   // blocks that recovered. Events without blocks = the stall was not an unclaimed block.
                   static_cast<unsigned long long>(hand.reaped_by_park_events),
                   static_cast<unsigned long long>(hand.reaped_by_park_blocks),
                   // dev doc 6.34: the sweeps the ORDINARY take path drove. Read with the pair above: the
                   // take path is the one a UL-quiet window has, and the park path stays the last resort.
                   static_cast<unsigned long long>(hand.reaped_by_take_events),
                   static_cast<unsigned long long>(hand.reaped_by_take_blocks),
                   // Q9-E: the host's own lag after the GPU finished. Read against `deposit->completion`: equal
                   // maxima mean the seconds were the HOST's, not the queue's.
                   static_cast<unsigned long long>(hand.handler_lag_count),
                   static_cast<double>(hand.handler_lag_max_us),
                   static_cast<double>(hand.handler_lag_sum_us) /
                       static_cast<double>(std::max<uint64_t>(1, hand.handler_lag_count)),
                   static_cast<unsigned long long>(hand.handler_lag_max_slot));
      bool printed_header = false;
      for (const auto& slow : hand.slowest) {
        if (slow.used == 0) {
          continue;
        }
        if (!printed_header) {
          std::fprintf(stderr,
                       "[metal_stats] block lifecycle (P0-7) slowest deposit->completion "
                       "(claimed=by a hop, swept=by the registry's sweep):\n");
          printed_header = true;
        }
        std::fprintf(stderr,
                     "[metal_stats]   slot=%llu claimed=%d swept=%d wait_for_a_claim=%.1fus "
                     "deposit->completion=%.1fus registry_commit=%d commit->completion=%.1fus\n",
                     static_cast<unsigned long long>(slow.slot),
                     static_cast<int>(slow.claimed),
                     static_cast<int>(slow.swept),
                     static_cast<double>(slow.claim_wait_us),
                     static_cast<double>(slow.produced_wait_us),
                     static_cast<int>(slow.registry_commit),
                     static_cast<double>(slow.commit_wait_us));
      }
    }
    const uint64_t early_signals = s.token_early_signals.load(std::memory_order_relaxed);
    const uint64_t by_event      = s.token_sets_by_event.load(std::memory_order_relaxed);
    if ((early_signals != 0) && (by_event == 0)) {
      std::fprintf(stderr,
                   "[metal_stats] P2-E: %llu early token-release signal(s) encoded and NOT ONE released a "
                   "block: this platform publishes a mid-command-buffer signal only at its completion, so the "
                   "input is still held for the whole hop. Read the pool numbers as UNCHANGED, not as "
                   "'the hold does not matter'\n",
                   static_cast<unsigned long long>(early_signals));
    }
  }
}
/// \brief Registers the transform input requirement: the transforms of this run read the radio's
/// int16 samples instead of a host-staged copy (S-7f-6f).
static void register_dft_contract_check()
{
  // Audited: takes its transform input from the radio's buffer by zero-copy mapping when it can,
  // stages a copy (counted below as a host -> device write) when it cannot, and never reads device
  // data back.
  phy_pipeline_crossings::declare_reporter("dft");

  register_phy_pipeline_check(
      {"dft radio inputs", []() -> std::optional<bool> {
         const dft_stats_t& s = dft_stats();
         // TRANSFORMS, not command buffers: a block of them shares one command buffer (begin_block()),
         // so counting commits here printed "240016 of 17145 transforms" on the first batched leg.
         //
         // TWO populations, and this check used to compare them: `radio` counts the transforms that came
         // in through the slot-grid-write (hand-over) route and `committed` the ones committed through the
         // plain per-transform route, while BOTH wrap the radio's buffer zero-copy. The claim - "the
         // transform input is the radio's samples, not a host-staged copy" - is therefore neither of those
         // counts: it is `staged == 0`, incremented exactly where wrap_buffer() has to fall back to
         // newBufferWithBytes() (and counted as a host write by the crossings audit). Measured before the
         // correction (5.9.98): an n1 leg printed "392714 of 1 ... -> OK", i.e. it passed by comparing
         // against a counter only the OTHER route feeds, and an n78 leg printed FAILED while its 158845
         // plain submits were as zero-copy as the rest. The hand-over SHARE is printed because it is worth
         // watching, not because it is a verdict: on a TDD cell the slots the lane does not claim take the
         // plain route by construction (5.9.98 (2)).
         const uint64_t radio     = s.radio_inputs.load(std::memory_order_relaxed);
         const uint64_t committed = s.transforms.load(std::memory_order_relaxed);
         const uint64_t staged    = s.wrap_copies.load(std::memory_order_relaxed);
         const uint64_t total     = radio + committed;
         // UNIT CARE: `staged` counts WRAPS (one wrap_buffer() call each), not transforms - a run wraps its
         // input and its output - so it is reported apart from the transform counts instead of being
         // subtracted from them. The old form mixed populations; mixing units would be the same mistake.
         const uint64_t plain_none  = s.plain_without_block.load(std::memory_order_relaxed);
         const uint64_t plain_block = s.plain_with_block.load(std::memory_order_relaxed);
         const uint64_t plain_no_slot = s.plain_without_lane_slot.load(std::memory_order_relaxed);
         std::fprintf(stderr,
                      "%llu transform(s) went through the two submit routes: the hand-over route carried %llu "
                      "(%.1f%%), the plain route %llu; %llu buffer wrap(s) had to stage a host copy. "
                      "Plain route by why: %llu got their own command buffer (%llu of those before any slot "
                      "was told to the engine), %llu joined an open block",
                      static_cast<unsigned long long>(total),
                      static_cast<unsigned long long>(radio),
                      (total == 0) ? 0.0
                                   : (100.0 * static_cast<double>(radio) / static_cast<double>(total)),
                      static_cast<unsigned long long>(committed),
                      static_cast<unsigned long long>(staged),
                      static_cast<unsigned long long>(plain_none),
                      static_cast<unsigned long long>(plain_no_slot),
                      static_cast<unsigned long long>(plain_block));
         if ((total == 0) || !phy_pipeline_mode_registry::is_published() ||
             (phy_pipeline_mode_registry::get() == phy_pipeline_mode::cpu)) {
           // No Metal transform in this run, or a run that never claimed the offloaded pipeline (a
           // unit test or a tool exercises the engine directly): nothing to require of it.
           return std::nullopt;
         }
         // Stated in terms of the COPIES, because that is what the contract claims and what the engine
         // counts where the decision is made. The reverse arm lives in
         // dft_processor_metal_unit_test.cpp: an input whose zero-copy wrap is refused (a pointer Metal
         // will not take without a copy) has to turn this red.
         //
         // NOTE (2026-09-28, 6.151⑨): for a few hours this check also had a `cpu_gpu` form requiring
         // `radio_zero_copy == 0`, to match a mode default that staged the input. Both the default and the
         // form were withdrawn when the default failed on air (p111) - the requirement is the same in
         // every mode again: the transform's input IS the radio's samples.
         const uint64_t zero_copy = s.radio_zero_copy.load(std::memory_order_relaxed);
         if (zero_copy != radio) {
           std::fprintf(stderr, "; radio_zero_copy=%llu of radio_inputs=%llu",
                        static_cast<unsigned long long>(zero_copy),
                        static_cast<unsigned long long>(radio));
         }
         return staged == 0;
       }});
}

/// \brief Commits a handed-over block the registry had to drop (see shared_burst::set_drop_committer()).
///
/// The engine knows what a commit owes and the registry does not: the GPU-time probe must be armed right
/// before the commit. A late block is deliberately NOT published on the front-end chain: it is the receiving
/// chain's work, whose consumer is gone, and the chain's waiters must not be made to wait for it.
void commit_late_handed_block(void* command_buffer)
{
  id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)command_buffer;
  if (cb == nil) {
    return;
  }
  metal::shared_queue::arm_gpu_time(cb, metal::shared_queue::queue_kind::back_end, "late_handed");
  // A handed-over block that the registry had to drop is committed HERE, under this label, so the ablation
  // decision the front end asked for (dev doc 6.140) is this path's to drop too: the lane never sees it.
  shared_burst::forget_ablation(cb);
  // Q9-F: this is the commit the header's blind spot is about - the registry claims a block under its lock and
  // commits it here, on whichever thread runs the sweep, while the hop that missed the hand-over may already be
  // encoding a wait for the grid this very buffer produces.
  metal::shared_queue::note_commit_order(cb);
  [cb commit];
}

/// Registered once, on first use of the engine (see register_dft_contract_check()).
static const bool dft_contract_registered = []() {
  register_dft_contract_check();
  metal::shared_burst::set_drop_committer(&commit_late_handed_block);
  return true;
}();

/// \brief One line of the handover's counters, every so many blocks - because an arm that BREAKS the chain
///        does not exit cleanly, and the exit-time report is then exactly what is missing (5.9.7, and the
///        second time this happened, see the S18 note on instruments that print at exit).
///
/// The two pairs that matter: `taken` against `handed` (is the hop claiming what the receiving chain hands
/// over?), and `keepalives released` against `attached` (is the input coming back? a leak here starves the
/// radio's receive pool, which is a hard stall - the pool is the backpressure the receive loop blocks on).
///
/// It goes to the "PHY" logger at DEBUG level rather than to stderr. At the period below, and one commit plus
/// one release per hop, it wrote NINE lines a second for the whole of a leg - measured 890 lines over the 99 s
/// of `s53-poolfix` (2026-09-22), 1205 on `s52-residency` - which is the one thing on a console an operator
/// cannot read through.
///
/// Nothing is lost on a CLEAN leg: the same fields are in the exit report's
/// `[metal_stats] dft handover ... (armed=...)` line, which has been part of every leg report all along. That
/// is also why there is deliberately NO second "[dft_handover] final" line here: two format strings carrying
/// the same twelve counters is how a reader ends up comparing two different quantities without noticing.
///
/// The level is checked BEFORE anything is formatted, so a run at the default level pays a relaxed increment
/// per hop and nothing else. `--log.phy_level debug` brings the timeline back - and that is the recipe for the
/// case this heartbeat was written for, a leg whose chain breaks and which therefore has no exit report: turn
/// the level up for the DIAGNOSING leg, rather than flooding every leg to keep the option open.
void dft_handover_heartbeat(const char* where)
{
  static std::atomic<uint64_t> counter{0};
  constexpr uint64_t           period = 32;
  if ((counter.fetch_add(1, std::memory_order_relaxed) % period) != 0) {
    return;
  }
  auto& logger = ocudulog::fetch_basic_logger("PHY");
  if (!logger.debug.enabled()) {
    return;
  }
  const metal::shared_burst::handed_counters hand = metal::shared_burst::handed_stats();
  const dft_stats_t&                         s    = dft_stats();
  logger.debug("[dft_handover] {} handed={} taken={} superseded={} evicted={} "
               "evicted_unproduced={} over_bound={} unproduced={} "
               "fallback={} late={} late_time={} not_found={} timeouts={} keepalives={}/{} (max in flight {})",
               where,
               hand.handed,
               hand.taken,
               hand.superseded,
               hand.evicted,
               hand.evicted_unproduced,
               hand.over_bound,
               hand.unproduced,
               hand.fallback_commits,
               hand.late_commits,
               hand.late_commits_time,
               hand.grid_not_found,
               hand.ready_timeouts,
               s.keepalives_released.load(std::memory_order_relaxed),
               s.keepalives.load(std::memory_order_relaxed),
               s.keepalives_in_flight_max.load(std::memory_order_relaxed));
}
#else  // OCUDU_METAL_STATS
static void dft_stats_note_depth(uint64_t /*depth*/) {}
static void dft_stats_commit(uint64_t /*nof_transforms*/ = 1) {}
static void dft_stats_wait() {}
static void dft_stats_wrap_copy() {}
static void dft_stats_batch(uint64_t /*nof_transforms*/) {}
static void dft_stats_plain_submit(bool /*with_block*/, bool /*with_lane_slot*/) {}
static void dft_stats_radio_input() {}
static void dft_stats_radio_zero_copy() {}
static void dft_stats_release() {}
static void dft_stats_released_wait() {}
static void dft_stats_keepalive() {}
static void dft_stats_keepalives_released(uint64_t /*nof*/) {}
static void dft_stats_token_early_signal() {}
static void dft_stats_token_set_released(bool /*by_event*/) {}
static void dft_stats_token_holds(const std::vector<hold_clock::time_point>&,
                                  uint64_t,
                                  bool)
{
}
void dft_handover_heartbeat(const char* /*where*/) {}
#endif // OCUDU_METAL_STATS

// ---- Process-wide Metal resources: one device, one queue, one pipeline for all sizes ----
struct dft_resources_t {
  id<MTLDevice>              device   = nil;
  id<MTLCommandQueue>        queue    = nil;
  id<MTLComputePipelineState> pipeline = nil;
  /// Threads per threadgroup this device's pipeline accepts, 0 until the pipeline exists.
  NSUInteger max_tg_threads = 0;
};

static dft_resources_t& dft_resources()
{
  static dft_resources_t r;
  return r;
}

/// \brief Threadgroup size one transform is dispatched with: the kernel's own ownership stride.
///
/// The kernel derives that stride from the parameters (`min(n, 1024)` in ocudu_dft.metal) because a
/// [[threads_per_threadgroup]] read is what once ended in a dispatch that never returned
/// (ocudu_mmse_ta.metal). The count is therefore fixed by `n`, and the engine's job is to dispatch with
/// exactly it - or not at all.
static NSUInteger dft_threads_for(uint32_t n)
{
  return std::min(static_cast<NSUInteger>(n), static_cast<NSUInteger>(1024));
}

/// \brief Whether this device's pipeline accepts the threadgroup dft_dit asks for.
///
/// The DEVICE is not the authority on that: the pipeline is. An M2 caps this kernel at 896 threads per
/// threadgroup while advertising the device-wide 1024, because the kernel's 32 KiB of static threadgroup
/// memory bounds what fits. A dispatch past the cap is refused without an error and leaves the output
/// untouched - a silent zero - so a size the pipeline cannot take is refused HERE, where the factory still
/// falls back to the default DFT implementation for that size.
static bool dft_threads_fit(uint32_t n)
{
  return dft_threads_for(n) <= dft_resources().max_tg_threads;
}

static std::mutex& dft_resources_mutex()
{
  static std::mutex m;
  return m;
}

NSString* resolve_dft_metallib_path()
{
  NSMutableArray<NSString*>* candidates = [NSMutableArray arrayWithCapacity:3];
  [candidates addObject:[NSString stringWithUTF8String:OCUDU_DFT_METALLIB_PATH]];
  NSArray<NSString*>* args = [[NSProcessInfo processInfo] arguments];
  if (args.count > 0) {
    [candidates
        addObject:[[args[0] stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"ocudu_dft.metallib"]];
  }
  [candidates addObject:[[[NSFileManager defaultManager] currentDirectoryPath]
                            stringByAppendingPathComponent:@"ocudu_dft.metallib"]];

  NSFileManager* fm = [NSFileManager defaultManager];
  for (NSString* path in candidates) {
    if ([fm fileExistsAtPath:path]) {
      return path;
    }
  }
  return nil;
}


struct dft_engine_impl {
  id<MTLCommandBuffer> last_committed_cb = nil;
  /// Receiving slot the transforms being submitted belong to (see set_lane_slot()), and whether it was
  /// ever told: without a slot there is nothing to group the transforms by, and the probe is not fed
  /// (the offline tools submit transforms without a receiving slot at all).
  uint64_t lane_slot     = 0;
  bool     has_lane_slot = false;

  /// \name One command buffer for a block of transforms (see commit_open()).
  ///
  /// A caller whose samples arrive a BLOCK at a time - the receiving chain under the whole-slot policy
  /// gets a whole slot per receive call - hands the transforms of that block over here and they are
  /// encoded into ONE command buffer, committed when the block ends or when a wait forces it. What it
  /// saves is the per-command-buffer cost, measured at ~12.7us of GPU time whether the buffer carries
  /// one transform or fourteen (see the DFT unit test): the transform itself is under a microsecond.
  /// What it must never do is make a transform wait for samples that have not arrived: the caller opens
  /// and commits the block around the samples it already holds (see set_block_transforms()).
  ///@{
  id<MTLCommandBuffer>         open_cb  = nil;
  id<MTLComputeCommandEncoder> open_enc = nil;
  uint64_t                     open_transforms = 0;
  /// Whether the OPEN block's own grid write belongs to the ABLATION arm (OCUDU_LANE_ABLATE, dev doc 6.140):
  /// decided once, when the buffer is created, and read at every dispatch of it. The front end owns its OWN
  /// encoder (it hands the buffer over still open), so it cannot learn the answer from shared_burst::encoder()
  /// the way the estimator, the equalizer and the demapper do - it has to ASK, and asking decides the buffer
  /// for every other asker too (one process-wide, buffer-keyed table).
  ///
  /// Since dev doc 6.162 the question is per FAMILY, and the front end is its own family
  /// (shared_burst::front_end_stage(): these dispatches never pass through shared_burst::encoder(), so the arm
  /// has no enumerator of its own for them). The question is "does this buffer's arm ask for the FRONT END",
  /// because a buffer carrying a lane stage's dispatches has to keep them real while the front end's own write
  /// is replaced - and the other way round. dev doc 6.161(2) is why the distinction had to be made: p84's "the
  /// window did not move" could not be interpreted because nobody had ever counted which of a hop's dispatches
  /// the arm had actually reached.
  bool open_ablated = false;
  ///@}

  /// \name Q9-F4 (dev doc 6.30): the transforms of the open block, DEFERRED into one dispatch.
  ///
  /// Why: one threadgroup per dispatch is latency-bound - measured offline, an n=768 transform costs
  /// 12.18us of device window when it is alone in a dispatch and 0.98us when 14 of them share one (a whole
  /// slot in 13.75us) - and the front end used to issue exactly one dispatch per symbol, i.e. ~171us of
  /// window per slot for arithmetic worth ~14us.
  ///
  /// The deferral is invisible to every consumer because the block's command buffer is NOT COMMITTED while
  /// it accumulates (see release_block()): the dispatches of one slot are encoded into one buffer that the
  /// lane commits later, so moving their ENCODING to the end of the block changes nothing about what the
  /// device executes or in which order. What it changes is the host's side of it: fourteen encoders
  /// become one.
  ///
  /// WHAT IT MUST NOT DO: defer a transform whose input the caller may overwrite. That is why only the
  /// RADIO-input path is batched (`grid_write::time_samples`): its fourteen slices are fourteen offsets
  /// into ONE allocation the block already keeps alive with tokens, while the staged float2 path writes
  /// each symbol into a ring slot the caller may refill as soon as it thinks the transform was submitted.
  ///@{
  std::vector<std::pair<dft_grid_write_block, dft_input_block>> pending_transforms;
  /// The bindings every pending transform shares - a group is only ever extended while these are equal.
  id<MTLBuffer> pending_grid     = nil;
  size_t        pending_grid_off = 0;
  id<MTLBuffer> pending_in16     = nil;
  id<MTLBuffer> pending_in       = nil;
  id<MTLBuffer> pending_out      = nil;
  /// The kernel's `base` for the group (0 on the radio-input path, which is the only one that batches).
  uint32_t      pending_base     = 0;
  /// How many OFDM symbols one receiving slot of this cell carries (see set_slot_symbols()), 0 = never told.
  /// With the knob at AUTO this IS the batch cap: one slot, one dispatch.
  unsigned      slot_symbols     = 0;
  ///@}

  /// \name D1 step 1: the block handed over instead of committed (see release_block()).
  ///
  /// The released buffer is held STRONG until this engine releases the next block: the handle the caller
  /// gets is a +0 reference (the cast is a __bridge one), so without this the block would be deallocated
  /// between the release and the adoption that is supposed to take it over.
  ///@{
  id<MTLCommandBuffer> released_cb = nil;
  /// Slots whose transform went out with a released block. \c slot_pending stays SET (the host still must
  /// not read those outputs), which is what lets wait_slot() recognise the request and refuse it loudly
  /// rather than return as a satisfied wait.
  bool slot_released[16] = {};
  ///@}

  /// \name D1 step 3: the input's lifetime travels with the block (see retain_for_block()).
  ///
  /// Tokens attached to the block that is open now. They are handed to whoever ends the block - the commit
  /// path or the handover - which releases them EXACTLY ONCE, on the buffer's completion or when the block
  /// is definitively dropped.
  ///@{
  std::vector<dft_metal_engine::keep_alive> open_tokens;
  /// \brief P0-2: when each of \c open_tokens was attached, PARALLEL to it (same index).
  ///
  /// The hold - attach -> release - is the quantity the receive pool feels (a token keeps a whole slot's
  /// samples out of the pool, 14 of them per slot), and until now it had no direct reading at all: the plan
  /// could only infer it from the hop's span. It is recorded per TOKEN rather than per block because the
  /// tokens of one slot are attached symbol by symbol, and the interesting number is the longest hold, not
  /// the block's total.
  std::vector<hold_clock::time_point> open_token_times;
  ///@}

  /// Command buffer of the newest submission per transform slot (ring pipelining).
  id<MTLCommandBuffer> slot_cb[max_batch_slots <= 16 ? 16 : max_batch_slots] = {};
  bool                 slot_pending[16]                                  = {};

  uint32_t n       = 0;
  uint32_t radix2  = 0; // number of radix-2 stages (k in N = 2^k * 3^m)
  uint32_t radix3  = 0; // number of radix-3 stages (m)
  uint32_t inverse = 0;
  double   last_gpu_us = 0.0;

  // Zero-copy wrappers, cached by host pointer with the cached length stored alongside
  // (the S-1 audit hardening: a larger request re-wraps instead of silently truncating).
  std::unordered_map<const void*, std::pair<id<MTLBuffer>, size_t>> buffer_cache;

  id<MTLBuffer> buf_tw   = nil; // zero-copy wrap of the host twiddle table (N/2 float2)
  id<MTLBuffer> buf_perm = nil; // zero-copy wrap of the digit-reversal permutation table (N uint32)

  // Optional per-element table of the grid write (the demodulator's DFT window phase compensation), copied into an
  // engine-owned page-aligned buffer so the engine controls its lifetime.
  id<MTLBuffer> buf_window   = nil;
  bool          has_window   = false;
  void*         window_mem   = nullptr;
  size_t        window_bytes = 0;

  // Warm-up scratch (page-aligned, engine lifetime; freed by the destructor).
  void* warmup_mem = nullptr;
};

/// \name Q9-F4 (dev doc 6.30): the batched front end's two entry points.
///
/// Declared here because the block's three ends - commit_open(), release_block() and discard_open_block() -
/// are defined above the encoder they need, and every one of them owes the deferred transforms a decision
/// BEFORE it touches the encoder.
///@{
static void clear_pending_front_end(dft_engine_impl* e);
static void flush_pending_front_end(dft_engine_impl* e);
///@}

/// \brief Encodes ONE front-end dispatch: \p nof_transforms threadgroups, each transform reading its own
/// input slice and writing its own grid symbol (Q9-F4, dev doc 6.30).
///
/// \p nof_transforms == 1 binds the two parameter blocks as single structs, which is byte-for-byte what the
/// front end always encoded (the kernel's `batch` field stays 0 and takes the scalar path). \p
/// nof_transforms > 1 binds them as TABLES of that many entries, one per threadgroup, and the kernel indexes
/// them by the threadgroup's position in the grid.
///
/// The bindings that are the same for every transform of a batch (the twiddle table, the permutation table,
/// the radix counts, the input allocation, the grid mapping and its offset) are passed in rather than read
/// from the entries: a group is only ever extended while they are equal (see the push in
/// submit_slot_grid_write()).
static void encode_grid_write_dispatch(dft_engine_impl*                       e,
                                      id<MTLComputeCommandEncoder>           enc,
                                      const dft_grid_write_block*            gw_in,
                                      const dft_input_block*                 ip_in,
                                      unsigned                               nof_transforms,
                                      uint32_t                               base,
                                      id<MTLBuffer>                          b_in,
                                      id<MTLBuffer>                          b_out,
                                      id<MTLBuffer>                          b_grid,
                                      size_t                                 grid_off,
                                      id<MTLBuffer>                          b_in16)
{
  // The tables setBytes() copies into the command buffer. Bounded by max_batch_slots, which is what the
  // knob is clamped to; both blocks together are 48 bytes per transform, i.e. 768 bytes for a full slot.
  dft_grid_write_block gw[max_batch_slots];
  dft_input_block      ip[max_batch_slots];
  for (unsigned i = 0; i != nof_transforms; ++i) {
    gw[i] = gw_in[i];
    ip[i] = ip_in[i];
    // The kernel's multi-transform flag: 0 keeps the historical single-parameter form, and N > 1 says both
    // blocks are tables of N entries indexed by the threadgroup's position in the grid.
    gw[i].batch = (nof_transforms > 1u) ? nof_transforms : 0u;
  }

  // THE ABLATION ARM REACHES THE FRONT END HERE (dev doc 6.140), and this line is the whole reason the arm
  // was extended: the front end's grid write is the ONE dispatch of a hop that does not pass through
  // shared_burst::encoder() (this engine owns its encoder and hands the buffer over still open), so before
  // it the arm's hops lost their equalizer and their demapper while their front end stayed REAL - measured
  // on p83 (CRC-OK 87.5% -> 49.4%, so the arm did bite) with the buffer's window unmoved (470.5 ->
  // 466.5us), which is exactly the reading that cannot be interpreted: the dispatch it was asking about was
  // not ablated. Same grid, same threadgroup size, same bindings; only the kernel is a no-op.
  const id<MTLComputePipelineState> ablate_pipe = shared_burst::ablation_noop();
  const bool                         ablated     = e->open_ablated && (ablate_pipe != nil);
  // Q9-F5 (dev doc 6.162): the coverage counter and the per-buffer annotation for the family the arm cannot
  // reach through shared_burst::encoder() - this dispatch is the front end's own, and until it is counted the
  // report cannot tell "the arm replaced it" from "the arm never saw it".
  shared_burst::note_front_end_dispatch(e->open_cb, ablated);
  [enc setComputePipelineState:(ablated ? ablate_pipe : dft_resources().pipeline)];
  [enc setBuffer:b_in offset:0 atIndex:0];
  [enc setBuffer:b_out offset:0 atIndex:1];
  [enc setBuffer:e->buf_tw offset:0 atIndex:2];
  [enc setBuffer:e->buf_perm offset:0 atIndex:3];
  [enc setBytes:&e->radix2 length:sizeof(uint32_t) atIndex:4];
  [enc setBytes:&e->radix3 length:sizeof(uint32_t) atIndex:5];
  [enc setBytes:&e->inverse length:sizeof(uint32_t) atIndex:6];
  // Element offset of the FIRST transform within the input it reads: the ring slot when the input is the
  // engine's float2 batch, and ZERO when it is the radio's buffer - that one holds each transform's samples
  // alone and the per-transform offsets travel in the input table instead (which is what makes a batched
  // radio-input dispatch possible at all).
  [enc setBytes:&base length:sizeof(uint32_t) atIndex:7];
  // The grid and its per-element table are only read when the write is active; Metal still requires every buffer the
  // kernel names to be bound, so the transform output and the twiddle table stand in when there is none.
  [enc setBuffer:b_grid offset:grid_off atIndex:8];
  [enc setBuffer:(e->buf_window != nil ? e->buf_window : e->buf_tw) offset:0 atIndex:9];
  [enc setBytes:gw length:sizeof(dft_grid_write_block) * nof_transforms atIndex:10];
  [enc setBuffer:b_in16 offset:0 atIndex:11];
  [enc setBytes:ip length:sizeof(dft_input_block) * nof_transforms atIndex:12];

  [enc dispatchThreadgroups:MTLSizeMake(nof_transforms, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(dft_threads_for(e->n), 1, 1)];
}

/// \brief Drops the deferred transforms without encoding them (the block is being discarded).
///
/// The command buffer is dropped rather than committed on that path, so its transforms will never run: what
/// has to go is the state that names a grid and an input allocation, not the dispatches.
static void clear_pending_front_end(dft_engine_impl* e)
{
  if (e == nullptr) {
    return;
  }
  e->pending_transforms.clear();
  e->pending_grid     = nil;
  e->pending_grid_off = 0;
  e->pending_in16     = nil;
  e->pending_in       = nil;
  e->pending_out      = nil;
  e->pending_base     = 0;
}

/// \brief Encodes every deferred transform as ONE dispatch into the open block's encoder (Q9-F4).
///
/// Called at the three places that end a block (commit_open(), release_block(), and - clearing instead of
/// encoding - discard_open_block()) and whenever the next transform cannot join the open group. Must run
/// BEFORE `endEncoding`, which is the whole reason it is a separate function: a deferred transform that is
/// still only a host-side parameter block when the encoder closes would silently never be dispatched.
static void flush_pending_front_end(dft_engine_impl* e)
{
  if ((e == nullptr) || e->pending_transforms.empty()) {
    return;
  }
  const unsigned nof = static_cast<unsigned>(e->pending_transforms.size());
  if (e->open_enc == nil) {
    // No encoder to encode into: the block is not open (see the callers - this cannot happen while they hold
    // their own order), so the deferral has nowhere to go and the transforms are dropped with their state
    // rather than left to be encoded into somebody else's block.
    clear_pending_front_end(e);
    return;
  }

  dft_grid_write_block gw[max_batch_slots];
  dft_input_block      ip[max_batch_slots];
  for (unsigned i = 0; i != nof; ++i) {
    gw[i] = e->pending_transforms[i].first;
    ip[i] = e->pending_transforms[i].second;
  }
  // NOTE: the individual `batch` fields are set inside the encoder helper, so the pending entries stay
  // exactly what the caller asked for and a retry (or a later comparison) sees the caller's values.
  const uint32_t      base   = e->pending_base;
  const id<MTLBuffer> b_in   = e->pending_in;
  const id<MTLBuffer> b_out  = e->pending_out;
  const id<MTLBuffer> b_grid = e->pending_grid;
  const size_t        off    = e->pending_grid_off;
  const id<MTLBuffer> b_in16 = e->pending_in16;
  clear_pending_front_end(e);
  encode_grid_write_dispatch(e, e->open_enc, gw, ip, nof, base, b_in, b_out, b_grid, off, b_in16);
  if (nof > 1u) {
    dft_stats_batch(nof);
  }
}

/// \brief Whether this run asks for a block of transforms to share one command buffer.
///
/// DEFAULT ON since its leg confirmed it (48.191(g)): the front end's GPU time per slot went from 531.6
/// to 424.0us and the end-to-end [ul_pipeline] moved with it (-105us), with the contract, the red lines
/// and the back-end lane unchanged. OCUDU_DFT_OPEN_BLOCK=0 is the escape hatch.
static bool block_batching_requested()
{
  const char* env = std::getenv("OCUDU_DFT_OPEN_BLOCK");
  return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
}

/// \brief Whether a block is OPEN, i.e. the transforms being submitted belong to one command buffer.
static bool block_accumulating(const dft_engine_impl* e)
{
  return (e != nullptr) && (e->open_cb != nil);
}

/// \brief Records that \p cb carries the transform of \p slot (the per-slot ring bookkeeping).
///
/// One place because the release path adds a third piece of state to the pair: a slot whose transform went
/// out with a released block has to be recognised by wait_slot() (see release_block()), and a NEW
/// submission into that slot is precisely what ends that state - the slot no longer names the buffer the
/// engine handed over.
static void note_slot_submission(dft_engine_impl* e, unsigned slot, id<MTLCommandBuffer> cb)
{
  e->slot_cb[slot]       = cb;
  e->slot_pending[slot]  = true;
  e->slot_released[slot] = false;
}

/// \brief Whether this run asks the open block to be HANDED OVER instead of committed (D1 step 1).
///
/// The decision is grid_handover_armed()'s, so that this engine, the counter line it prints, the OFDM
/// demodulator's startup warning and the burst's trace cannot drift apart. **DEFAULT ON** since the s46
/// leg pair (design document 5.9.49); \c OCUDU_DFT_RELEASE_BLOCK=0 is the one-line retreat. Read on every
/// call rather than cached, so the unit test can arm and disarm it around the arms it compares - which is
/// also what keeps the caller from having to know that the decision is taken at begin_block() time.
static bool block_release_requested()
{
  return grid_handover_armed();
}

/// \brief P2-E: whether the block's INPUT tokens are released at its last input-reading dispatch instead of at
/// the command buffer's completion (**DEFAULT ON** since leg `p122`, 2026-09-28; \c
/// OCUDU_DFT_RELEASE_TOKENS_EARLY=0 is the one-line retreat).
///
/// WHY IT EXISTS. The tokens exist because the front end's transforms run later than the call that hands the
/// samples over (see retain_for_block()). They are released by the completion handler, and after D1 the
/// command buffer they are armed on is the WHOLE HOP: the front-end transforms, the estimator, the
/// equalization and the demapping are ONE submission, so the input is held for the whole hop's span
/// (design document 5.9.129 (2)). But only the front end READS it: the estimator and everything after it read
/// the resource GRID the front end wrote. On n1 that is a hold of ~5.25 ms instead of the front end's own few
/// tens of microseconds, and the receiving chain pays for it - the radio's receive pool is the backpressure the
/// receive loop blocks on (measured: the pool drained to `held_max == pool` with `starved_events` in the
/// thousands, and the 2.85x n1 regression carries a ~5 s receive stall).
///
/// ★★ WHY IT IS NOW THE DEFAULT (design document 6.156, then CORRECTED by 6.157 on legs p123/p124). The switch
/// stays ON because it removes a STRUCTURAL hold and nothing else: armed on air, 25-33% of the blocks release
/// their input through the event rather than at completion (measured `by_event` 15154 of 46414 on p123 and
/// 37094 of 147645 on p124), so an input is no longer held for a hop in which only its first dispatch reads it.
///
/// ⚠ IT IS NOT A RECEIVE-TAIL FIX, and the reading that said it was does not reproduce. p122 armed the switch
/// by hand and read `[ul_rx_timing] recv over 1 ms` 6 of 592711 calls (0.001%) with 3 slips against 479 of
/// 670890 (0.071%) with 411 slips on the delivery leg before it, and 6.156 registered that as a 60-70x fix.
/// The next leg of the SAME mode and recipe, with the switch armed by default, read **675 of 842093 (0.080%)
/// with 549 slips** - the unarmed legs' own level - while its `by_event` share stayed at 33%, i.e. the route
/// this switch owns was working exactly as it had on p122. What actually separated those two legs was their
/// RADIO HOST INTERFACE: p123 missed real-time deadlines in BOTH directions for the whole leg (1071 UHD
/// `underflow`/`late` events spread over every tenth of it, `[dl_tx_slack] AT/BELOW 0 = 162`, minimum slack
/// -22160us) against 4 events and a minimum slack of +832us on p122; across 86 legs the DL transmit call's
/// `over 1 ms` share tracks the receive tail's at Spearman 0.986 (design document 6.157). So: the hold is why
/// this switch is ON; the tail belongs to the transport, and the leg that carries it has to be identified
/// before any tail reading is attributed to code (6.157's discipline).
///
/// HOW. With the switch on, the block encodes a signal on a shared event right after its encoder is closed
/// (i.e. after every dispatch that reads the input, and before the adopter's first dispatch), and the tokens
/// are released by a notification on that event. The completion handler STAYS as the fallback: a block whose
/// signal never arrives - the buffer failed, or the handover was dropped before anyone committed it - must not
/// leak its input, and releasing twice is impossible by construction (see block_token_set::released).
///
/// Read on every call rather than cached, like the two switches above, so the metal test can arm and disarm it
/// around the arms it compares.
static bool release_tokens_early_requested()
{
  const char* env = std::getenv("OCUDU_DFT_RELEASE_TOKENS_EARLY");
  return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
}

/// \brief The event a block signals once its last input-reading dispatch has run (P2-E).
///
/// One event for the whole process, and one monotonically increasing generation per armed block - the same
/// shape `shared_queue`'s grid-ready and stage-fence events use, and for the same reason: a generation that
/// has been handed out always has a signaller on its way, so a notification registered for it can never hang.
///
/// Created under its own once_flag: two threads that each created their own event would signal one and
/// listen on the other, and the tokens would then wait for their completion-handler fallback instead.
static id<MTLSharedEvent> token_release_event()
{
  static id<MTLSharedEvent> event = nil;
  static std::once_flag     once;
  std::call_once(once, []() {
    id<MTLDevice> device = dft_resources().device;
    if (device == nil) {
      return;
    }
    event = [device newSharedEvent];
  });
  return event;
}

/// \brief The dispatch queue the token-release notifications are delivered on.
///
/// `init` (rather than `initWithDispatchQueue:`) gives the listener a serial queue of its own, which is what
/// the release needs: the callback returns a receive buffer to the radio's pool, and doing that from a queue
/// shared with anything else would put this work behind it.
static MTLSharedEventListener* token_release_listener()
{
  static MTLSharedEventListener* listener = [[MTLSharedEventListener alloc] init];
  return listener;
}

/// \brief Encodes the early token-release signal into \p cb and returns its generation (0 = not encoded).
///
/// MUST be called with NO encoder open on \p cb: `encodeSignalEvent:value:` is a command-buffer-level call and
/// Metal aborts the process if one is encoded while an encoder is active (MTLCommandBuffer.h). Encoding it
/// after the block's encoder is closed is exactly what makes it fire after the block's dispatches: a signal is
/// ordered after everything encoded before it in the same buffer.
static uint64_t encode_token_release_signal(id<MTLCommandBuffer> cb)
{
  id<MTLSharedEvent> event = token_release_event();
  if ((cb == nil) || (event == nil)) {
    return 0;
  }
  static std::atomic<uint64_t> generation{0};
  const uint64_t               value = generation.fetch_add(1, std::memory_order_relaxed) + 1;
  [cb encodeSignalEvent:event value:value];
  dft_stats_token_early_signal();
  return value;
}

/// \brief The tokens of one block, released exactly once (see dft_metal_engine::retain_for_block()).
///
/// Shared because two things race to release them and must not both win: the command buffer's completion
/// handler (the normal end), and whoever DROPS the block (a handover nobody claimed - the majority case in
/// practice: the air leg had ~2 blocks per hop, so most blocks have no consumer at all).
struct block_token_set {
  std::mutex                                mutex;
  bool                                      released = false;
  std::vector<dft_metal_engine::keep_alive> tokens;
  /// The command buffer these tokens belong to, as an opaque id: the lifecycle trace below is what says
  /// WHICH block's input never came back when one does not (5.9.11).
  const void* cb = nullptr;
  /// Whether this set was armed for the EARLY release too (P2-E): it is then racing three ways - the event, the
  /// completion handler and the drop hook - and the counters say which of them won.
  bool early_armed = false;
  /// \brief P0-2: when each of \c tokens was attached (parallel to it), and the lane slot the block belonged
  /// to - so the release can account the HOLD and name the slot whose input was held longest.
  ///
  /// The hold is the quantity the receive pool feels (one token keeps a whole slot's samples out of the pool),
  /// and the longest one is what a leg has to be read on: a hold near the hop's span is the multi-hold the
  /// design accepted, a hold of SECONDS is the stall.
  std::vector<hold_clock::time_point> attached_at;
  uint64_t                                                     slot = 0;
  bool                                                         has_slot = false;
};

/// Runs every token's release() exactly once, on the calling thread (a Metal completion thread, or the
/// thread that dropped the block). The callbacks run with the lock RELEASED: a release that calls back into
/// the engine is legitimate, and holding the mutex across it would deadlock.
///
/// \param[in] by_event Whether the caller is the front end's release event (P2-E, see
///            release_tokens_early_requested()) rather than a completion or a drop. Only used for the
///            counters: the release itself is the same and happens exactly once whichever end wins.
static void release_block_tokens(const std::shared_ptr<block_token_set>& set, bool by_event = false)
{
  if (set == nullptr) {
    return;
  }
  std::vector<dft_metal_engine::keep_alive> tokens;
  {
    std::lock_guard<std::mutex> lock(set->mutex);
    if (set->released) {
      return;
    }
    set->released = true;
    tokens.swap(set->tokens);
  }
  // P0-2: account the HOLD (attach -> release) of every token of this set, and remember the longest one with
  // the slot it belonged to. Done BEFORE the callbacks run: a release callback returns the samples to the
  // radio's pool and may take locks of its own, and the measurement must not include that.
  dft_stats_token_holds(set->attached_at, set->slot, set->has_slot);
  for (const dft_metal_engine::keep_alive& token : tokens) {
    if (token.release != nullptr) {
      token.release(token.context);
    }
  }
  dft_stats_keepalives_released(tokens.size());
  dft_stats_token_set_released(by_event);
  static std::atomic<unsigned> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 64) {
    // DEBUG, like the rest of the D1 handshake lines (see d1_trace() in ocudu_metal_burst.mm).
    auto& logger = ocudulog::fetch_basic_logger("PHY");
    if (logger.debug.enabled()) {
      logger.debug("[d1_handover] done cb={} tokens={}", fmt::ptr(set->cb), tokens.size());
    }
  }
}

/// Moves \p tokens into a set and arms it on \p cb: they are released when that command buffer COMPLETES.
/// Must be called before the commit (Metal asserts on a handler added afterwards).
///
/// \param[in] early_generation The value of the early release signal encoded in \p cb (P2-E, see
///            encode_token_release_signal()), or 0 when this block has no early signal. With one, the tokens
///            are released by that event as well - and the completion handler below STAYS as the fallback,
///            because a block whose signal never arrives (a failed buffer, or a handover nobody commits) must
///            not leak the input it holds. Both paths funnel into release_block_tokens(), which is idempotent,
///            so "whichever end comes first" is the whole of the race and no ordering assumption is made.
///
/// \return The set, so the caller can keep it (the handover hands it to the registry as its drop hook).
static std::shared_ptr<block_token_set>
arm_tokens_on_complete(id<MTLCommandBuffer>                                              cb,
                       std::vector<dft_metal_engine::keep_alive>&&                      tokens,
                       std::vector<hold_clock::time_point>&&  attached_at,
                       uint64_t                                                         slot,
                       bool                                                             has_slot,
                       uint64_t                                                         early_generation = 0)
{
  auto set     = std::make_shared<block_token_set>();
  set->cb      = (__bridge const void*)cb;
  set->slot    = slot;
  set->has_slot = has_slot;
  if (tokens.empty()) {
    return set;
  }
  set->tokens      = std::move(tokens);
  set->attached_at = std::move(attached_at);
  set->early_armed = (early_generation != 0);
  [cb addCompletedHandler:^(id<MTLCommandBuffer> /*completed*/) {
    release_block_tokens(set);
  }];
  if (early_generation != 0) {
    id<MTLSharedEvent>         event    = token_release_event();
    MTLSharedEventListener*    listener = token_release_listener();
    if ((event != nil) && (listener != nil)) {
      [event notifyListener:listener
                    atValue:early_generation
                      block:^(id<MTLSharedEvent> /*signalled*/, uint64_t /*value*/) {
                        release_block_tokens(set, /*by_event=*/true);
                      }];
    }
  }
  return set;
}

/// \brief Closes an open block's encoder without committing it, for the paths that drop the engine.
///
/// Releasing a command encoder without endEncoding ABORTS in the Metal validation layer, and that is not
/// hypothetical: the first on-air leg of the block batching crashed on ^C with "Command encoder released
/// without endEncoding", because stopping the stream leaves the block of the interrupted slot open. The
/// command buffer is dropped rather than committed - at this point nothing is going to read its grid -
/// which is the same choice shared_burst's thread state makes for an open burst.
static void discard_open_block(dft_engine_impl* e)
{
  if ((e != nullptr) && (e->open_enc != nil)) {
    [e->open_enc endEncoding];
  }
  if (e != nullptr) {
    // The buffer is dropped, so its ablation decision is dropped with it (dev doc 6.140): nothing will
    // commit this buffer under any label, and the entry would otherwise wait for an address to reappear.
    shared_burst::forget_ablation(e->open_cb);
    e->open_ablated     = false;
    e->open_enc         = nil;
    e->open_cb          = nil;
    e->open_transforms  = 0;
    // Q9-F4: the deferred transforms of this block are dropped with it - the command buffer is not
    // committed, so encoding them now would be work nobody ever runs.
    clear_pending_front_end(e);
    // The block is dropped, so the dispatches that would have read its input never run: the tokens go back
    // to their owners NOW rather than at a completion that will never come.
    if (!e->open_tokens.empty()) {
      std::vector<dft_metal_engine::keep_alive>                     tokens;
      std::vector<hold_clock::time_point> times;
      tokens.swap(e->open_tokens);
      times.swap(e->open_token_times);
      release_block_tokens(
          arm_tokens_on_complete(nil, std::move(tokens), std::move(times), e->lane_slot, e->has_lane_slot));
    }
  }
}

/// \brief Encoder for the next dispatch: the open command buffer when one is accumulating, a fresh one otherwise.
/// \return False when no encoder could be created (the caller must not commit anything).
static bool encode_into(dft_engine_impl*                                 e,
                        id<MTLCommandBuffer> __strong*                   cb_out,
                        id<MTLComputeCommandEncoder> __strong*           enc_out)
{
  if (block_accumulating(e)) {
    *cb_out  = e->open_cb;
    *enc_out = e->open_enc;
    return true;
  }
  id<MTLCommandBuffer> cmd_buf = [dft_resources().queue commandBuffer];
  if (cmd_buf == nil) {
    return false;
  }
  id<MTLComputeCommandEncoder> enc = [cmd_buf computeCommandEncoder];
  if (enc == nil) {
    return false;
  }
  *cb_out  = cmd_buf;
  *enc_out = enc;
  // A buffer that is NOT part of a block still belongs to the ablation arm's question (dev doc 6.140): it is
  // the same engine, the same grid write and the same `dft_front_end` label, so a buffer that skipped the
  // question would make that label a mixture of ablated and delivery buffers. The answer is dropped again
  // in commit_front_end(), which is the only place that commits a buffer this function created.
  e->open_ablated = shared_burst::ablate_stage_for_cb(cmd_buf, shared_burst::front_end_stage());
  return true;
}

/// \brief Closes and commits a command buffer of this engine, with everything a front-end commit owes.
///
/// One place on purpose: the GPU-time probe must be armed before the commit, the front-end fence signal
/// is a command-buffer level API that has to be encoded with the encoder already closed, and the commit
/// has to be published on the front-end chain so wait_all_committed() can drain it (a commit published
/// on the wrong chain would make the wait target another queue's command buffer).
static void commit_front_end(dft_engine_impl* e, id<MTLCommandBuffer> cb, uint64_t nof_transforms)
{
  // The block's input tokens are armed BEFORE the commit (Metal asserts on a handler added afterwards) and
  // released when this buffer completes: a block that is committed rather than handed over holds its input
  // for exactly as long as the dispatches that read it, which is the behaviour every run had before the
  // handover existed.
  if (!e->open_tokens.empty()) {
    std::vector<dft_metal_engine::keep_alive>                     tokens;
    std::vector<hold_clock::time_point> times;
    tokens.swap(e->open_tokens);
    times.swap(e->open_token_times);
    (void)arm_tokens_on_complete(cb, std::move(tokens), std::move(times), e->lane_slot, e->has_lane_slot);
  }
  dft_handover_heartbeat("commit");
  metal::shared_queue::arm_gpu_time(cb, metal::shared_queue::queue_kind::front_end, "dft_front_end");
  metal::shared_queue::note_commit_order(cb);
  // The ablation decision dies with this buffer (dev doc 6.140): this engine names its OWN label, so
  // shared_burst::commit() - the one place that normally drops the entry - never sees it. Left behind, the
  // entry would be inherited by whichever buffer Metal allocates at the same address next.
  shared_burst::forget_ablation(cb);
  [cb commit];
  dft_stats_commit(nof_transforms);
  if (e->has_lane_slot) {
    metal::gpu_lane_probe::register_front_end_commit(cb, e->lane_slot);
  }
  metal::shared_queue::notify_commit(cb, metal::shared_queue::queue_kind::front_end);
  e->last_committed_cb = cb;
}


/// Reports a refused radio-input request ONCE and tells the caller to stage its own input.
///
/// Not an error: the caller (the OFDM demodulator) falls back to filling the engine's float2 ring,
/// which is what it did before the input could come from the radio buffer. It is worth one warning
/// because it means the zero-copy input is not happening for the whole run.
bool refuse_time_input(dft_engine_impl* engine, const dft_metal_engine::grid_write& write, const char* reason)
{
  static bool warned = false;
  if (!warned) {
    warned = true;
    ocudulog::fetch_basic_logger("PHY").warning(
        "Metal DFT: the transform input cannot be taken from the radio buffer ({}); the caller stages it on the host",
        reason);
  }
  (void)engine;
  (void)write;
  return false;
}

/// \brief Whether this run forces the transform INPUT to be staged instead of wrapped zero-copy.
///
/// WHY IT EXISTS. The front end's transforms read the radio's samples through a zero-copy page mapping
/// (\c newBufferWithBytesNoCopy), and on air that command buffer is resident ~452us while the whole
/// front end's execution is 10.6us a slot (dev doc 6.77). The remaining candidates for that residency are
/// the input path and what else rides the buffer, and the only way to separate them is to make the input
/// arrive through ordinary device memory once: this switch does exactly that, at ONE call site
/// (submit_slot_grid_write's \c in), so the GRID and the engine's output ring keep their zero-copy
/// mappings - staging those would be the trap wrap_buffer()'s own note records (a copied grid is a grid
/// the GPU writes and the host reads, i.e. garbage symbols).
///
/// It selects the route the engine ALREADY takes when a wrap is refused (the same \c newBufferWithBytes
/// fallback, counted by \c staged in the "dft radio inputs" check), so it is a measurement arm and not a
/// new mechanism: the bytes the kernels read are identical.
///
/// ★★ IT IS AN ARM AGAIN, NOT A MODE DEFAULT (2026-09-28, design document 6.151⑨). For a few hours this
/// function also returned TRUE whenever the published mode was \c cpu_gpu, on the theory that the
/// zero-copy read of the radio's pages was what broke the uplink's control plane in that mode. **That
/// theory is refuted by two legs, and the default was withdrawn:**
///  * leg \c p111 (dft+grid, staged BY DEFAULT) reported `radio_inputs=514332 wrap_copies=514332
///    radio_zero_copy=0` - every input copied - and stormed exactly like the wrap legs (2179 PRACH
///    detections, 162 discarded SDUs, the phone's SR back down to 103 against the clean legs' ~2100);
///  * leg \c p112 (`LEG_CG_MODULES=grid`, at the same poor link margin, PHR +10 dB) is completely clean
///    (PRACH=1, 0 discards, SR 2159) - and its own startup line says the grid is written from the HOST
///    there (a CPU DFT provides no device grid write), so the clean/storm boundary is "is the DEVICE grid
///    write active", not "which memory do the transforms read".
///  * the default also had a measured price: the staged route allocates one MTLBuffer per transform
///    (514332 of them in p111), and the uplink hop's median went from **993-997us (wrap: p100/p109) to
///    1542-1547us (staged: p111/p105)** - a ~550us per hop cost for no gain.
/// ⇒ keep this knob OFF unless an experiment asks for it, and do not re-derive the mode default from the
///   old cross-arm correlation: that correlation was confounded (see 6.151⑨). The mechanism behind the
///   storm now lives on the other half of the pair - the device-written grid and whoever reads it.
bool stage_input_requested()
{
  const char* env = std::getenv("OCUDU_DFT_STAGE_INPUT");
  return (env != nullptr) && (std::strtoul(env, nullptr, 10) != 0);
}

id<MTLBuffer> wrap_buffer(dft_engine_impl* engine, const void* ptr, size_t length)
{
  auto it = engine->buffer_cache.find(ptr);
  if (it != engine->buffer_cache.end()) {
    if (length <= it->second.second) {
      return it->second.first;
    }
    ocudulog::fetch_basic_logger("PHY").warning(
        "Metal DFT: zero-copy cache hit with a larger request ({} > cached {}): re-wrapping the buffer",
        length,
        it->second.second);
  }
  // The mapping may never cover more than the allocation it starts in, and it must start on a page:
  // the length is rounded with the RUNTIME page size (4 KiB on Linux, 16 KiB on Apple Silicon - a
  // hard-coded 4096 both fails the alignment and overstates the block), and when the process-wide
  // registry knows which aligned_alloc block the pointer belongs to, the rounded length is clamped to
  // what is left of it. A pointer the registry does not describe keeps the historical behaviour (the
  // caller's length is taken at face value).
  void*  alloc_base = nullptr;
  size_t alloc_size = 0;
  bool   alloc_known = compat::describe_aligned_allocation(ptr, &alloc_base, &alloc_size);
  const size_t page = compat::page_size();
  size_t       aligned = 0;
  if (alloc_known) {
    const size_t offset = static_cast<size_t>(static_cast<const char*>(ptr) - static_cast<const char*>(alloc_base));
    const size_t usable = (alloc_size > offset) ? (alloc_size - offset) : 0;
    // The allocation is page rounded by construction, so the largest page multiple that fits in it is
    // its own remainder: round DOWN to it. Rounding UP past the allocation is the over-map the old code
    // did, and refusing instead is worse than that: a refusal falls back to a COPY, and this engine
    // hands out the grid - a buffer the GPU keeps writing to - so a cached copy is a grid the
    // demodulator reads but nobody ever writes (measured on air: garbage symbols, negative SINR, RLF).
    aligned = (usable / page) * page;
    if (aligned < length) {
      aligned = 0; // the request really does not fit in the allocation: stage a copy
    }
  } else {
    // A pointer the registry does not describe: the caller owns the contract (historical behaviour).
    aligned = ((length + page - 1) / page) * page;
  }
  id<MTLBuffer> buf = nil;
  if (aligned != 0) {
    buf = [dft_resources().device newBufferWithBytesNoCopy:(void*)ptr
                                                    length:aligned
                                                   options:MTLResourceStorageModeShared
                                               deallocator:nil];
  }
  size_t mapped = aligned;
  if (buf == nil) {
    dft_stats_wrap_copy();
    // The same event in the lane-wide counter. The local one stays because the "dft radio inputs"
    // check is stated in terms of it.
    phy_pipeline_crossings::count_host_write_site("dft: input copied to the device (wrap refused)", length);
    buf = [dft_resources().device newBufferWithBytes:ptr length:length options:MTLResourceStorageModeShared];
    // The COPY holds `length` bytes, not the page-rounded length: recording `aligned` here would let a
    // later, larger request (<= aligned) hit this cache entry and bind a buffer shorter than it reads -
    // the kernel would then read past the copy and produce garbage without anything failing.
    mapped = length;
  }
  engine->buffer_cache[ptr] = std::make_pair(buf, mapped);
  return buf;
}

/// \brief Maps the grid a transform writes: the process-wide cache on the release path, this engine's own
///        private one otherwise.
///
/// Why the release path may not use the private cache: two \c MTLBuffer objects over one address are
/// UNORDERED to Metal - a buffer-scope barrier does not relate them and neither does the encoder boundary
/// (measured 200/200: cases C..E and case G of wip/metal_alias_order.mm). The stages that adopt a released
/// block read the grid through \c shared_queue::wrap_no_copy(), which is keyed by address and hands out
/// the mapping that covers the request, so mapping the grid there too is what makes the adopter bind the
/// SAME object - and one object with an encoder boundary between the producer and the consumers IS ordered
/// (case F, 200/200). With the private cache the DFT would write an object nobody reads: the P0 signature,
/// silent wrong data.
///
/// \param[out] offset Byte offset of \p grid_base inside the returned mapping: the shared cache hands out
///             the mapping of the whole allocation, which may start below the grid.
/// \return The mapping, or nil when it could not be made - the release path REFUSES the dispatch then
///         rather than staging a copy, because a copied grid is a grid the GPU writes and the host reads
///         through a different memory (see wrap_buffer's note on the same trap).
static id<MTLBuffer> wrap_grid(dft_engine_impl* engine, const void* grid_base, size_t grid_bytes, size_t* offset)
{
  *offset = 0;
  if (!block_release_requested()) {
    return wrap_buffer(engine, grid_base, grid_bytes);
  }
  return metal::shared_queue::wrap_no_copy(metal::shared_queue::device(), grid_base, grid_bytes, offset);
}

} // namespace

dft_metal_engine::~dft_metal_engine()
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if (engine != nullptr) {
    discard_open_block(engine);
    // A block that was handed over is NOT ours to close: the adopter commits it, and its dispatches are
    // already encoded (release_block() ended the encoder). Dropping the strong reference here is what the
    // engine owes - the ladder that adopted it holds it for as long as it needs it.
    engine->released_cb = nil;
    engine->buffer_cache.clear();
    std::free(engine->warmup_mem);
    std::free(engine->window_mem);
    delete engine;
    impl = nullptr;
  }
}

/// \brief Whether \c size is of the family the kernel implements (2^k * 3^m, 2..max_size).
static bool dft_size_in_family(unsigned size)
{
  if (size < 2 || size > dft_metal_engine::max_size) {
    return false;
  }
  unsigned rem = size;
  while (rem % 2 == 0) {
    rem /= 2;
  }
  while (rem % 3 == 0) {
    rem /= 3;
  }
  return rem == 1;
}

/// \brief Creates the process-wide device, queue and pipeline if they do not exist yet.
///
/// Size-independent by construction, and that is the point: the pipeline is the object a dispatch is
/// validated against, so it is also what answers whether a size can be dispatched, and a CAPABILITY QUERY
/// has to be able to ask without disturbing a running engine. An earlier version answered the query by
/// constructing a whole engine instead, whose warm-up dispatch perturbed the very ordering the strict-mode
/// tests assert - the query looked pure and was not.
static bool dft_ensure_resources()
{
  std::lock_guard<std::mutex> lock(dft_resources_mutex());
  dft_resources_t& res = dft_resources();
  if (res.device != nil) {
    return true;
  }
  res.device = MTLCreateSystemDefaultDevice();
  if (res.device == nil) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: no Metal device available");
    return false;
  }
  /// \brief Which queue the front-end DFT commits on.
  ///
  /// DEFAULT: the front-end queue (shared_queue::queue()), which is what this engine has always used - the
  /// per-symbol producers have a queue of their own so that the DFT of a slot overlaps the back-end lane of
  /// the previous one.
  ///
  /// OCUDU_DFT_BACKEND_QUEUE=1 commits them on the BACK-END queue instead, which is the queue the receiving
  /// chain's late stages (the estimator and the lane burst) use. That is an EXPERIMENT, not a candidate: with
  /// both stages on one queue, submission order alone orders the DFT before the lane's burst, so the
  /// cross-queue fence the burst used to encode stops being what provides the
  /// ordering - while still being encoded, so the two arms differ ONLY in whether the ordering crosses a
  /// queue. Its purpose is to price the fence, which is the precondition for design document 5.9's step 1:
  /// D1 wants the DFT on the lane's queue, and that change is only worth its cost if the cross-queue relation
  /// is what is expensive. If the two arms read the same, the fence is free and D1 becomes purely about the
  /// 1.83 CPU commits per hop it removes.
  auto dft_queue = []() {
    // D1 step 1: a block that may be RELEASED belongs to whoever commits it, and that is the lane, on
    // the back-end queue - a command buffer is bound to the queue that created it, so a block created
    // on the front-end queue could not be adopted into the lane's chain. Arming the release therefore
    // selects the queue as well; the two are one decision, not two knobs to keep in step.
    if (block_release_requested()) {
      std::fprintf(stderr,
                   "[dft_release] D1 step 1: the DFT's open block is handed over uncommitted "
                   "(the default since 5.9.49), so it is created on the BACK-END queue - the queue the "
                   "lane commits on\n");
      return metal::shared_queue::backend_queue();
    }
    const char* env = std::getenv("OCUDU_DFT_BACKEND_QUEUE");
    if ((env != nullptr) && (std::strtoul(env, nullptr, 10) != 0)) {
      std::fprintf(stderr,
                   "[dft_queue] EXPERIMENT: the front-end DFT commits on the BACK-END queue "
                   "(OCUDU_DFT_BACKEND_QUEUE=1)\n");
      return metal::shared_queue::backend_queue();
    }
    return metal::shared_queue::queue();
  };
  res.queue = dft_queue();

  NSString* lib_path = resolve_dft_metallib_path();
  if (lib_path == nil) {
    ocudulog::fetch_basic_logger("PHY").error(
        "Metal DFT: pre-compiled shader library 'ocudu_dft.metallib' not found (searched the configure-time "
        "path, next to the executable, and the working directory)");
    return false;
  }
  NSError*       error   = nil;
  id<MTLLibrary> library = [res.device newLibraryWithURL:[NSURL fileURLWithPath:lib_path] error:&error];
  if (library == nil) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: failed to load the shader library {}: {}",
                                              lib_path.UTF8String,
                                              error != nil ? error.localizedDescription.UTF8String : "nil error");
    return false;
  }
  id<MTLFunction> fn = [library newFunctionWithName:@"dft_dit"];
  if (fn == nil) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: kernel 'dft_dit' not found in the shader library");
    return false;
  }
  res.pipeline = [res.device newComputePipelineStateWithFunction:fn error:&error];
  if (res.pipeline == nil) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: pipeline creation failed: {}",
                                              error != nil ? error.localizedDescription.UTF8String : "nil error");
    return false;
  }
  // The pipeline, not the device, is the authority on the threadgroup size (see dft_threads_fit()).
  res.max_tg_threads = res.pipeline.maxTotalThreadsPerThreadgroup;

  ocudulog::fetch_basic_logger("PHY").debug("Metal DFT: loaded pre-compiled shader library {}", lib_path.UTF8String);
  return true;
}

bool dft_metal_engine::init(unsigned size, bool inverse)
{
  // Register the process-exit stats report exactly once (the counters live for the process).
#if defined(OCUDU_METAL_STATS)
  static std::once_flag stats_atexit_flag;
  std::call_once(stats_atexit_flag, []() {
    std::atexit(dft_stats_report);
    register_p0_report(dft_stats_report); // dev doc 6.24: joins the on-demand dump
  });
#endif

  // Factor N = 2^k * 3^m (the kernel's supported family); anything else is rejected here
  // (the factory then falls back per configuration).
  if (!dft_size_in_family(size)) {
    return false;
  }
  {
    unsigned rem = size;
    unsigned k   = 0;
    unsigned m   = 0;
    while (rem % 2 == 0) {
      rem /= 2;
      ++k;
    }
    while (rem % 3 == 0) {
      rem /= 3;
      ++m;
    }
    auto* engine   = new dft_engine_impl();
    impl           = engine;
    engine->n      = size;
    engine->radix2 = k;
    engine->radix3 = m;
  }
  auto* engine      = static_cast<dft_engine_impl*>(impl);
  engine->inverse   = inverse ? 1u : 0u;

  // Device, queue and pipeline are shared process-wide (they are size-independent). On failure the engine
  // object is dropped: nothing has been allocated for this size yet.
  if (!dft_ensure_resources()) {
    discard_open_block(engine);
    delete engine;
    impl = nullptr;
    return false;
  }

  // The pipeline is the authority on the threadgroup size, so the size is accepted only if it takes the
  // threadgroup the kernel will run with (see dft_threads_fit()). Nothing is allocated yet on this path,
  // so refusing costs nothing but the engine object. The factory falls back for THIS size only: a device
  // whose pipeline caps below 1024 keeps the Metal transform for every smaller size.
  if (!dft_threads_fit(size)) {
    ocudulog::fetch_basic_logger("PHY").warning(
        "Metal DFT: size {} needs a threadgroup of {} threads but this device's pipeline accepts at most {} - "
        "using the default DFT implementation for this size",
        size,
        dft_threads_for(size),
        dft_resources().max_tg_threads);
    delete engine;
    impl = nullptr;
    return false;
  }

  // Host-side twiddle table: N/2 entries of exp(-2*pi*i*k/N), page-aligned, zero-copy wrapped. The
  // alignment is the RUNTIME page size: a 4 KiB-aligned pointer is not page aligned where the page is
  // 16 KiB (Apple Silicon), and newBufferWithBytesNoCopy then refuses it - the table used to be copied
  // silently for that reason (the [metal_stats] dft wrap_copies counter now says so if it happens).
  const size_t page     = compat::page_size();
  const size_t tw_bytes = ((static_cast<size_t>(size / 2) * 2 * sizeof(float)) + page - 1) / page * page;
  void*        tw_mem   = nullptr;
  if (::posix_memalign(&tw_mem, page, tw_bytes) != 0 || tw_mem == nullptr) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: twiddle allocation failed");
    delete engine;
    impl = nullptr;
    return false;
  }
  auto* tw = static_cast<float*>(tw_mem);
  for (uint32_t k = 0; k != size / 2; ++k) {
    const double ang = -2.0 * M_PI * static_cast<double>(k) / static_cast<double>(size);
    tw[2 * k]        = static_cast<float>(std::cos(ang));
    tw[2 * k + 1]    = static_cast<float>(std::sin(ang));
  }
  engine->buf_tw = wrap_buffer(engine, tw_mem, tw_bytes);
  if (engine->buf_tw == nil) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: twiddle buffer wrap failed");
    std::free(tw_mem);
    delete engine;
    impl = nullptr;
    return false;
  }

  // Host-side mixed-radix digit-reversal permutation table (the DIT input order), page-aligned,
  // zero-copy wrapped. Factors are processed radix-2 first, then radix-3, matching the kernel.
  const size_t perm_bytes = static_cast<size_t>(size) * sizeof(uint32_t);
  const size_t perm_bytes_rounded = (static_cast<size_t>(perm_bytes) + page - 1) / page * page;
  void*        perm_mem   = nullptr;
  if (::posix_memalign(&perm_mem, page, perm_bytes_rounded) != 0 || perm_mem == nullptr) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: permutation table allocation failed");
    std::free(tw_mem);
    delete engine;
    impl = nullptr;
    return false;
  }
  {
    auto* perm = static_cast<uint32_t*>(perm_mem);
    for (uint32_t i = 0; i != size; ++i) {
      uint32_t rem        = i;
      uint32_t rev        = 0;
      uint32_t remaining  = size;
      // Radix-2 digits (least significant first).
      for (uint32_t q = 0; q != engine->radix2; ++q) {
        remaining /= 2;
        rev += (rem % 2) * remaining;
        rem /= 2;
      }
      // Radix-3 digits.
      for (uint32_t q = 0; q != engine->radix3; ++q) {
        remaining /= 3;
        rev += (rem % 3) * remaining;
        rem /= 3;
      }
      perm[i] = rev;
    }
  }
  engine->buf_perm = wrap_buffer(engine, perm_mem, perm_bytes_rounded);
  if (engine->buf_perm == nil) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: permutation buffer wrap failed");
    std::free(perm_mem);
    std::free(tw_mem);
    delete engine;
    impl = nullptr;
    return false;
  }

  // Warm-up dispatch (once per process): the first command-buffer commit of each pipeline
  // pays the Metal driver's lazy compile; paying it here keeps it off the packet path.
  {
    static std::atomic<int> warmed{0};
    if (warmed.fetch_add(1, std::memory_order_acq_rel) == 0) {
      const size_t warmup_bytes = ((static_cast<size_t>(size) * 2 * sizeof(float)) + page - 1) / page * page;
      if (::posix_memalign(&engine->warmup_mem, page, warmup_bytes) == 0) {
        std::memset(engine->warmup_mem, 0, warmup_bytes);
        (void)run(engine->warmup_mem, engine->warmup_mem, 1);
      }
    }
  }

  return true;
}

bool dft_metal_engine::is_size_runnable(unsigned size)
{
  // The same two predicates init() applies, and only those two: a second copy of the rule would be one more
  // place for the query and the dispatch to disagree, which is the failure this method exists to expose.
  //
  // What it must NOT do is construct an engine. init() also builds the size's tables and runs the warm-up
  // dispatch, and those touch process-wide state - an earlier version of this method built a scratch engine
  // to reuse the predicate verbatim, and that warm-up perturbed the ordering the strict-mode tests assert.
  // A capability query has to be answerable without disturbing a running engine.
  return dft_size_in_family(size) && dft_ensure_resources() && dft_threads_fit(size);
}

bool dft_metal_engine::submit_slot(const void* in, void* out, unsigned slot)
{
  if (slot >= max_batch_slots) {
    return false;
  }
  bool ok = submit_at(in, out, 1, slot, false);
  if (ok) {
    // Remember the slot's command buffer so a pipelined caller can wait for this transform only
    // (wait_all() would also wait for the newer submissions and flatten the pipeline).
    dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
    // While a block accumulates, the transform is in the OPEN buffer and nothing was committed yet.
    note_slot_submission(engine, slot, block_accumulating(engine) ? engine->open_cb : engine->last_committed_cb);
    // The pipeline depth the diagnostic reports: the slots that hold an un-waited transform. It is what
    // "in flight" means for this engine, and it stays bounded by max_batch_slots however few waits the
    // caller pays (see dft_stats_note_depth()).
    uint64_t depth = 0;
    for (unsigned i = 0; i != max_batch_slots; ++i) {
      depth += engine->slot_pending[i] ? 1u : 0u;
    }
    dft_stats_note_depth(depth);
  }
  return ok;
}

bool dft_metal_engine::begin_block()
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if ((engine == nullptr) || !block_batching_requested()) {
    return false;
  }
  if (engine->open_cb != nil) {
    return true; // already open
  }
  // The block's command buffer is created when the caller says the block starts: from here until
  // commit_open() every transform is encoded into it.
  engine->open_cb = [dft_resources().queue commandBuffer];
  if (engine->open_cb == nil) {
    return false;
  }
  engine->open_enc = [engine->open_cb computeCommandEncoder];
  if (engine->open_enc == nil) {
    engine->open_cb = nil;
    return false;
  }
  engine->open_transforms = 0;
  // The ABLATION arm's decision for this block (dev doc 6.140), taken as soon as the buffer exists: the
  // front end encodes its grid write itself, so it has to ASK - and asking first is what makes the answer
  // the same one the lane's commit will read for the same buffer.
  engine->open_ablated = shared_burst::ablate_stage_for_cb(engine->open_cb, shared_burst::front_end_stage());
  // Q9-F4: a new block starts with an empty deferral. Nothing can be pending here (every end of a block
  // flushes or clears), and clearing anyway is what keeps a deferred transform from one block out of the
  // next one's encoder - the one way this mechanism could silently write a grid of the wrong slot.
  clear_pending_front_end(engine);
  return true;
}

bool dft_metal_engine::commit_open()
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if ((engine == nullptr) || (engine->open_cb == nil) || (engine->open_enc == nil)) {
    return false;
  }
  // Q9-F4: everything the front end deferred while this block was open is encoded NOW, as one dispatch,
  // before the encoder closes - after that there is no encoder to put it in.
  flush_pending_front_end(engine);
  id<MTLCommandBuffer>         cb  = engine->open_cb;
  id<MTLComputeCommandEncoder> enc = engine->open_enc;
  const uint64_t               nof = engine->open_transforms;
  engine->open_ablated    = false;
  engine->open_cb         = nil;
  engine->open_enc        = nil;
  engine->open_transforms = 0;
  [enc endEncoding];
  if (nof == 0) {
    // Nothing was encoded: the block produced no work, so there is nothing to commit. (The command
    // buffer is dropped; a transform that was refused by the caller never reached the engine.)
    return true;
  }
  commit_front_end(engine, cb, nof);
  return true;
}

bool dft_metal_engine::has_open() const
{
  const auto* engine = static_cast<const dft_engine_impl*>(impl);
  return (engine != nullptr) && (engine->open_cb != nil);
}

bool dft_metal_engine::block_release_enabled()
{
  return block_release_requested();
}

bool dft_metal_engine::early_token_release_enabled()
{
  return release_tokens_early_requested();
}

dft_metal_engine::token_release_stats_t dft_metal_engine::token_release_stats()
{
  token_release_stats_t out;
#if defined(OCUDU_METAL_STATS)
  out.early_signals = dft_stats().token_early_signals.load(std::memory_order_relaxed);
  out.by_event      = dft_stats().token_sets_by_event.load(std::memory_order_relaxed);
  out.by_complete   = dft_stats().token_sets_by_complete.load(std::memory_order_relaxed);
#endif
  return out;
}

dft_metal_engine::batch_stats_t dft_metal_engine::batch_stats()
{
  batch_stats_t out;
  out.override_value = front_end_batch_override();
#if defined(OCUDU_METAL_STATS)
  // THE GUARD IS THE POINT, not the two counters. dft_stats() is defined INSIDE the OCUDU_METAL_STATS block
  // above (it disappears with the aid), so every call to it has to sit in a guard too - and these two did not,
  // while token_release_stats() above guards the identical call. The result was a tree that could not be
  // configured with the stats aid off AT ALL, which is the default everywhere except this workstream's own
  // macOS legs. It hid for the same reason the watchdog's field did: an incremental build never recompiled this
  // object, and a fresh configure and build fails immediately - the trap M4's "the probes can be switched off
  // and it still compiles" check exists to catch. With the aid off, told_symbols and cap fall back to the
  // defaults the struct already declares (0 and 1), which is what "no instrumentation" should report.
  out.told_symbols = dft_stats().slot_symbols.load(std::memory_order_relaxed);
  out.cap          = front_end_batch_cap(out.told_symbols);
  out.dispatches   = dft_stats().batch_dispatches.load(std::memory_order_relaxed);
  out.transforms   = dft_stats().batch_transforms.load(std::memory_order_relaxed);
#endif
  return out;
}

bool dft_metal_engine::retain_for_block(const keep_alive& token)
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  // Nothing is retained without an open block: the caller keeps ownership, which is what leaves every path
  // that does not batch (and every caller that does not know about tokens) exactly as it was.
  if ((engine == nullptr) || (engine->open_cb == nil) || (token.release == nullptr)) {
    return false;
  }
  engine->open_tokens.push_back(token);
  engine->open_token_times.push_back(hold_clock::now());
  dft_stats_keepalive();
  return true;
}

void* dft_metal_engine::release_block(const void* grid_base)
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  // DEFAULT OFF: without the knob this answers nullptr and NOTHING else happens - not even the encoder
  // is touched, so the factory path cannot be disturbed by the release path existing (D1 step 1's
  // criterion). The check comes first for exactly that reason.
  if ((engine == nullptr) || !block_release_requested() || (engine->open_cb == nil)) {
    return nullptr;
  }
  id<MTLCommandBuffer> cb = engine->open_cb;
  const uint64_t       nof = engine->open_transforms;
  // Q9-F4: the deferred transforms of this block are encoded as one dispatch into it before the encoder is
  // closed and the buffer handed over - the adopter appends its own dispatches AFTER them, so the grid is
  // produced before anything that reads it.
  flush_pending_front_end(engine);
  // Close the encoder before handing over: the adopter opens its own (shared_burst::take_released() takes
  // the buffer only), and the boundary between the two encoders is what orders the adopter's first dispatch
  // after this block's dispatches for the SAME buffer object (see wrap_grid()).
  if (engine->open_enc != nil) {
    [engine->open_enc endEncoding];
  }
  engine->open_ablated    = false;
  engine->open_enc        = nil;
  engine->open_cb         = nil;
  engine->open_transforms = 0;
  if (nof == 0) {
    // Nothing was encoded: there is no work to hand over and the buffer is dropped, exactly as
    // commit_open() drops an empty block.
    return nullptr;
  }
  // The slots keep slot_pending set - the host still must not read their output - and are marked as
  // released, so a later wait_slot() is recognised and refused instead of quietly satisfied. The command
  // buffer itself is held STRONG: the handle below is a +0 reference (see the impl struct).
  for (unsigned i = 0; i != max_batch_slots; ++i) {
    if (engine->slot_cb[i] == cb) {
      engine->slot_released[i] = true;
    }
  }
  engine->released_cb = cb;
  dft_stats_release();
  // NOT commit_front_end(): no commit, no front-end fence signal, no front-end chain publication, no
  // dft commit counter. The caller submits this buffer, and everything a commit owes moves with it
  // (see the header).
  //
  // The deposit is what actually carries the buffer to its consumer, which runs on another thread and
  // looks it up by the grid it is about to read (shared_burst::deposit_released()).
  //
  // The input tokens travel with it: armed on the completion (the adopter commits the buffer, and that is
  // when the transforms finally read the radio's samples), and released by the registry if the deposit is
  // DROPPED instead - a handover nobody claimed is never committed, so its completion would never come.
  //
  // P2-E (OCUDU_DFT_RELEASE_TOKENS_EARLY=1): the buffer also SIGNALS the moment its last input-reading
  // dispatch has run, and the tokens are released there instead - because with the hand-over the completion
  // is the end of the WHOLE HOP, while only this block's transforms read the input (the estimator and
  // everything after it read the grid they wrote). The signal is encoded HERE, after the encoder was closed
  // above and before the buffer is handed over: `encodeSignalEvent:` is a command-buffer-level call that
  // Metal refuses while an encoder is active, and a signal is ordered after everything encoded before it -
  // which is what puts it after the transforms and before the adopter's first dispatch. Nothing is added to
  // the submission itself: one extra command in a buffer that already exists (V4: cbs/lane unchanged).
  const uint64_t early_generation =
      (!engine->open_tokens.empty() && release_tokens_early_requested()) ? encode_token_release_signal(cb) : 0;
  const size_t nof_tokens = engine->open_tokens.size();
  std::vector<hold_clock::time_point> token_times;
  token_times.swap(engine->open_token_times);
  std::shared_ptr<block_token_set> tokens = arm_tokens_on_complete(cb,
                                                                  std::move(engine->open_tokens),
                                                                  std::move(token_times),
                                                                  engine->lane_slot,
                                                                  engine->has_lane_slot,
                                                                  early_generation);
  // The grid-production fence (D1-A, 5.9.13): a HOST reader of this grid - the PUCCH - waits on this
  // generation, because with the hand-over the grid is produced at the LANE's commit and a host read is not
  // ordered against it at all. Armed here, on the buffer that will carry the grid, before it is handed over.
  const uint64_t generation = metal::shared_queue::grid_ready_signal(cb);
  // The SLOT is half of the key (5.9.15): the grid's storage address alone is reused by the pool from one
  // slot to the next, and a consumer served the wrong slot's block reads a grid nobody wrote.
  metal::shared_burst::deposit_released(
      grid_base, engine->lane_slot, cb, generation, [tokens]() { release_block_tokens(tokens); });
  // Q9-F2 (dev doc 6.19): the deposit gets a front-end record of its own. Until this call the front-end series
  // was fed by commit_front_end() alone, and with the hand-over armed (the default) that function is NOT the
  // one that commits these blocks - the lane does, or the registry's sweep - so an air leg printed no
  // front-end timeline at all, exactly for the blocks whose GPU window the stall investigations needed. The
  // registration is by (slot), i.e. one group per slot as before, and the probe reads the timestamps when the
  // block completes - which may be long after its slot's group closed (see its carried-block readings).
  if (engine->has_lane_slot) {
    metal::gpu_lane_probe::register_front_end_commit(cb, engine->lane_slot);
  }
  // Per-deposit line, keyed by the grid the hop will look up: this and the take-side line in the estimator
  // are what say whether the two ends name the SAME address (D1 diagnostics, 5.9.11). Rate-limited, because
  // a healthy run has one per slot.
  {
    static std::atomic<unsigned> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 64) {
      // DEBUG, like the rest of the D1 handshake lines (see d1_trace() in ocudu_metal_burst.mm).
      //
      // NOTE: the line printed three fields from four arguments - `nof` was passed and never consumed by the
      // old %p/%p/%zu. The fields are kept exactly as they were printed (cb, grid, tokens=nof_tokens) rather
      // than quietly gaining a fourth, because fmt refuses an argument without a placeholder and a reader
      // comparing this line across legs must see the same three numbers.
      auto& logger = ocudulog::fetch_basic_logger("PHY");
      if (logger.debug.enabled()) {
        logger.debug("[d1_handover] deposit cb={} grid={} tokens={}", fmt::ptr((__bridge const void*)cb), fmt::ptr(grid_base), nof_tokens);
      }
    }
  }
  dft_handover_heartbeat("release");
  return (__bridge void*) cb;
}

/// Reports a wait that cannot be honoured because the slot's transform was handed over. Once, loudly:
/// the caller that released the block promised the host would not read its output, so this is a wiring
/// defect and the data the caller is about to read may not be there yet.
static void report_released_wait(unsigned slot)
{
  dft_stats_released_wait();
  static bool reported = false;
  if (!reported) {
    reported = true;
    ocudulog::fetch_basic_logger("PHY").error(
        "Metal DFT: wait_slot({}) cannot be honoured - this slot's transform went out with a block that was "
        "handed over uncommitted (release_block()), so this engine no longer owns its submission. The caller "
        "that released the block must guarantee nothing on the host reads the slot's output before the "
        "adopter commits it; the wait is skipped, not satisfied",
        slot);
  }
}

bool dft_metal_engine::wait_slot(unsigned slot)
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if ((engine == nullptr) || (slot >= max_batch_slots) || !engine->slot_pending[slot]) {
    return true;
  }
  if (engine->slot_released[slot]) {
    // Handed over (release_block()): there is no command buffer of this engine's to wait for - the
    // adopter commits it. Refuse instead of returning as a satisfied wait, which is what would let the
    // caller read a grid the GPU has not written yet without anything saying so.
    report_released_wait(slot);
    return false;
  }
  // The transform of this slot may still be sitting in the OPEN command buffer of its block: commit it
  // first, or the wait below would target a buffer that has not been committed at all.
  // The COMMIT instant goes with the wait (dev doc 6.150 (6), M2b): the driver's submission-time work sits between
  // here and the wait, and that interval is what M2's wait-only window could not see.
  const auto commit_begin = std::chrono::steady_clock::now();
  if (engine->open_cb != nil) {
    (void)commit_open();
  }
  id<MTLCommandBuffer> cmd_buf = engine->slot_cb[slot];
  engine->slot_pending[slot]   = false;
  engine->slot_cb[slot]        = nil;
  // Account for the slot wait so [metal_stats] reports the real in-flight depth (the ring keeps
  // up to `pipeline depth` transforms in flight instead of one).
  dft_stats_wait();
  // [ul_dft_wait]: the host time this wait costs. Records the WHOLE waitUntilCompleted, which is the instant the
  // synchronization actually occupies the caller - not the GPU span (last_gpu_us) of the buffer it waits for.
  const auto wait_begin = std::chrono::steady_clock::now();
  [cmd_buf waitUntilCompleted];
  const auto wait_end    = std::chrono::steady_clock::now();
  const auto ns          = [](std::chrono::steady_clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
  };
  // The WINDOWS, not only the length: the receive side tests its own windows against each of them (dev doc 6.150
  // (6)). The GPU span is converted with the offset the host observes at the end of the wait, so no assumption
  // about the two clocks sharing an epoch is needed - and the offset itself is reported, which is what turns that
  // assumption into a reading (it should be small and positive).
  int64_t gpu_begin_ns = 0;
  int64_t gpu_end_ns   = 0;
  int64_t gpu_off_ns   = 0;
  if ((cmd_buf.GPUStartTime > 0.0) && (cmd_buf.GPUEndTime > 0.0)) {
    gpu_begin_ns = static_cast<int64_t>(cmd_buf.GPUStartTime * 1e9);
    gpu_end_ns   = static_cast<int64_t>(cmd_buf.GPUEndTime * 1e9);
    gpu_off_ns   = ns(wait_end) - gpu_end_ns;
  }
  ul_pipeline_probe::get().record_dft_wait(
      std::chrono::duration_cast<std::chrono::nanoseconds>(wait_end - wait_begin).count(),
      ns(wait_begin),
      ns(wait_end),
      ns(commit_begin),
      gpu_begin_ns,
      gpu_end_ns,
      gpu_off_ns);
  if (cmd_buf.status != MTLCommandBufferStatusCompleted) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: slot {} command buffer failed with status {}",
                                              slot,
                                              static_cast<unsigned long>(cmd_buf.status));
    return false;
  }
  if (cmd_buf.GPUStartTime > 0.0 && cmd_buf.GPUEndTime > 0.0) {
    engine->last_gpu_us = (cmd_buf.GPUEndTime - cmd_buf.GPUStartTime) * 1e6;
  }
  return true;
}

bool dft_metal_engine::wait_all()
{
  // \note Static by design (it drains the whole front-end chain, not one engine's work), so it cannot
  //       commit an open block itself: the caller does it first (see dft_processor_metal::wait()).
  // Every DFT instance commits on the front-end queue and publishes there, so this drains this
  // engine's own work (and every other front-end commit) - not the back-end stages' command
  // buffers, which run on a queue of their own (see shared_queue::queue_kind).
  return metal::shared_queue::wait_all_committed(metal::shared_queue::queue_kind::front_end);
}

bool dft_metal_engine::set_grid_write_window(const void* window, unsigned nof_entries)
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if (engine == nullptr) {
    return false;
  }

  // Clear the table (no write applies a window).
  if (window == nullptr || nof_entries == 0) {
    engine->buf_window = nil;
    engine->has_window = false;
    std::free(engine->window_mem);
    engine->window_mem   = nullptr;
    engine->window_bytes = 0;
    return true;
  }

  // The table is constant for the lifetime of the demodulator, so it is copied into an engine-owned page-aligned
  // buffer (a no-copy wrap needs a page-aligned base covering whole pages) and wrapped once.
  const size_t page     = compat::page_size();
  const size_t bytes    = static_cast<size_t>(nof_entries) * 2 * sizeof(float);
  const size_t rounded  = ((bytes + page - 1) / page) * page;
  void*        previous = engine->window_mem;
  void*        mem      = nullptr;
  if (::posix_memalign(&mem, page, rounded) != 0 || mem == nullptr) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: grid-write window allocation failed");
    return false;
  }
  std::memcpy(mem, window, bytes);
  engine->window_mem   = mem;
  engine->window_bytes = rounded;
  std::free(previous);

  engine->buf_window = wrap_buffer(engine, mem, rounded);
  if (engine->buf_window == nil) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: grid-write window buffer wrap failed");
    engine->has_window = false;
    return false;
  }
  engine->has_window = true;
  return true;
}


bool dft_metal_engine::submit_slot_grid_write(const void* in, void* out, unsigned slot, const grid_write& write)
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if (engine == nullptr || dft_resources().pipeline == nil) {
    return false;
  }
  if (slot >= max_batch_slots || write.grid_base == nullptr || write.nof_subc == 0) {
    return false;
  }

  // The buffers cover the whole batch (all slots), as in submit_at(): a ring caller reuses them without re-wrapping.
  const size_t  bytes  = static_cast<size_t>(engine->n) * max_batch_slots * 2 * sizeof(float);
  id<MTLBuffer> b_in   = wrap_buffer(engine, in, bytes);
  id<MTLBuffer> b_out  = wrap_buffer(engine, out, bytes);
  // The grid goes through the cache its CONSUMERS use whenever the block may be handed over (see
  // wrap_grid): the offset is where the grid starts inside that mapping, and it travels to the kernel as
  // the buffer binding's offset - the kernel's own dst_offset stays relative to the grid.
  size_t        grid_off = 0;
  id<MTLBuffer> b_grid   = wrap_grid(engine, write.grid_base, write.grid_bytes, &grid_off);
  if (b_in == nil || b_out == nil || b_grid == nil) {
    return false;
  }

  // Input straight from the radio buffer (see grid_write::time_samples): the WHOLE allocation is
  // wrapped - it is the same pointer and the same length for every symbol of the slot, so the
  // mapping is created once - and the slice's offset travels to the kernel. A slice whose
  // allocation is unknown, or that does not fit in it, is refused: the caller stages its own input.
  dft_input_block input   = {0u, 0u, 1.0F, 0u};
  id<MTLBuffer>   b_in16  = b_in; // a stand-in: the kernel only reads it when is_ci16 = 0
  if (write.time_samples != nullptr) {
    void*  alloc_base = nullptr;
    size_t alloc_size = 0;
    if (!compat::describe_aligned_allocation(write.time_samples, &alloc_base, &alloc_size)) {
      return refuse_time_input(engine, write, "the samples are not in a page-aligned allocation");
    }
    const size_t offset_bytes = static_cast<size_t>(static_cast<const char*>(write.time_samples) -
                                                    static_cast<const char*>(alloc_base));
    const size_t end_bytes =
        offset_bytes + std::max<size_t>(write.time_samples_bytes,
                                        (static_cast<size_t>(write.time_window_start) + engine->n) * 2 * sizeof(int16_t));
    if (end_bytes > alloc_size) {
      return refuse_time_input(engine, write, "the symbol does not fit in the allocation");
    }
    if (stage_input_requested()) {
      // Q25 measurement arm (see stage_input_requested): the SAME samples, in device memory the engine
      // owns, so the transform no longer reads the radio's zero-copy mapping. The slice starts at the
      // symbol the caller named, so the kernel's element offset is the window start alone - the
      // allocation-relative offset above is dropped with the allocation. Counted as staged, which is the
      // counter the "dft radio inputs" contract check reports, so the arm says so in its own log.
      const size_t slice_bytes =
          (static_cast<size_t>(write.time_window_start) + engine->n) * 2 * sizeof(int16_t);
      b_in16 = [dft_resources().device newBufferWithBytes:write.time_samples
                                                   length:slice_bytes
                                                  options:MTLResourceStorageModeShared];
      if (b_in16 == nil) {
        return refuse_time_input(engine, write, "staging the radio buffer failed");
      }
      dft_stats_wrap_copy();
      dft_stats_radio_input();
      input.is_ci16 = 1u;
      input.offset  = write.time_window_start;
      input.gain    = write.time_gain;
    } else {
      id<MTLBuffer> b = wrap_buffer(engine, alloc_base, alloc_size);
      if (b == nil) {
        return refuse_time_input(engine, write, "wrapping the radio buffer failed");
      }
      b_in16        = b;
      input.is_ci16 = 1u;
      dft_stats_radio_input();
      // ... and this is the count the FUSED lane's claim rests on and the SPLIT mode's default removes
      // (6.151⑨): the transform is about to read the radio's own pages.
      dft_stats_radio_zero_copy();
      // The kernel reads from the ALLOCATION base it was handed, so the offset is the slice's own
      // offset plus the window start within it (the cyclic prefix the transform skips).
      input.offset = static_cast<uint32_t>(offset_bytes / (2 * sizeof(int16_t))) + write.time_window_start;
      input.gain   = write.time_gain;
    }
  }

  const dft_grid_write_block params = {1u,
                                       write.nof_subc,
                                       write.dst_offset,
                                       write.map_offset % engine->n,
                                       write.phase_re,
                                       write.phase_im,
                                       (write.apply_window && engine->has_window) ? 1u : 0u,
                                       0u};
  // Element offset of the transform within the input it reads: the ring slot when the input is the
  // engine's float2 batch, and ZERO when it is the radio's buffer - that one holds this transform's
  // samples alone and the per-transform offsets travel in the input table instead.
  const uint32_t base = (input.is_ci16 != 0u) ? 0u : (slot * engine->n);

  // ---- Q9-F4 (dev doc 6.30): defer this transform into the block's ONE dispatch, or encode it alone ----
  //
  // Deferred only when all three hold: the knob asks for it, a block is open (there is an uncommitted
  // command buffer to defer INTO - with the hand-over armed that is the whole hop, so the device executes
  // the very same dispatches in the very same order), and the input is the RADIO's (its slices are offsets
  // into one allocation the block keeps alive; the staged float2 ring can be overwritten by the caller
  // before a deferred encode would read it).
  const unsigned batch_max = front_end_batch_cap(engine->slot_symbols);
  if ((batch_max > 1u) && (input.is_ci16 != 0u) && block_accumulating(engine)) {
    // (1) A group only ever holds transforms that share the bindings the dispatch cannot vary per
    //     threadgroup - the grid mapping (with its offset), the radio allocation, and the float2 ring the
    //     kernel ignores while the write is active but still has to be bound. Anything else ends the group.
    if (!engine->pending_transforms.empty() &&
        ((engine->pending_grid != b_grid) || (engine->pending_grid_off != grid_off) ||
         (engine->pending_in16 != b_in16) || (engine->pending_in != b_in) || (engine->pending_out != b_out) ||
         (engine->pending_base != base))) {
      flush_pending_front_end(engine);
    }
    // (2) The kernel reads the input of threadgroup `tgid` at `ip[tgid].offset + tgid * n + perm[i]` - the
    //     batch layout, one transform per threadgroup. The RADIO's symbols are not one transform apart:
    //     each slice is `cp + n` samples and the cyclic-prefix skip is folded into its offset, so a table
    //     entry is the slice's own offset MINUS that stride. A slice closer to the allocation base than
    //     its own stride (possible only if a caller handed over overlapping slices) cannot be expressed in
    //     the batch layout at all: the group is closed and this transform starts the next one, where the
    //     stride is zero. MUST come before (3): ending a group clears the bindings it was started with.
    size_t index  = engine->pending_transforms.size();
    auto   stride = static_cast<uint64_t>(index) * engine->n;
    if ((index != 0) && (static_cast<uint64_t>(input.offset) < stride)) {
      flush_pending_front_end(engine);
      index  = 0;
      stride = 0;
    }
    // (3) A fresh group records the bindings every one of its transforms will be dispatched with.
    if (engine->pending_transforms.empty()) {
      engine->pending_grid     = b_grid;
      engine->pending_grid_off = grid_off;
      engine->pending_in16     = b_in16;
      engine->pending_in       = b_in;
      engine->pending_out      = b_out;
      engine->pending_base     = base;
    }
    // (4) The deferred transform, with its input offset made relative to the stride the kernel adds.
    dft_input_block entry = input;
    entry.offset          = static_cast<uint32_t>(static_cast<uint64_t>(entry.offset) - stride);
    engine->pending_transforms.emplace_back(params, entry);
    // The accounting stays PER TRANSFORM: the block's own counters, the slot bookkeeping and the wait
    // protocol all speak of transforms, and only the ENCODING is batched (see flush_pending_front_end).
    ++engine->open_transforms;
    note_slot_submission(engine, slot, engine->open_cb);
    if (engine->pending_transforms.size() >= batch_max) {
      flush_pending_front_end(engine);
    }
    return true;
  }

  id<MTLCommandBuffer>         cmd_buf = nil;
  id<MTLComputeCommandEncoder> enc     = nil;
  if (!encode_into(engine, &cmd_buf, &enc)) {
    return false;
  }
  encode_grid_write_dispatch(engine, enc, &params, &input, 1u, base, b_in, b_out, b_grid, grid_off, b_in16);
  if (block_accumulating(engine)) {
    // The block's command buffer stays open: the transforms that arrive with it are encoded together and
    // the commit happens when the block ends (see commit_open()). The slot still records WHICH command
    // buffer carries its transform, so a wait for it commits the block first.
    ++engine->open_transforms;
    note_slot_submission(engine, slot, cmd_buf);
    return true;
  }
  [enc endEncoding];
  commit_front_end(engine, cmd_buf, 1);
  note_slot_submission(engine, slot, cmd_buf);
  return true;
}

void dft_metal_engine::set_slot_symbols(unsigned nof_symbols_per_slot)
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if (engine != nullptr) {
    engine->slot_symbols = nof_symbols_per_slot;
  }
#if defined(OCUDU_METAL_STATS)
  dft_stats().slot_symbols.store(nof_symbols_per_slot, std::memory_order_relaxed);
#endif
}

void dft_metal_engine::set_lane_slot(uint64_t slot_index)
{
  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if (engine != nullptr) {
    engine->lane_slot     = slot_index;
    engine->has_lane_slot = true;
  }
}

/// NOTE (5.9.65, user ruling A): the front-end fence's accessors and its self-test lived here. They were
/// retired with the mechanism - see the note in ocudu_metal_queue.h. What orders a grid consumer now is the
/// GRID generation (dft_metal_engine::release_block + shared_queue::grid_ready_*), which is a different
/// event with its own counters, printed on the [metal_stats] dft handover line.



bool dft_metal_engine::submit_at(
    const void* in, void* out, unsigned nof_transforms, unsigned first_slot, bool wait_for_completion)
{

  dft_engine_impl* engine = static_cast<dft_engine_impl*>(impl);
  if (engine == nullptr || dft_resources().pipeline == nil) {
    return false;
  }

  // The buffers cover the whole batch (all slots): a ring caller reuses them without re-wrapping.
  const size_t bytes      = static_cast<size_t>(engine->n) * max_batch_slots * 2 * sizeof(float);
  const size_t byte_begin = static_cast<size_t>(engine->n) * first_slot * 2 * sizeof(float);
  id<MTLBuffer> b_in  = wrap_buffer(engine, in, bytes);
  id<MTLBuffer> b_out = wrap_buffer(engine, out, bytes);
  (void)byte_begin;
  if (b_in == nil || b_out == nil) {
    return false;
  }

  id<MTLCommandBuffer>         cmd_buf = nil;
  id<MTLComputeCommandEncoder> enc     = nil;
  // Q9-F4: a plain transform is encoded AFTER whatever the front end deferred, so the order the callers see
  // is the order the device executes. (The two routes are exclusive for one caller, but "the deferred ones
  // go first" is the only order that keeps a mixed sequence correct.)
  flush_pending_front_end(engine);
  if (!encode_into(engine, &cmd_buf, &enc)) {
    return false;
  }
  // Same ablation arm as the grid write above (dev doc 6.140): this route carries no grid, but it is the
  // same engine's own encoder and it commits under the same `dft_front_end` label, so an arm that covered
  // one and not the other would split that label's population into two kinds of buffer.
  const id<MTLComputePipelineState> ablate_pipe = shared_burst::ablation_noop();
  const bool                         ablated     = engine->open_ablated && (ablate_pipe != nil);
  shared_burst::note_front_end_dispatch(engine->open_cb, ablated);
  [enc setComputePipelineState:(ablated ? ablate_pipe : dft_resources().pipeline)];
  [enc setBuffer:b_in offset:0 atIndex:0];
  [enc setBuffer:b_out offset:0 atIndex:1];
  [enc setBuffer:engine->buf_tw offset:0 atIndex:2];
  [enc setBuffer:engine->buf_perm offset:0 atIndex:3];
  [enc setBytes:&engine->radix2 length:sizeof(uint32_t) atIndex:4];
  [enc setBytes:&engine->radix3 length:sizeof(uint32_t) atIndex:5];
  [enc setBytes:&engine->inverse length:sizeof(uint32_t) atIndex:6];
  const uint32_t base = first_slot * engine->n;
  [enc setBytes:&base length:sizeof(uint32_t) atIndex:7];
  // The kernel names the radio-input arguments, so every dispatch has to bind them: the float2 input
  // stands in for the int16 one and the flag is off, which is exactly the pre-S-7f-6c behaviour.
  const struct {
    uint32_t is_ci16;
    uint32_t offset;
    float    gain;
    uint32_t pad;
  } input = {0u, 0u, 1.0F, 0u};
  [enc setBuffer:b_in offset:0 atIndex:11];
  [enc setBytes:&input length:sizeof(input) atIndex:12];
  // Q9-F4: the grid-write block is bound EXPLICITLY here (it used to be left unbound on this route, which
  // only worked because the kernel never reads it with `active = 0`). It has to be bound now: the kernel
  // reads its multi-transform flag, and the flag of unbound memory is not a value anything can rely on.
  const dft_grid_write_block no_grid_write = {0u, 0u, 0u, 0u, 1.0F, 0.0F, 0u, 0u};
  [enc setBuffer:b_out offset:0 atIndex:8];
  [enc setBuffer:engine->buf_tw offset:0 atIndex:9];
  [enc setBytes:&no_grid_write length:sizeof(no_grid_write) atIndex:10];
  [enc dispatchThreadgroups:MTLSizeMake(nof_transforms, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(dft_threads_for(engine->n), 1, 1)];
  if (block_accumulating(engine)) {
    // Part of a block: the encoder stays OPEN with the command buffer until the block ends (see
    // commit_open() - ending it here would close the buffer the next transform still has to encode
    // into). A caller that asked for accumulation must not ask for a completion wait on a single
    // transform either: there is nothing committed to wait for yet.
    dft_stats_plain_submit(/*with_block=*/true, engine->has_lane_slot);
    ++engine->open_transforms;
    return true;
  }
  // Its own command buffer: the instrument asks WHY (see dft_stats_t::plain_without_block).
  dft_stats_plain_submit(/*with_block=*/false, engine->has_lane_slot);
  [enc endEncoding];
  commit_front_end(engine, cmd_buf, nof_transforms);
  if (!wait_for_completion) {
    return true;
  }
  [cmd_buf waitUntilCompleted];
  dft_stats_wait();
  if (cmd_buf.status != MTLCommandBufferStatusCompleted) {
    ocudulog::fetch_basic_logger("PHY").error("Metal DFT: command buffer failed with status {}",
                                              static_cast<unsigned long>(cmd_buf.status));
    return false;
  }
  if (cmd_buf.GPUStartTime > 0.0 && cmd_buf.GPUEndTime > 0.0) {
    engine->last_gpu_us = (cmd_buf.GPUEndTime - cmd_buf.GPUStartTime) * 1e6;
  } else {
    engine->last_gpu_us = 0.0;
  }
  return true;
}

bool dft_metal_engine::submit(const void* in, void* out, unsigned nof_transforms)
{
  return submit_at(in, out, nof_transforms, 0, false);
}

bool dft_metal_engine::run(const void* in, void* out, unsigned nof_transforms)
{
  return submit_at(in, out, nof_transforms, 0, true);
}

double dft_metal_engine::last_gpu_wait_us() const
{
  const dft_engine_impl* engine = static_cast<const dft_engine_impl*>(impl);
  return engine != nullptr ? engine->last_gpu_us : 0.0;
}

} // namespace metal
} // namespace ocudu
