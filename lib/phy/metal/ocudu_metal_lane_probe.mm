// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "ocudu_metal_lane_clock.h"
#include "ocudu_metal_lane_probe.h"

#include "ocudu/phy/phy_pipeline_contract.h"
#include "ocudu/phy/phy_pipeline_report.h"
#include "ocudu_metal_queue.h"

#include "ocudu/support/executors/ul_pipeline_probe.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <mutex>
#include <vector>

using namespace ocudu;

namespace ocudu {
namespace metal {

#if defined(OCUDU_METAL_STATS)

namespace {

/// Bound on the closed lanes waiting for their slot's phase sample (P0-5): the wait is milliseconds (a lane
/// closes when the burst that produces the LLRs completes, and the sample is finalized when that hop's CRC
/// check passes), so a few hundred entries are far more than the join ever needs. It is a bound and not a
/// policy: the entries evicted are the OLDEST, i.e. the ones whose sample is least likely to still arrive.
constexpr size_t max_awaiting_phase = 512;

/// Age beyond which a remembered lane cannot be the one a phase sample belongs to. The real distance is
/// milliseconds; the bound exists because the slot key wraps every 10.24 s, so without it a sample of a hop
/// that produced no lane at all (a CPU fallback route) could be paired with the previous cycle's lane under
/// the same key - the exact mis-pairing the pipeline probe's own max_entry_age exists to prevent.
constexpr auto max_pair_age = std::chrono::seconds(2);

/// A command buffer of the open lane, waiting for its GPU timestamps to become valid.
struct lane_entry {
  id<MTLCommandBuffer> cb    = nil;
  gpu_lane_probe::stage which = gpu_lane_probe::stage::other;
  /// Host reading of this command buffer's commit, on the same clock as the estimator's stage entry
  /// (see ocudu_metal_lane_clock.h). The GPU timestamps say when a command buffer RAN; only this says
  /// when the host let it run. The distance between two of these readings is what the host spent
  /// between the two stages, and read against the device's own span for the same interval it tells
  /// "the device was busy" apart from "the device had nothing to run yet" - which the gap, being a
  /// single number, cannot.
  ocudu::metal::lane_host_clock::clock::time_point commit_time{};
  /// The lane's slot, read from the shared per-lane state when this command buffer was registered (P0-5).
  /// Taken PER ENTRY rather than once at the lane close: the carried-over entries of a lane that has not
  /// completed yet belong to the PREVIOUS hop, whose slot may already have been replaced by the next hop's
  /// stage entry on this thread.
  uint64_t slot = 0;
  bool     has_slot = false;
};

/// Command buffers of the lane this thread is filling. One lane per thread: the chained stages of
/// one slot (estimator, equalizer, demapper) run on the same thread, and a thread that processes
/// one slot after another closes a lane before it opens the next one.
struct lane_thread_state {
  std::vector<lane_entry> pending;
};

lane_thread_state& thread_state()
{
  static thread_local lane_thread_state s;
  return s;
}

/// The transforms of the slot currently being submitted by this thread, waiting to be accounted.
///
/// Thread local for the same reason as the lane state, and lockless for a stronger one: these
/// registrations happen on the radio thread, per symbol, on the path the real-time uplink depends on.
struct front_end_state {
  /// One registered command buffer and the host instant it was registered at. The instant is what the report
  /// differences against the GPU's own start (Q9-F2): a front-end block that nobody commits until seconds later
  /// has to be readable as "deposited at T, started at T+5s", and no other instrument reports those blocks.
  struct entry {
    id<MTLCommandBuffer> cb           = nil;
    double               registered_s = 0.0;
  };
  uint64_t           slot = 0;
  bool               open = false;
  std::vector<entry> cbs;
};

front_end_state& front_end_thread_state()
{
  // Never destroyed on purpose, for the same reason as stats(): the report runs from an atexit handler,
  // which runs AFTER the thread-local destructors of the main thread - a function-local object would be
  // an empty vector by the time the front end is reported (measured: the series came out as "no lanes
  // recorded" with the command buffers already gone).
  static thread_local front_end_state* s = new front_end_state();
  return *s;
}

/// Process-wide statistics, accumulated by every thread's closed lanes.
struct lane_stats_t {
  std::mutex mutex;

  std::vector<double> residency_us;
  std::vector<double> busy_us;
  std::vector<double> gap_us;
  /// The part of gap_us the HOST owns, measured on the host clock: "the estimator's stage ran this
  /// long before the lane's first command buffer was committed". Until that commit exists the back
  /// end has nothing queued for this lane, however idle it is. What remains of gap_us is the fences
  /// the lane burst encodes (backend_stage_wait) plus the command queue's ordering.
  /// (The other host leg - how long the slot waited before the estimator's stage began - is the
  /// [ul_channel_estimation] phase; see the note in ocudu_metal_lane_clock.h for why it is not
  /// measured here.)
  std::vector<double> handover_us;

  /// \brief The OTHER half of the host's participation: the stage entry -> the lane's own commit.
  ///
  /// The fused lane finishes the CPU's work with the commit of the burst that carries the hop (dev doc
  /// 6.95), and that commit is where the CPU stands aside (G2). `handover_us` stops at the extraction's
  /// commit, so on the delivery route - one command buffer per lane - nothing measured how much host work
  /// follows it: the five phase segments are dark by construction there. This is the total span, entry to
  /// hand-over, and (entry_to_lane_commit - handover) is the tail the CPU spends after the extraction.
  std::vector<double> entry_to_lane_commit_us;
  /// \brief The SAME span in THREAD CPU, published next to its wall twin on purpose.
  ///
  /// The user's accounting (2026-10-03): the CPU's job in a hop is a bounded slice - in the operator's
  /// words (translated) "ask for a CPU time slice, complete the commit" - and the GPU kernel's execution is
  /// NOT part of it. `entry_to_lane_commit_us` cannot say how
  /// much of the span the CPU was actually running, and that difference is what a Mach time constraint could
  /// recover: it is preemption inside the activation, at a scale the 1 ms watchdog is blind to (it calls a
  /// thread frozen only if it gained <100 us of CPU in a whole millisecond). Read the two as a pair: the CPU
  /// series is the work, `wall - cpu` is the preemption.
  std::vector<double> entry_to_lane_commit_cpu_us;
  /// Lanes whose total span read SHORTER than its own head (see the collection in close_lane): impossible
  /// by construction, so a non-zero count is an instrument defect, not a pipeline one. Reported by the
  /// contract check below instead of hiding in a series nobody differences by hand.
  uint64_t tail_shorter_than_head = 0;

  /// \brief How long the lane's first command buffer waited to be STARTED by the device, after the
  /// host had committed it: its GPUStartTime minus the GPUStartTime of the estimator command buffer
  /// that carries this lane's work (the earliest one - the first command buffer of a lane, see
  /// register_commit()).
  ///
  /// Unlike "the burst waited on the extraction's fence", this is not a restatement of the gap: the
  /// fence delay is forced by the dependency (the burst reads what the estimator wrote, so it can
  /// never start before it ends), while this one is the QUEUE's cost - the device getting to the
  /// lane's work at all. A small value here says the remaining gap is the dependency itself (i.e. the
  /// estimator's own pipeline is what to shorten); a large one says the target is submission.
  std::vector<double> start_delay_us;
  /// \brief The same distance for the weights and the burst command buffers (see close_lane()).
  ///
  /// Kept as three series and not one: they are submitted at very different moments of the hop, so
  /// they see different queue states, and reading them against each other is what separates "the
  /// device was busy" from "the host handed this buffer over late".
  std::vector<double> queue_to_weights_us;
  std::vector<double> queue_to_burst_us;
  std::vector<double> period_us;

  /// \brief The device's idle time inside the lane, split by WHERE it sits: the distance between one
  /// stage's last GPU end and the next stage's first GPU start. Together the two account for the whole
  /// of gap_us whenever the lane holds one command buffer per stage, which is what every air leg since
  /// the extraction/weights split measured (3.00 cbs/lane, max 3) - and on air they close it exactly
  /// (measured: 125.3 + 78.0 = 203.3us).
  ///
  /// Why they are kept apart: they do not have the same owner, and the difference decides what to
  /// shorten.
  ///
  ///   * \c hole_to_weights_us is the HOST's. The extraction command buffer is committed, runs its own
  ///     span, and the device is then idle until the weights command buffer is committed - measured at
  ///     125.3us, against a 238.3us extraction-commit-to-weights-commit distance and a 116.6us
  ///     extraction. The queue accounts for ~4us of it, so the hole IS "the host had not handed the
  ///     second command buffer over yet", and there is a real dependency behind it: the weights
  ///     command buffer's parameters carry the CFO the host reads OUT of the extraction's buffer, so
  ///     it cannot be encoded before that command buffer completed (see build_pilots_lse() and
  ///     reformat_stage::noise_stage_t::cfo);
  ///   * \c hole_to_burst_us is the DEVICE's. The burst is committed long before the weights command
  ///     buffer can have finished (measured: 86.5us after the weights' commit, against that command
  ///     buffer's 340.6us span), so it is already queued and waiting on the fence when the weights
  ///     command buffer ends.
  std::vector<double> hole_to_weights_us;
  std::vector<double> hole_to_burst_us;

  /// \brief The same two transitions on the HOST clock: the extraction's commit to the weights', and
  /// the weights' to the burst's. Read next to the device figures above, not instead of them.
  ///
  /// The comparison that decides the question: the weights command buffer cannot END sooner than its
  /// own GPU span after its commit, so a burst committed inside that span was handed over before the
  /// device could possibly have needed it - and a burst committed after it was the device waiting for
  /// the host. Both readings are host-vs-host and GPU-vs-GPU, so no assumption is made about the two
  /// clocks sharing a time base.
  std::vector<double> host_to_weights_us;
  std::vector<double> host_to_burst_us;

  /// Busy time and command buffers per stage (index = stage).
  double   stage_busy_us[static_cast<unsigned>(gpu_lane_probe::stage::count)] = {};
  uint64_t stage_cbs[static_cast<unsigned>(gpu_lane_probe::stage::count)]     = {};

  /// \name Q9-B: the slowest command buffers of the run, by commit -> completion.
  ///
  /// WHY IT EXISTS. P0-7 says a block was CLAIMED promptly and still released its input seconds later; what
  /// happens between the two is the command buffer's life, and only the GPU timestamps can split it:
  /// `commit -> start` is the queue not having started it (the GPU was busy with something ahead of it),
  /// `start -> end` is the device holding it (a device-side fence wait shows up here, as the GPU keeps the
  /// buffer), and `commit -> end` is what the hand-over's reader actually paid. On `p08-conc2` the registry's
  /// claim came in 3.0 ms and the completion 5.003 s later, and no line in the report could say where those
  /// 5 s were - which is the whole reason this table exists.
  static constexpr unsigned nof_slow_cbs = 8;
  struct slow_cb {
    uint64_t slot               = 0;
    bool     has_slot           = false;
    bool     used               = false;
    unsigned stage              = 0;
    double   commit_to_start_us = 0.0;
    double   start_to_end_us    = 0.0;
    double   commit_to_end_us   = 0.0;
  };
  slow_cb slow_cbs[nof_slow_cbs] = {};
  /// Every resolved command buffer's commit -> completion, for the distribution behind the table above.
  std::vector<double> commit_to_end_us;
  /// \brief The SAME samples split in two, for the whole population instead of the eight slowest.
  ///
  /// WHY (metal_kernel_fusion, 2026-10-06). The table above prints only the WORST command buffers, and
  /// every one of them is dominated by its queue wait - but the lane's ~480 us busy window is a MEDIAN,
  /// so "the worst are queue-bound" does not say what the typical buffer waits for. Those two series do,
  /// and they decide where the next optimisation goes: if the median commit->start dominates, the target
  /// is the number of command buffers per hop and the serialisation between them (the ~380 us the M0
  /// ablation legs could not attribute to kernels, dispatches or fences); if start->end does, it is the
  /// device's own execution. Report-only: nothing here influences the delivery path.
  std::vector<double> commit_to_start_us;
  std::vector<double> start_to_end_us;
  ///@}

  uint64_t lanes        = 0;
  uint64_t cbs          = 0;
  uint64_t cbs_max      = 0;
  uint64_t dropped_cbs  = 0; ///< completed without usable GPU timestamps
  uint64_t carried_over = 0; ///< not completed, or not started, at the lane close

  /// End of the last lane published, for the period series. Lanes close on several threads, so an
  /// out-of-order publication is dropped from the series rather than reported as a negative period.
  double last_lane_end_s = 0.0;
  bool   has_last_end    = false;
  uint64_t period_dropped = 0;

  /// The front-end (DFT) timeline, one group per slot (see register_front_end_commit()).
  std::vector<double> fe_residency_us;
  std::vector<double> fe_busy_us;
  std::vector<double> fe_gap_us;
  uint64_t            fe_slots       = 0;
  uint64_t            fe_cbs         = 0;
  uint64_t            fe_carried     = 0;

  /// \name Q9-F2 (dev doc 6.19): the front-end blocks a group had to leave behind, and what became of them.
  ///
  /// WHY. With the hand-over armed (the default) the front-end blocks are NOT committed by the engine: the lane
  /// commits them (the adopted buffer), or the registry's sweep does. Reading their GPU window therefore cannot
  /// happen at the slot's own group close - the block may still be waiting in the queue minutes of slots later -
  /// and until 6.19 the group accounting simply counted those as `carried` and dropped them. That is exactly the
  /// population a stall investigation needs: leg `p13-conc2`'s eight victim slots (the whole receive pool) were
  /// front-end blocks whose window no instrument reported at all.
  ///
  /// So a block that is not final when its group closes is KEPT here, with the host instant it was registered
  /// (the deposit time, i.e. the moment its input tokens were handed to the GPU queue), and DRAINED as soon as
  /// it can be read - at every later group close, not only at the report (see
  /// drain_carried_front_end_blocks()). The list therefore holds the blocks still in flight, and the bound below
  /// is only the backstop for a producer that never commits: `fe_carried_dropped` counts what it had to let go
  /// of, and what is still unreadable at the exit is counted by WHY - a deposit nobody ever committed is a
  /// defect of the hand-over, not a slow hop.
  ///@{
  struct fe_carried_block {
    id<MTLCommandBuffer> cb            = nil;
    uint64_t             slot          = 0;
    bool                 has_slot      = false;
    double               registered_s  = 0.0; ///< host steady-clock seconds at registration
  };
  std::vector<fe_carried_block> fe_carried_blocks;
  uint64_t                      fe_carried_blocks_total = 0;
  uint64_t                      fe_carried_dropped      = 0;
  /// Deposit -> GPU start and GPU start -> end of the blocks that resolved after their group had closed.
  std::vector<double> fe_late_deposit_to_start_us;
  std::vector<double> fe_late_start_to_end_us;
  static constexpr unsigned nof_slow_fe_carried = 8;
  struct fe_slow_block {
    uint64_t slot                = 0;
    bool     has_slot            = false;
    bool     used                = false;
    double   deposit_to_start_us = 0.0;
    double   start_to_end_us     = 0.0;
  };
  fe_slow_block fe_slow[nof_slow_fe_carried] = {};
  /// Blocks still not readable at the exit, split by why: never committed at all (`NotEnqueued`), or committed
  /// and still not finished (a block the GPU never got to).
  uint64_t fe_unresolved_never_committed = 0;
  uint64_t fe_unresolved_unfinished      = 0;
  uint64_t fe_unresolved_no_timestamps   = 0;
  ///@}

  /// \name P0-5: pairing the lane's own metrics with the phase-segment samples of the SAME hop.
  ///
  /// The two probes count different populations (see the header's note), so the ratios this report exists for
  /// are only about one hop if the lane and the segments belong to it. The join is one-way and cheap: a lane
  /// whose thread named its slot is remembered here under that slot when it closes, and the pipeline probe
  /// hands back the finalized phase sample of that slot a few milliseconds later - by which time the lane has
  /// closed (the burst's completion is what produces the LLRs the decoder is about to consume).
  ///@{
  /// A closed lane waiting for its slot's phase sample.
  struct awaiting_lane {
    double   residency_us = 0.0;
    double   busy_us      = 0.0;
    uint64_t seq          = 0; ///< insertion order, for the bounded eviction
    ocudu::metal::lane_host_clock::clock::time_point closed_at{};
  };
  /// Closed lanes by slot. Bounded: a hop whose decode never passes CRC leaves its entry behind, and the slot
  /// key returns only after a whole SFN cycle (10.24 s), so the bound - not the key - is what keeps this map
  /// finite. The eviction is by INSERTION order (the oldest entry is the one whose sample is least likely to
  /// still arrive), which is what the pipeline probe's own pending registries do for the same reason.
  std::map<uint64_t, awaiting_lane> awaiting_phase;
  uint64_t awaiting_seq     = 0;
  uint64_t awaiting_evicted = 0;
  /// \brief Lanes whose slot already had an UNMATCHED row, so this close REPLACED it (Q13).
  ///
  /// "Last lane wins" per slot is deliberate (see close_lane()), but it is also the one way a row can disappear
  /// without being paired or evicted: the account then reads `lanes = matched + evicted + awaiting +
  /// overwritten`. On `p05-pair` that residual was 199 rows (0.2%) and the multi-hop census explained only 15
  /// of them, which is why it is counted now instead of inferred.
  uint64_t paired_overwritten = 0;
  uint64_t lanes_named      = 0; ///< lanes whose slot the estimator's stage entry named
  uint64_t lanes_unnamed    = 0; ///< lanes closed with no slot on record (a tool, or a route with no hop)
  /// busy/residency of EVERY lane, one sample per lane: the population the "~95% of the residency is busy"
  /// reading came from, kept so the paired one can be read AGAINST it rather than in place of it.
  std::vector<double> busy_ratio;
  /// What the pipeline probe handed over, and what became of it.
  uint64_t phase_samples       = 0; ///< phase samples announced (== the three phase series' sample count)
  uint64_t paired_matches      = 0;
  uint64_t paired_no_lane      = 0; ///< no closed lane on record for the slot
  uint64_t paired_stale        = 0; ///< a lane was on record, but too old to be this hop's
  std::vector<double> paired_residency_us;
  std::vector<double> paired_busy_us;
  std::vector<double> paired_t2f_us;
  std::vector<double> paired_ce_us;
  std::vector<double> paired_eqdem_us;
  std::vector<double> paired_busy_ratio;
  std::vector<double> paired_eqdem_ratio;
  /// \name IQ -> CE: the WHOLE front of the chain in one number (dev doc 6.165).
  ///
  /// WHY IT EXISTS. The pipeline probe already pairs three segments per hop - `start -> t2f` (the receive and
  /// the time-frequency stage), `t2f -> ce` (the estimator), `t2f -> eq_demap` - but the three are printed as
  /// SEPARATE populations, so the sum a reader actually wants ("this hop was decoded N us after its IQ
  /// arrived") has never been a reading: it had to be reconstructed by adding three medians taken over three
  /// possibly different sample sets. This series is that sum, taken on the PAIRED population (one sample per
  /// hop that has all three landmarks), and it exists to be read against the parts of the same chain that are
  /// measured on the DEVICE: the front end's batched transform is ~47-51us of device execution (dev doc 6.31),
  /// the lane's merged buffer holds ~470us of device window (6.159), and the CPU's own participation is ~94us
  /// (6.97). A total that is much larger than the union of those is the thing that has never been explained -
  /// the "~470us" question - and it can only be attacked with both ends of the chain in the same units.
  ///
  /// \note `t2f` and `ce` are both measured on the HOST clock (high_resolution_clock, the same origin
  ///       record_start() uses), so the sum is a host wall-clock span and stays comparable with `residency`
  ///       and with the host-side landmark table - NOT with `merged_hop`, which is device time.
  ///@{
  std::vector<double> paired_iq2ce_us;  ///< start -> t2f + t2f -> ce: IQ arrival to the estimator's end
  /// start -> t2f + t2f -> ce + ce -> eqdem: IQ arrival to LLR-ready. Must agree with the [ul_gpu_pipeline]
  /// series (V1) - same start, same instant, only the pairing population differs (dev doc 6.196).
  std::vector<double> paired_iq2eqdem_us;
  ///@}
};

lane_stats_t& stats()
{
  // Never destroyed on purpose: the report runs from an atexit handler, which runs AFTER the static
  // destructors of this translation unit, so a function-local object (its mutex among the first
  // things to go) would already be gone by the time the statistics are read. A few hundred bytes
  // are deliberately left unreclaimed for the lifetime of the process.
  static lane_stats_t* s = new lane_stats_t();
  return *s;
}

namespace {

/// Registered at namespace scope, not on first use: a run that recorded no lane at all must still
/// say so (the probe being silent is indistinguishable from the probe not being compiled in).
const bool report_registered = []() {
  std::atexit(gpu_lane_probe::report);
  register_p0_report(gpu_lane_probe::report);
  return true;
}();

/// P0-5: the phase samples the pipeline probe finalizes are handed to this probe, which pairs each one with
/// the lane that produced it (see gpu_lane_probe::note_phase_sample()). Registered at namespace scope for the
/// same reason as the report above: a leg whose samples were never announced must say so in its report instead
/// of looking like a leg in which nothing matched.
const bool phase_observer_registered = []() {
  ul_pipeline_probe::set_phase_sample_observer(&gpu_lane_probe::note_phase_sample);
  return true;
}();

} // namespace

const char* stage_name(gpu_lane_probe::stage which)
{
  switch (which) {
    case gpu_lane_probe::stage::dft:
      return "dft";
    case gpu_lane_probe::stage::channel_estimator:
      return "ch_est";
    case gpu_lane_probe::stage::channel_estimator_weights:
      return "ch_wt";
    case gpu_lane_probe::stage::equalizer_demapper:
      return "eq_demap";
    case gpu_lane_probe::stage::merged_hop:
      return "merged_hop";
    case gpu_lane_probe::stage::other:
      return "other";
    case gpu_lane_probe::stage::count:
      break;
  }
  return "?";
}

/// One percentile of an already sorted series.
double percentile(const std::vector<double>& sorted, double p)
{
  return sorted[static_cast<size_t>((sorted.size() - 1) * p)];
}

void print_series(const char* name, std::vector<double>& sorted)
{
  if (sorted.empty()) {
    std::fprintf(stderr, "[ul_gpu_lane] %s: no samples\n", name);
    return;
  }
  std::sort(sorted.begin(), sorted.end());
  double sum = 0;
  for (double v : sorted) {
    sum += v;
  }
  std::fprintf(stderr,
               "[ul_gpu_lane] %s samples=%zu mean=%.1fus median=%.1fus min=%.1fus max=%.1fus p95=%.1fus p99=%.1fus\n",
               name,
               sorted.size(),
               sum / static_cast<double>(sorted.size()),
               percentile(sorted, 0.5),
               sorted.front(),
               sorted.back(),
               percentile(sorted, 0.95),
               percentile(sorted, 0.99));
}

} // namespace

/// \brief Resolves the front-end blocks that are no longer carried (Q9-F2).
///
/// Called at every group close and once more at the report. It DRAINS: a block that has completed by now
/// contributes its own window (`deposit -> GPU start` from the HOST clock, `GPU start -> end` from the
/// device's) and leaves the list, so the list holds only the blocks that are still in flight - a handful, not
/// the leg's whole history. That is what makes the reading complete: a carried block is resolved as soon as it
/// can be, whether or not its slot's group is still the current one.
///
/// \param[in] final At the exit, the entries that are still not readable are counted apart by WHY: a block that
///            was never committed at all is a different defect from one the GPU has not reached yet.
static void drain_carried_front_end_blocks(lane_stats_t& st, bool final)
{
  auto block = st.fe_carried_blocks.begin();
  while (block != st.fe_carried_blocks.end()) {
    id<MTLCommandBuffer> cb = block->cb;
    bool                 resolved = false;
    if (cb == nil) {
      if (final) {
        ++st.fe_unresolved_no_timestamps;
      }
    } else if (cb.status == MTLCommandBufferStatusNotEnqueued) {
      // Never committed: no completion will ever come. Kept while the leg runs (the commit may still happen -
      // the lane has not claimed the slot yet), counted at the exit if it never did.
      if (final) {
        ++st.fe_unresolved_never_committed;
      }
    } else if (cb.status != MTLCommandBufferStatusCompleted) {
      if (final) {
        ++st.fe_unresolved_unfinished;
      }
    } else {
      const double start = cb.GPUStartTime;
      const double end   = cb.GPUEndTime;
      if (!(start > 0.0) || !(end >= start)) {
        if (final) {
          ++st.fe_unresolved_no_timestamps;
        }
      } else {
        const double deposit_to_start_us = (start - block->registered_s) * 1e6;
        const double start_to_end_us     = (end - start) * 1e6;
        st.fe_late_deposit_to_start_us.push_back(deposit_to_start_us);
        st.fe_late_start_to_end_us.push_back(start_to_end_us);
        // The slowest by DEVICE time, i.e. "the front-end block itself was the thing holding the queue": that is
        // the reading that decides between a block that RAN for seconds and one that waited in the queue for
        // them (the latter shows up in deposit -> start instead).
        lane_stats_t::fe_slow_block* worst = nullptr;
        for (lane_stats_t::fe_slow_block& candidate : st.fe_slow) {
          if ((worst == nullptr) || (candidate.start_to_end_us < worst->start_to_end_us)) {
            worst = &candidate;
          }
        }
        if ((worst != nullptr) && (start_to_end_us > worst->start_to_end_us)) {
          worst->slot                = block->slot;
          worst->has_slot            = block->has_slot;
          worst->used                = true;
          worst->deposit_to_start_us = deposit_to_start_us;
          worst->start_to_end_us     = start_to_end_us;
        }
        resolved = true;
      }
    }
    if (resolved) {
      block = st.fe_carried_blocks.erase(block);
    } else {
      ++block;
    }
  }
}


/// Accumulates one front-end group (a slot's transforms) into the series. Command buffers that did not
/// complete are counted as carried and HANDED OVER to the stats (Q9-F2), never reported as gap: a half-visible
/// group would read as a gap, while the block itself is exactly what a stall investigation is looking for.
static void close_front_end_group(front_end_state& fe, lane_stats_t& st)
{
  // The blocks earlier groups left behind are retried FIRST: a block that has completed since belongs to the
  // series now, and only the ones still in flight stay carried (see drain_carried_front_end_blocks()).
  drain_carried_front_end_blocks(st, /*final=*/false);
  if (!fe.open || fe.cbs.empty()) {
    fe.cbs.clear();
    fe.open = false;
    return;
  }

  double   first_start = 0.0;
  double   last_end    = 0.0;
  double   busy        = 0.0;
  bool     any         = false;
  uint64_t carried     = 0;
  uint64_t counted     = 0;
  for (const front_end_state::entry& e : fe.cbs) {
    id<MTLCommandBuffer> cb = e.cb;
    if ((cb == nil) || (cb.status != MTLCommandBufferStatusCompleted)) {
      ++carried;
      // Kept for the report (Q9-F2): bounded, because a deposit nobody ever commits can never resolve.
      constexpr size_t max_carried = 1024;
      if (st.fe_carried_blocks.size() < max_carried) {
        lane_stats_t::fe_carried_block block;
        block.cb           = cb;
        block.slot         = fe.slot;
        block.has_slot     = true;
        block.registered_s = e.registered_s;
        st.fe_carried_blocks.push_back(block);
        ++st.fe_carried_blocks_total;
      } else {
        ++st.fe_carried_dropped;
      }
      continue;
    }
    const double start = cb.GPUStartTime;
    const double end   = cb.GPUEndTime;
    if (!(start > 0.0) || !(end >= start)) {
      ++carried;
      continue;
    }
    if (!any) {
      first_start = start;
      any         = true;
    }
    last_end = std::max(last_end, end);
    busy += (end - start) * 1e6;
    ++counted;
  }
  fe.cbs.clear();
  fe.open = false;
  st.fe_carried += carried;
  if (!any) {
    return;
  }
  const double residency = (last_end - first_start) * 1e6;
  st.fe_residency_us.push_back(residency);
  st.fe_busy_us.push_back(busy);
  st.fe_gap_us.push_back(residency - busy);
  ++st.fe_slots;
  st.fe_cbs += counted;
}

void gpu_lane_probe::register_front_end_commit(id<MTLCommandBuffer> cb, uint64_t slot_index)
{
  if (cb == nil) {
    return;
  }
  front_end_state& fe = front_end_thread_state();
  if (fe.open && (fe.slot != slot_index)) {
    std::lock_guard<std::mutex> lock(stats().mutex);
    close_front_end_group(fe, stats());
  }
  if (!fe.open) {
    fe.slot = slot_index;
    fe.open = true;
  }
  front_end_state::entry entry;
  entry.cb = cb;
  // The host instant this block entered the chain: for a deposit that is the moment its transforms were handed
  // to the queue (and its input tokens with them), which is the origin Q9-F2's `deposit -> GPU start` is read
  // from. Same clock as the GPU timestamps on Darwin (see the note on the Q9-E lag in ocudu_metal_burst.mm).
  entry.registered_s = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  fe.cbs.push_back(entry);
}

void gpu_lane_probe::note_phase_sample(uint64_t slot, int64_t t2f_ns, int64_t ce_ns, int64_t eqdem_ns)
{
  lane_stats_t& s = stats();
  std::lock_guard<std::mutex> lock(s.mutex);
  ++s.phase_samples;

  auto it = s.awaiting_phase.find(slot);
  if (it == s.awaiting_phase.end()) {
    // No lane on record for this slot: the hop produced none (a CPU route), its lane was evicted, or its
    // thread never named its slot. Counted apart - a pairing that silently dropped samples would read as a
    // smaller population rather than as a missing join (the rule of 5.9.97: "cannot read" is RED, never absent).
    ++s.paired_no_lane;
    return;
  }
  const double lane_age_s = std::chrono::duration<double>(ocudu::metal::lane_host_clock::clock::now() -
                                                          it->second.closed_at)
                                .count();
  if (lane_age_s > std::chrono::duration<double>(max_pair_age).count()) {
    // Older than any legitimate lane -> sample distance: this is a previous SFN cycle's lane under the same
    // key, not this hop's. Drop it rather than pair two hops a whole cycle apart.
    s.awaiting_phase.erase(it);
    ++s.paired_stale;
    return;
  }

  const lane_stats_t::awaiting_lane row = it->second;
  s.awaiting_phase.erase(it);
  ++s.paired_matches;
  s.paired_residency_us.push_back(row.residency_us);
  s.paired_busy_us.push_back(row.busy_us);
  s.paired_eqdem_us.push_back(static_cast<double>(eqdem_ns) / 1e3);
  s.paired_t2f_us.push_back(static_cast<double>(t2f_ns) / 1e3);
  s.paired_ce_us.push_back(static_cast<double>(ce_ns) / 1e3);
  // Q9-G2 (dev doc 6.165): the two sums, from the SAME three landmarks this pairing just validated (t2f and
  // ce/eqdem are matched to one start within the tolerance the pairing itself enforces). Computing them here
  // rather than adding medians in the report is what makes "IQ -> CE" a reading instead of an arithmetic
  // hope: the parts of a median are not the median of the parts.
  s.paired_iq2ce_us.push_back(static_cast<double>(t2f_ns + ce_ns) / 1e3);
  // IQ -> LLR-ready is ALL THREE segments: t2f (IQ arrival -> the slot's FFT), ce (FFT -> the estimator)
  // and eqdem (the estimator -> the LLRs). This line used to add only t2f + eqdem, silently dropping the
  // `ce` segment: the value it printed was IQ->LLR MINUS the estimator's own phase, while its name and its
  // comment claimed IQ->LLR (dev doc 6.196). The arithmetic, not the measurement, was wrong - the three
  // segments are recorded correctly - and the evidence is self-contained: on p150 the printed 1362.5 equals
  // the independent [ul_gpu_pipeline] median 1426.6 minus `ce` 62.2 = 1364.4.
  //
  // With the three segments the sum IS the span [ul_gpu_pipeline] records (same `start`, same instant, see
  // the class comment of ul_pipeline_probe::record_ldpc_start), so the two series cross-check each other -
  // which is what makes this the strongest self-test the probe has. Kept as its own series (rather than
  // deleted) exactly for that check: it only includes hops whose lane pairing succeeded, V1 includes every
  // attempt.
  s.paired_iq2eqdem_us.push_back(static_cast<double>(t2f_ns + ce_ns + eqdem_ns) / 1e3);
  if (row.residency_us > 0.0) {
    s.paired_busy_ratio.push_back(row.busy_us / row.residency_us);
    s.paired_eqdem_ratio.push_back((static_cast<double>(eqdem_ns) / 1e3) / row.residency_us);
  }
}

void gpu_lane_probe::register_commit(id<MTLCommandBuffer> cb, stage which)
{
  if (cb == nil) {
    return;
  }
  // The lane's slot travels with each entry (P0-5): the estimator's stage entry named it for THIS hop, and
  // reading it here (rather than at the lane close) keeps a carried-over entry attached to its own hop.
  lane_entry entry{cb, which, ocudu::metal::lane_host_clock::clock::now()};
  entry.slot     = ocudu::metal::lane_clock.lane_slot;
  entry.has_slot = ocudu::metal::lane_clock.has_lane_slot;
  thread_state().pending.push_back(entry);
}

namespace {
/// Q9-D: the queue's fence-order instrument wants the slot of the hop whose wait it is recording, and the lane
/// clock that knows it lives here. Installed once, so `ocudu_metal_queue.mm` needs no dependency on the probe.
bool     probe_lane_has_slot() { return ocudu::metal::lane_clock.has_lane_slot; }
uint64_t probe_lane_slot() { return ocudu::metal::lane_clock.lane_slot; }

const bool lane_slot_accessors_installed = []() {
  ocudu::metal::shared_queue::install_lane_slot_accessors(&probe_lane_has_slot, &probe_lane_slot);
  return true;
}();
} // namespace

void gpu_lane_probe::close_lane()
{
  lane_thread_state& ts = thread_state();
  if (ts.pending.empty()) {
    return;
  }

  const auto idx = [](stage which) { return static_cast<unsigned>(which); };

  double   first_start = 0.0;
  double   last_end    = 0.0;
  double   busy        = 0.0;
  double   stage_busy[static_cast<unsigned>(stage::count)] = {};
  uint64_t stage_cbs[static_cast<unsigned>(stage::count)]  = {};
  bool     any      = false;
  unsigned resolved = 0;
  uint64_t dropped  = 0;

  std::vector<lane_entry> carry;
  carry.reserve(ts.pending.size());
  // The entries this lane actually accounted for, kept so the queue diagnosis below can read the
  // estimator command buffer's own GPU start (see its comment).
  std::vector<lane_entry> entries_for_starts;
  // Q9-B: the same entries with their GPU window, so the commit -> completion table can be maintained
  // under the stats lock instead of in this loop.
  struct resolved_entry {
    lane_entry entry;
    double     start = 0.0;
    double     end   = 0.0;
  };
  std::vector<resolved_entry> resolved_entries;
  for (const lane_entry& entry : ts.pending) {
    if (entry.cb.status != MTLCommandBufferStatusCompleted) {
      // Still running (or scheduled but not started): its timestamps are not final, so it belongs to
      // the next lane instead of showing up as gap in this one.
      carry.push_back(entry);
      continue;
    }
    const double start = entry.cb.GPUStartTime;
    const double end   = entry.cb.GPUEndTime;
    if (!(start > 0.0) || !(end >= start)) {
      // Completed without GPU timestamps: nothing to account for (it never ran on the device).
      ++dropped;
      continue;
    }
    if (!any) {
      first_start = start;
      last_end    = end;
      any         = true;
    } else {
      first_start = std::min(first_start, start);
      last_end    = std::max(last_end, end);
    }
    entries_for_starts.push_back(entry);
    resolved_entries.push_back(resolved_entry{entry, start, end});
    const double span = end - start;
    busy += span;
    stage_busy[idx(entry.which)] += span;
    ++stage_cbs[idx(entry.which)];
    ++resolved;
  }

  // A lane whose command buffers are all still pending stays open: the next close will account for
  // them. The cap only exists so that a command buffer that never completes cannot grow the list.
  static constexpr size_t max_carried = 64;
  if (carry.size() > max_carried) {
    dropped += carry.size() - max_carried;
    carry.erase(carry.begin(), carry.begin() + (carry.size() - max_carried));
  }
  const unsigned carried = static_cast<unsigned>(carry.size());
  ts.pending.swap(carry);

  if (!any) {
    return;
  }

  lane_stats_t& s = stats();
  std::lock_guard<std::mutex> lock(s.mutex);
  const double residency = (last_end - first_start) * 1e6;
  const double busy_us   = busy * 1e6;
  s.residency_us.push_back(residency);
  s.busy_us.push_back(busy_us);
  s.gap_us.push_back(residency - busy_us);
  for (unsigned i = 0; i != static_cast<unsigned>(stage::count); ++i) {
    s.stage_busy_us[i] += stage_busy[i] * 1e6;
    s.stage_cbs[i] += stage_cbs[i];
  }
  // Q9-B: commit -> completion, per stage family, plus the slowest command buffers kept by that number.
  const auto commit_seconds_of = [](const lane_entry& entry) {
    return std::chrono::duration<double>(entry.commit_time.time_since_epoch()).count();
  };
  for (const resolved_entry& r : resolved_entries) {
    const double commit_s = commit_seconds_of(r.entry);
    const double to_end   = (r.end - commit_s) * 1e6;
    s.commit_to_end_us.push_back(to_end);
    s.commit_to_start_us.push_back((r.start - commit_s) * 1e6);
    s.start_to_end_us.push_back((r.end - r.start) * 1e6);
    lane_stats_t::slow_cb* worst = nullptr;
    for (lane_stats_t::slow_cb& candidate : s.slow_cbs) {
      if ((worst == nullptr) || (candidate.commit_to_end_us < worst->commit_to_end_us)) {
        worst = &candidate;
      }
    }
    if ((worst != nullptr) && (to_end > worst->commit_to_end_us)) {
      worst->slot               = r.entry.slot;
      worst->has_slot           = r.entry.has_slot;
      worst->used               = true;
      worst->stage              = static_cast<unsigned>(r.entry.which);
      worst->commit_to_start_us = (r.start - commit_s) * 1e6;
      worst->start_to_end_us    = (r.end - r.start) * 1e6;
      worst->commit_to_end_us   = to_end;
    }
  }

  // ---- P0-5: hold this lane under its slot until the phase sample of the SAME hop arrives -------------
  //
  // The lane's slot is the one its entries were stamped with, and the lane is remembered as a whole (one hop,
  // however many command buffers it took). "Last lane wins" for a slot that carries more than one: a slot can
  // hold a PUSCH hop and another grid consumer, and nothing here can tell which of the two the phase sample
  // belongs to - the report says what it counted, and the residency of any of them is one distribution (the
  // unpaired series beside it), so a swapped pair moves a sample within the same population rather than
  // inventing a number.
  {
    uint64_t lane_slot     = 0;
    bool     lane_has_slot = false;
    for (const lane_entry& entry : entries_for_starts) {
      if (entry.has_slot) {
        lane_slot     = entry.slot;
        lane_has_slot = true;
        break;
      }
    }
    if (residency > 0.0) {
      // The ratio is only defined against a positive residency (a lane whose command buffers overlap to zero
      // span is not a sample of "how much of the residency is busy", it is a division by zero).
      s.busy_ratio.push_back(busy_us / residency);
    }
    if (lane_has_slot) {
      ++s.lanes_named;
      lane_stats_t::awaiting_lane row;
      row.residency_us = residency;
      row.busy_us      = busy_us;
      row.seq          = s.awaiting_seq++;
      row.closed_at    = ocudu::metal::lane_host_clock::clock::now();
      if (s.awaiting_phase.find(lane_slot) != s.awaiting_phase.end()) {
        ++s.paired_overwritten;
      }
      s.awaiting_phase[lane_slot] = row;
      // Bound by insertion order, not by key: the key wraps every SFN cycle, so the key order is not an age
      // order (the same rule the pipeline probe's evict_oldest() follows).
      while (s.awaiting_phase.size() > max_awaiting_phase) {
        auto oldest = std::min_element(s.awaiting_phase.begin(),
                                       s.awaiting_phase.end(),
                                       [](const auto& lhs, const auto& rhs) {
                                         return lhs.second.seq < rhs.second.seq;
                                       });
        if (oldest == s.awaiting_phase.end()) {
          break;
        }
        s.awaiting_phase.erase(oldest);
        ++s.awaiting_evicted;
      }
    } else {
      ++s.lanes_unnamed;
    }
  }

  // ---- Where the lane's gap actually sits (see the two series' comments in lane_stats_t) ----------
  //
  // Per stage, the boundaries of its command buffers: the earliest GPU start, the latest GPU end and
  // the earliest host commit. Taken from the entries rather than from the running totals above so a
  // stage that ever commits more than one command buffer still yields one boundary.
  {
    const auto   idx_of = [](stage which) { return static_cast<unsigned>(which); };
    const size_t n      = static_cast<size_t>(stage::count);
    std::vector<double> stage_start(n, 0.0);
    std::vector<double> stage_end(n, 0.0);
    std::vector<double> stage_host(n, 0.0);
    std::vector<bool>   stage_gpu(n, false);

    // The host reference is the lane's earliest commit - the extraction's, committed first - so every
    // host reading below is an offset from the instant the 'entry -> extraction commit' series ends at.
    // entries_for_starts is non-empty here: it is filled in the same branch that sets \c any.
    lane_host_clock::clock::time_point host_ref = entries_for_starts.front().commit_time;
    for (const lane_entry& entry : entries_for_starts) {
      host_ref = std::min(host_ref, entry.commit_time);
    }
    const auto host_us = [&](const lane_entry& entry) {
      return std::chrono::duration<double, std::micro>(entry.commit_time - host_ref).count();
    };

    for (const lane_entry& entry : entries_for_starts) {
      const unsigned i     = idx_of(entry.which);
      const double   start = entry.cb.GPUStartTime;
      const double   end   = entry.cb.GPUEndTime;
      if (!stage_gpu[i]) {
        stage_gpu[i]   = true;
        stage_start[i] = start;
        stage_host[i]  = host_us(entry);
      } else {
        stage_start[i] = std::min(stage_start[i], start);
        stage_host[i]  = std::min(stage_host[i], host_us(entry));
      }
      stage_end[i] = std::max(stage_end[i], end);
    }

    const auto transition = [&](stage from, stage to, std::vector<double>& hole,
                                std::vector<double>& host_span) {
      const unsigned f = idx_of(from);
      const unsigned t = idx_of(to);
      if (!stage_gpu[f] || !stage_gpu[t]) {
        return;
      }
      const double h = (stage_start[t] - stage_end[f]) * 1e6;
      // A stage's commands may overlap in principle; a negative distance would not be a hole, so it is
      // left out rather than counted as zero.
      if (h >= 0.0) {
        hole.push_back(h);
      }
      host_span.push_back(stage_host[t] - stage_host[f]);
    };
    transition(stage::channel_estimator, stage::channel_estimator_weights, s.hole_to_weights_us,
               s.host_to_weights_us);
    transition(stage::channel_estimator_weights, stage::equalizer_demapper, s.hole_to_burst_us,
               s.host_to_burst_us);
  }

  // The host side of this lane's gap (see ocudu_metal_lane_clock.h). -1 means unmeasured (a route
  // without the estimator probe), and those samples are left out instead of counted as zero.
  if (metal::lane_clock.handover_us >= 0.0) {
    s.handover_us.push_back(metal::lane_clock.handover_us);
  }
  // The tail of the same span (dev doc 6.95): -1 when this lane was committed by a thread that never
  // entered its stage (see mark_lane_commit()), so the two series are read as a pair, not as two totals.
  if (metal::lane_clock.entry_to_lane_commit_us >= 0.0) {
    s.entry_to_lane_commit_us.push_back(metal::lane_clock.entry_to_lane_commit_us);
    // Both numbers come from the same struct, read in the same instant, so this comparison needs no
    // pairing: the total STARTS where the head starts and ends later, so a total that reads shorter is not
    // a slow hop but a struct that was overwritten between the two marks - the defect the reset in
    // mark_stage_entry() exists to prevent, and the one a reader of two independent series could not see.
    if ((metal::lane_clock.handover_us >= 0.0) &&
        (metal::lane_clock.entry_to_lane_commit_us < metal::lane_clock.handover_us)) {
      ++s.tail_shorter_than_head;
    }
  }
  // The CPU side of the same span (see entry_to_lane_commit_cpu_us): the work, against the wall above.
  if (metal::lane_clock.entry_to_lane_commit_cpu_us >= 0.0) {
    s.entry_to_lane_commit_cpu_us.push_back(metal::lane_clock.entry_to_lane_commit_cpu_us);
  }
  // ---- The COMMIT landmark for the cadence anchor (P6.1-SLOT, 2026-10-03) -------------------------
  //
  // The anchor (OCUDU_UL_SLOT_GRID) fits "when did this slot's work LAND" against the slot index, and it has
  // been fed from the PUSCH processor's CE landmark - a landmark whose WALL includes waiting for samples
  // (measured: t2f median 493us against a 500us slot, max >10ms), which is exactly what the P6.1-SLOT plan
  // exists to remove. The commit is the other end of the same question and the one the plan is judged on:
  // "does the CPU hand the slot over on the slot grid, regardless of when the data arrived?"
  //
  // TWO INDEPENDENT ANCHORS, not one shared one: the unwrapping rule tracks the previous raw counter value, so
  // two landmarks filing interleaved samples into one account would read each other's slots as backward steps.
  // ONE leg therefore reports both fits, and their difference is the reading the plan asks for.
  if ((metal::lane_clock.entry_to_lane_commit_us >= 0.0) && metal::lane_clock.has_lane_slot &&
      (metal::lane_clock.lane_commit != ocudu::metal::lane_host_clock::clock::time_point{})) {
    ul_pipeline_probe::get().record_commit_grid(
        metal::lane_clock.lane_slot,
        std::chrono::duration_cast<std::chrono::nanoseconds>(metal::lane_clock.lane_commit.time_since_epoch())
            .count());
  }
  // ---- When the DEVICE got to each of the lane's command buffers (the queue's share) -------------
  //
  // This is the quantity the 'gap: commit -> first command buffer starts (queue)' series always
  // claimed to report, and never did. Its first version differenced the extraction's GPU start
  // against the lane's EARLIEST GPU start - and the extraction IS the lane's earliest command
  // buffer, by construction (the receiving chain estimates before it demodulates), so the series was
  // identically zero. Measured over 1978 air lanes: min = max = 0.0. An identity cannot testify
  // about the queue, and for a while it was read as "the queue costs nothing".
  //
  // What the number has to be is the distance between the host COMMITTING a command buffer and the
  // device STARTING it - which is exactly where a back-end command buffer waits when the GPU is
  // busy, and the question this probe exists to answer: the lane's gap is ~200us, its command
  // buffers are only ~530us of work in a 59s leg, and the front end submits one indivisible 423us
  // transform per slot (~42% of every 1ms slot), so "the device was late getting to this buffer" is
  // a live hypothesis that nothing has ever tested.
  //
  // \note This is the ONE reading in this file that mixes clocks: GPUStartTime is a host-time-base
  // reading (CACurrentMediaTime), and commit_time is steady_clock. On Darwin both are
  // mach_absolute_time, so the difference is meaningful - but a wrong epoch would not look subtle,
  // it would be off by seconds, which is why the magnitude is its own check. Printed for all three
  // stages so the three can be read against each other.
  const auto commit_seconds = [](const lane_entry& entry) {
    return std::chrono::duration<double>(entry.commit_time.time_since_epoch()).count();
  };
  const auto queue_of = [&](stage which, std::vector<double>& series) {
    for (const lane_entry& entry : entries_for_starts) {
      if (entry.which != which) {
        continue;
      }
      const double start = entry.cb.GPUStartTime;
      if (start > 0.0) {
        const double delay = (start - commit_seconds(entry)) * 1e6;
        // Negative would mean the device started a command buffer before the host committed it,
        // i.e. the two clocks are not on a shared base: reported as a sample so the leg shows it
        // instead of hiding it behind a clamp.
        series.push_back(delay);
      }
      break;
    }
  };
  queue_of(stage::channel_estimator, s.start_delay_us);
  queue_of(stage::channel_estimator_weights, s.queue_to_weights_us);
  queue_of(stage::equalizer_demapper, s.queue_to_burst_us);
  ++s.lanes;
  s.cbs += resolved;
  s.cbs_max         = std::max<uint64_t>(s.cbs_max, resolved);
  s.carried_over += carried;
  s.dropped_cbs += dropped;
  if (s.has_last_end) {
    if (last_end > s.last_lane_end_s) {
      s.period_us.push_back((last_end - s.last_lane_end_s) * 1e6);
      s.last_lane_end_s = last_end;
    } else {
      ++s.period_dropped;
    }
  } else {
    s.last_lane_end_s = last_end;
    s.has_last_end    = true;
  }
}

void gpu_lane_probe::report()
{
  lane_stats_t& s = stats();

  // The last front-end group of a run has no successor slot to close it: close it here. (In a leg the
  // transforms are submitted by the radio thread and this runs on the main one at exit, so the group
  // that is still open at that moment - the final slot - is the one that may be missed; every earlier
  // one was closed when its successor arrived.)
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    close_front_end_group(front_end_thread_state(), s);
    // Q9-F2: the blocks every group had to leave behind are resolved NOW, for the last time, so their windows
    // are read against the same population the report prints below - and whatever is left is counted by why.
    drain_carried_front_end_blocks(s, /*final=*/true);
  }

  std::vector<double> residency;
  std::vector<double> busy;
  std::vector<double> gap;
  std::vector<double> period;
  std::vector<double> queue_to_weights;
  std::vector<double> queue_to_burst;
  std::vector<double> hole_to_weights;
  std::vector<double> hole_to_burst;
  std::vector<double> host_to_weights;
  std::vector<double> host_to_burst;
  double              stage_busy[static_cast<unsigned>(stage::count)] = {};
  uint64_t            stage_cbs[static_cast<unsigned>(stage::count)]  = {};
  uint64_t            lanes          = 0;
  uint64_t            cbs            = 0;
  uint64_t            cbs_max        = 0;
  uint64_t            dropped        = 0;
  uint64_t            carried        = 0;
  uint64_t            period_dropped = 0;
  std::vector<double> fe_residency;
  std::vector<double> fe_busy;
  std::vector<double> fe_gap;
  uint64_t            fe_slots   = 0;
  uint64_t            fe_cbs     = 0;
  uint64_t            fe_carried = 0;
  // Q9-F2: the blocks the front-end groups had to leave behind, and what became of them.
  std::vector<double> fe_late_deposit_to_start;
  std::vector<double> fe_late_start_to_end;
  lane_stats_t::fe_slow_block fe_slow[lane_stats_t::nof_slow_fe_carried] = {};
  uint64_t            fe_carried_total          = 0;
  uint64_t            fe_carried_dropped        = 0;
  uint64_t            fe_unresolved_never_committed = 0;
  uint64_t            fe_unresolved_unfinished      = 0;
  uint64_t            fe_unresolved_no_timestamps   = 0;
  // P0-5: the paired population and what happened to the samples that did not reach it.
  std::vector<double> busy_ratio;
  std::vector<double> paired_residency;
  std::vector<double> paired_busy;
  std::vector<double> paired_t2f;
  std::vector<double> paired_ce;
  std::vector<double> paired_iq2ce;
  std::vector<double> paired_iq2eqdem;
  std::vector<double> paired_eqdem;
  std::vector<double> paired_busy_ratio;
  std::vector<double> paired_eqdem_ratio;
  uint64_t            phase_samples     = 0;
  uint64_t            paired_matches    = 0;
  uint64_t            paired_no_lane    = 0;
  uint64_t            paired_stale      = 0;
  uint64_t            lanes_named       = 0;
  uint64_t            lanes_unnamed     = 0;
  size_t              awaiting_now      = 0;
  uint64_t            awaiting_evicted  = 0;
  uint64_t            paired_overwritten = 0;
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    fe_residency = s.fe_residency_us;
    fe_busy      = s.fe_busy_us;
    fe_gap       = s.fe_gap_us;
    fe_slots     = s.fe_slots;
    fe_cbs       = s.fe_cbs;
    fe_carried   = s.fe_carried;
    fe_late_deposit_to_start = s.fe_late_deposit_to_start_us;
    fe_late_start_to_end     = s.fe_late_start_to_end_us;
    for (unsigned i = 0; i != lane_stats_t::nof_slow_fe_carried; ++i) {
      fe_slow[i] = s.fe_slow[i];
    }
    fe_carried_total              = s.fe_carried_blocks_total;
    fe_carried_dropped            = s.fe_carried_dropped;
    fe_unresolved_never_committed = s.fe_unresolved_never_committed;
    fe_unresolved_unfinished      = s.fe_unresolved_unfinished;
    fe_unresolved_no_timestamps   = s.fe_unresolved_no_timestamps;
    residency = s.residency_us;
    busy      = s.busy_us;
    gap       = s.gap_us;
    period    = s.period_us;
    queue_to_weights = s.queue_to_weights_us;
    queue_to_burst   = s.queue_to_burst_us;
    hole_to_weights = s.hole_to_weights_us;
    hole_to_burst   = s.hole_to_burst_us;
    host_to_weights = s.host_to_weights_us;
    host_to_burst   = s.host_to_burst_us;
    for (unsigned i = 0; i != static_cast<unsigned>(stage::count); ++i) {
      stage_busy[i] = s.stage_busy_us[i];
      stage_cbs[i]  = s.stage_cbs[i];
    }
    lanes          = s.lanes;
    cbs            = s.cbs;
    cbs_max        = s.cbs_max;
    dropped        = s.dropped_cbs;
    carried        = s.carried_over;
    period_dropped = s.period_dropped;
    busy_ratio           = s.busy_ratio;
    paired_residency     = s.paired_residency_us;
    paired_busy          = s.paired_busy_us;
    paired_t2f           = s.paired_t2f_us;
    paired_ce            = s.paired_ce_us;
    paired_iq2ce         = s.paired_iq2ce_us;
    paired_iq2eqdem      = s.paired_iq2eqdem_us;
    paired_eqdem         = s.paired_eqdem_us;
    paired_busy_ratio    = s.paired_busy_ratio;
    paired_eqdem_ratio   = s.paired_eqdem_ratio;
    phase_samples        = s.phase_samples;
    paired_matches       = s.paired_matches;
    paired_no_lane       = s.paired_no_lane;
    paired_stale         = s.paired_stale;
    lanes_named          = s.lanes_named;
    lanes_unnamed        = s.lanes_unnamed;
    awaiting_now         = s.awaiting_phase.size();
    awaiting_evicted     = s.awaiting_evicted;
    paired_overwritten   = s.paired_overwritten;
  }

  // The front end has its own series and does not need a lane to be worth reporting: a run of the
  // demodulator alone (its test) has transforms but no back-end lane at all.
  const auto print_front_end = [&]() {
    if ((fe_slots == 0) && (fe_carried_total == 0)) {
      return;
    }
    if (fe_slots != 0) {
      // NOTE the population: these are the blocks that were ALREADY final when their own slot's group closed.
      // With the hand-over armed (the default) the lane commits the block, so that is a minority - and a biased
      // one (the fast blocks). The rest are NOT lost: they are the Q9-F2 carried lines printed right below, and
      // the two must be read together (never read this series as "the front end's cost" on its own).
      std::fprintf(stderr,
                   "[ul_gpu_lane] dft slots=%llu cbs=%llu carried=%llu (front-end queue, one group per slot; "
                   "these are only the blocks that were final at their own group's close - the rest are the "
                   "Q9-F2 carried lines below)\n",
                   static_cast<unsigned long long>(fe_slots),
                   static_cast<unsigned long long>(fe_cbs),
                   static_cast<unsigned long long>(fe_carried));
      print_series("dft residency", fe_residency);
      print_series("dft busy", fe_busy);
      print_series("dft gap", fe_gap);
    }
    // Q9-F2: the blocks that were still not final when their own slot's group closed. With the hand-over armed
    // (the default) these are the rule rather than the exception - the LANE commits the block, not the engine -
    // so this is where a front-end block's own GPU window is finally readable, including the ones the registry's
    // sweep commits and no other instrument covers.
    const uint64_t unresolved_total = fe_unresolved_never_committed + fe_unresolved_unfinished +
                                      fe_unresolved_no_timestamps;
    std::fprintf(stderr,
                 "[ul_gpu_lane] dft carried blocks (Q9-F2): resolved=%zu of %llu (never committed=%llu, "
                 "committed but unfinished at exit=%llu, no GPU timestamps=%llu, dropped over the bound=%llu)\n",
                 fe_late_deposit_to_start.size(),
                 static_cast<unsigned long long>(fe_carried_total),
                 static_cast<unsigned long long>(fe_unresolved_never_committed),
                 static_cast<unsigned long long>(fe_unresolved_unfinished),
                 static_cast<unsigned long long>(fe_unresolved_no_timestamps),
                 static_cast<unsigned long long>(fe_carried_dropped));
    if (!fe_late_deposit_to_start.empty()) {
      print_series("dft carried deposit ->GPU start", fe_late_deposit_to_start);
      print_series("dft carried GPU start ->end", fe_late_start_to_end);
      std::fprintf(stderr,
                   "[ul_gpu_lane] dft carried slowest by DEVICE time (start -> end; a block that RAN for seconds "
                   "is the device, one whose deposit -> start is the seconds waited in the queue):\n");
      for (const lane_stats_t::fe_slow_block& block : fe_slow) {
        if (!block.used) {
          continue;
        }
        std::fprintf(stderr,
                     "[ul_gpu_lane]   slot=%llu deposit->start=%.1fus start->end=%.1fus%s\n",
                     static_cast<unsigned long long>(block.has_slot ? block.slot : 0),
                     block.deposit_to_start_us,
                     block.start_to_end_us,
                     (block.start_to_end_us > 100000.0) ? "  <- the device held THIS block" : "");
      }
    }
    if (unresolved_total != 0) {
      // Never silent: a block that never resolved is either a deposit nobody committed (a defect) or one the
      // GPU had not finished at the exit (the leg was stopped inside a stall - which is itself the reading).
      std::fprintf(stderr,
                   "[ul_gpu_lane] dft carried blocks still unresolved at exit=%llu - \"cannot read\" is not "
                   "\"no stall\" (a never-committed deposit is the hand-over's own defect)\n",
                   static_cast<unsigned long long>(unresolved_total));
    }
  };

  // ---- P0-5: the lane's own metrics against the phase segments of the SAME hop ------------------------
  //
  // Everything above is one population (the lanes), and the [ul_time_frequency] / [ul_channel_estimation] /
  // [ul_equalization_demod] series are another (the CRC-OK hops, one sample per transport block). The two
  // ratios this report exists for - "how much of the residency the device actually executed" and "does the
  // equalization+demodulation segment cover the residency" - were therefore read across two populations until
  // this block existed, and the pairing turns them into statements about one hop. The counts come FIRST and in
  // full: a paired population that is smaller than the phase series is a fact about the join, and a reader who
  // only sees the medians cannot tell it from a leg whose phases were half recorded.
  const auto print_pairing = [&]() {
    const auto median_of = [](std::vector<double>& v) {
      if (v.empty()) {
        return std::numeric_limits<double>::quiet_NaN();
      }
      std::sort(v.begin(), v.end());
      return percentile(v, 0.5);
    };
    const double busy_ratio_med    = median_of(busy_ratio);
    const double paired_busy_med   = median_of(paired_busy_ratio);
    const double paired_eqdem_med  = median_of(paired_eqdem_ratio);
    // "Reproduced" here means "within +-0.05 of the value the unpaired reading claimed". This is a DESCRIPTION
    // of a reading, not a criterion: nothing in this line can fail a leg (no threshold for the pairing was ever
    // registered), and it exists because a reader who has to do the comparison in their head does not do it.
    const auto reproduced = [](double ratio, double target) {
      if (std::isnan(ratio)) {
        return "NOT READABLE (no paired samples)";
      }
      return (std::abs(ratio - target) <= 0.05) ? "REPRODUCED" : "NOT reproduced";
    };

    if (phase_samples == 0) {
      std::fprintf(stderr,
                   "[ul_gpu_lane] paired with the phase segments (P0-5): no phase sample was announced - the"
                   " phase segments were off (OCUDU_UL_PHASE_SEGMENTS=1 asks for them inside the lane), or the\n"
                   "               probe that records them is not compiled in (ENABLE_FLOW_PROBES). lanes=%llu"
                   " (slot named=%llu, not named=%llu)\n",
                   static_cast<unsigned long long>(lanes),
                   static_cast<unsigned long long>(lanes_named),
                   static_cast<unsigned long long>(lanes_unnamed));
      return;
    }
    std::fprintf(stderr,
                 "[ul_gpu_lane] paired with the phase segments (P0-5): samples=%llu of phase_samples=%llu"
                 " (no lane for the slot=%llu, lane older than %llds=%llu) over lanes=%llu"
                 " (slot named=%llu, not named=%llu); awaiting at exit=%zu, evicted=%llu,"
                 " overwritten by a later lane for the same slot=%llu\n",
                 static_cast<unsigned long long>(paired_matches),
                 static_cast<unsigned long long>(phase_samples),
                 static_cast<unsigned long long>(paired_no_lane),
                 static_cast<long long>(max_pair_age.count()),
                 static_cast<unsigned long long>(paired_stale),
                 static_cast<unsigned long long>(lanes),
                 static_cast<unsigned long long>(lanes_named),
                 static_cast<unsigned long long>(lanes_unnamed),
                 awaiting_now,
                 static_cast<unsigned long long>(awaiting_evicted),
                 static_cast<unsigned long long>(paired_overwritten));

    // ---- The account, against the SAME counter the pipeline probe announced from (P0-5 + Q13) -----------
    //
    // What the criterion is about (paired samples == the phase-segment samples) is only exact if both counts
    // are read at ONE instant, and the two probes report at different ones: this report runs at exit, while
    // `ul_pipeline_probe::report()` printed its `[ul_time_frequency] samples=` earlier in the shutdown and the
    // observer kept counting until now. Measured on `p05-pair`: that line printed 73528 while this probe had
    // paired 73529 - a reader comparing THOSE two numbers reads a mismatch where there is none. So the count
    // is taken again here, at exit, and the three numbers are printed together with a verdict.
    const size_t series_at_exit = ul_pipeline_probe::get().phase_samples_recorded();
    const bool   account_exact  = (paired_matches == phase_samples) && (phase_samples == series_at_exit);
    std::fprintf(stderr,
                 "[ul_gpu_lane] paired/phase account (P0-5): paired=%llu, announced=%llu, series at exit=%zu"
                 " -> %s; the [ul_time_frequency] line is a SNAPSHOT taken earlier in the shutdown - compare"
                 " a count against THIS line, not against that one\n",
                 static_cast<unsigned long long>(paired_matches),
                 static_cast<unsigned long long>(phase_samples),
                 series_at_exit,
                 account_exact ? "EXACT MATCH"
                              : "MISMATCH (see the counters above: no-lane / stale / overwritten)");
    // The paired series themselves, printed with the same shape as every other series here so the paired and
    // the all-lane populations can be compared line by line (see the header's note on why both are kept).
    print_series("paired residency", paired_residency);
    print_series("paired busy", paired_busy);
    print_series("paired t2f (phase segment)", paired_t2f);
    print_series("paired ce (phase segment)", paired_ce);
    print_series("paired eq_demap (phase segment)", paired_eqdem);
    // ---- Q9-G2 (dev doc 6.165): the WHOLE front of the chain, IQ arrival -> estimator end, and the account
    // against the device-side parts it has to be read with. The three segments above answer "where did the
    // time go BETWEEN landmarks"; this answers "how long from the radio's IQ to a decoded estimate", which is
    // the number the ~470us question is actually about, and it is taken per hop (the sum), not by adding
    // medians. The parts are printed beside it so a reader never has to hold two reports in their head.
    print_series("paired iq2ce (start -> ce, whole front)", paired_iq2ce);
    // The label says what the sum NOW is: all three segments, i.e. the same span [ul_gpu_pipeline] prints
    // as V1. Before 2026-09-30 it said "start -> eq_demap" while the sum dropped `ce` (dev doc 6.196).
    print_series("paired iq2eqdem (start -> llr ready, whole front)", paired_iq2eqdem);
    if (!paired_iq2ce.empty()) {
      const auto med = [](std::vector<double> v) {
        if (v.empty()) {
          return 0.0;
        }
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
      };
      const double t2f_med   = med(paired_t2f);
      const double ce_med    = med(paired_ce);
      const double iq2ce_med = med(paired_iq2ce);
      // The accounting the reading exists for. `residency` is the lane's own device window; the front end's
      // batched dispatch is ~47-51us of device execution (dev doc 6.31/6.159) and `merged_hop` is the whole
      // merged buffer's device window. If IQ->CE is much larger than the device windows it contains, the
      // difference is host-side (dispatch, encode, wake-ups, the waits the lane took) - and THAT is the part
      // no instrument has yet attributed.
      std::fprintf(stderr,
                   "[ul_gpu_lane] Q9-G2 account (dev doc 6.165): iq2ce median=%.1fus = t2f %.1fus + ce %.1fus"
                   " (paired, same hops); lane residency median=%.1fus, busy median=%.1fus -> host+wait share"
                   " of iq2ce = %.1fus (%.0f%%) | read the DEVICE side against it: merged_hop exec p50 and"
                   " the front end's batched dispatch are printed by [metal_stats] and [ul_gpu_lane] dft\n",
                   iq2ce_med,
                   t2f_med,
                   ce_med,
                   paired_residency.empty() ? 0.0 : med(paired_residency),
                   paired_busy.empty() ? 0.0 : med(paired_busy),
                   iq2ce_med - (paired_busy.empty() ? 0.0 : med(paired_busy)),
                   (iq2ce_med > 0.0) ? (100.0 * (iq2ce_med - (paired_busy.empty() ? 0.0 : med(paired_busy))) / iq2ce_med)
                                     : 0.0);
    }
    std::fprintf(stderr,
                 "[ul_gpu_lane] paired ratios (P0-5): busy/residency median=%.3f over ALL lanes' own"
                 " ratio=%.3f; eq_demap/residency median=%.3f\n",
                 paired_busy_med,
                 busy_ratio_med,
                 paired_eqdem_med);
    std::fprintf(stderr,
                 "[ul_gpu_lane] paired reading (P0-5): \"residency is ~95%% busy\" (0.95 +- 0.05) is %s"
                 " (%.3f); \"eq_demap ~ residency\" (1.00 +- 0.05) is %s (%.3f)\n",
                 reproduced(paired_busy_med, 0.95),
                 paired_busy_med,
                 reproduced(paired_eqdem_med, 1.0),
                 paired_eqdem_med);
  };
  if (lanes == 0) {
    if ((fe_slots == 0) && (fe_carried_total == 0)) {
      std::fprintf(stderr, "[ul_gpu_lane] no lanes recorded\n");
    } else {
      // Q9-F2: a run whose front-end blocks were ALL carried (nothing was final at its own group's close) has
      // fe_slots == 0 and still has something to say - the carried readings are printed by print_front_end().
      // The one thing it must not do is report silence: "no series" would then read as "no front end".
      if (fe_slots == 0) {
        std::fprintf(stderr,
                     "[ul_gpu_lane] dft: no slot group closed with a final block, but %llu front-end block(s) "
                     "were carried - see the Q9-F2 lines below\n",
                     static_cast<unsigned long long>(fe_carried_total));
      }
      print_front_end();
    }
    print_pairing();
    return;
  }

  // Header line first: how many lanes were seen and how many command buffers each of them held, plus
  // the accounting that says whether the four series below can be trusted.
  std::fprintf(stderr,
               "[ul_gpu_lane] lanes=%llu cbs/lane=%.2f (max=%llu) dropped=%llu carried=%llu period_dropped=%llu\n",
               static_cast<unsigned long long>(lanes),
               static_cast<double>(cbs) / static_cast<double>(lanes),
               static_cast<unsigned long long>(cbs_max),
               static_cast<unsigned long long>(dropped),
               static_cast<unsigned long long>(carried),
               static_cast<unsigned long long>(period_dropped));
  print_series("residency", residency);
  print_series("busy", busy);
  print_series("gap", gap);
  // The host's share of that gap (see ocudu_metal_lane_clock.h): gap = this + (the fences and the
  // command queue). Printed next to the gap it belongs to instead of being inferred from it.
  print_series("gap: stage entry -> extraction commit (host)", s.handover_us);
  // The whole host participation in the hop, not just its head (dev doc 6.95): entry -> the commit of the
  // lane's OWN command buffer, i.e. up to the moment the CPU stands aside. The distance between the two
  // series is the work the host still does AFTER the extraction on the route where the lane is one buffer.
  print_series("host: stage entry -> lane commit", s.entry_to_lane_commit_us);
  // The CPU of the SAME window, so "the host took 114 us" can be read as "of which it was running N us". The
  // distance to the line above is preemption inside the activation - the quantity a Mach time constraint can
  // recover, and the one the 1 ms watchdog cannot see (see the series' comment).
  print_series("host cpu: stage entry -> lane commit", s.entry_to_lane_commit_cpu_us);
  print_series("gap: commit -> first command buffer starts (queue)", s.start_delay_us);
  // The same distance for the other two command buffers of the lane. The three together say whether
  // the gap is the device being busy when a buffer arrives (all three large) or one buffer being
  // handed over late (one large, the others small). See close_lane() for why the first of them used
  // to read identically zero.
  print_series("queue: weights commit -> weights start", queue_to_weights);
  print_series("queue: burst commit -> burst start", queue_to_burst);
  // ---- Q9-B: where a command buffer's life went, for the ones that took the longest ------------------
  //
  // The hand-over's reader waits for the whole of `commit -> completion` (P0-7 measures it per BLOCK, and
  // on `p08-conc2` it was 5.003 s for a block claimed in 3 ms). This splits that into the two things it can
  // be: the queue not having started the buffer, and the device holding it - and the table names the worst
  // ones with their slot, so a leg's answer is a row and not an average.
  print_series("commit -> completion (Q9-B, all stages)", s.commit_to_end_us);
  // The same window split for the WHOLE population (see the series' comment): the queue's share and the
  // device's share of the median command buffer, which is what the lane's busy window is made of.
  print_series("commit -> start (Q9-B, the queue)", s.commit_to_start_us);
  print_series("start -> end (Q9-B, the device)", s.start_to_end_us);
  {
    bool printed_header = false;
    for (const lane_stats_t::slow_cb& slow : s.slow_cbs) {
      if (!slow.used) {
        continue;
      }
      if (!printed_header) {
        std::fprintf(stderr,
                     "[ul_gpu_lane] slowest command buffers by commit -> completion (Q9-B): commit->start is "
                     "the queue, start->end is the device\n");
        printed_header = true;
      }
      std::fprintf(stderr,
                   "[ul_gpu_lane]   slot=%llu stage=%s commit->start=%.1fus start->end=%.1fus commit->end=%.1fus\n",
                   static_cast<unsigned long long>(slow.slot),
                   stage_name(static_cast<gpu_lane_probe::stage>(slow.stage)),
                   slow.commit_to_start_us,
                   slow.start_to_end_us,
                   slow.commit_to_end_us);
    }
  }
  // The lane's gap split by where it sits, with the host's own reading of the same two transitions
  // next to each device hole (see lane_stats_t). The two device figures add up to gap whenever the
  // lane holds one command buffer per stage; the host figures say whether the host had handed that
  // command buffer over by then.
  print_series("gap: extraction end -> weights start (device)", hole_to_weights);
  print_series("gap: weights end -> burst start (device)", hole_to_burst);
  print_series("host: extraction commit -> weights commit", host_to_weights);
  // NOT "extraction commit -> burst commit" - the transition this series is filled from starts at the
  // WEIGHTS commit, and the two are far apart (measured: 238.3us vs 94.6us on air), which is exactly
  // the mistake this label spelled out once.
  print_series("host: weights commit -> burst commit", host_to_burst);
  print_series("period", period);

  print_front_end();

  std::fprintf(stderr, "[ul_gpu_lane] busy split:");
  double busy_total = 0;
  for (unsigned i = 0; i != static_cast<unsigned>(stage::count); ++i) {
    busy_total += stage_busy[i];
  }
  for (unsigned i = 0; i != static_cast<unsigned>(stage::count); ++i) {
    if (stage_cbs[i] == 0) {
      continue;
    }
    std::fprintf(stderr,
                 " %s=%.1fus/lane (%.0f%% of busy, cbs/lane=%.2f)",
                 stage_name(static_cast<stage>(i)),
                 stage_busy[i] / static_cast<double>(lanes),
                 (100.0 * stage_busy[i]) / std::max(1.0, busy_total),
                 static_cast<double>(stage_cbs[i]) / static_cast<double>(lanes));
  }
  std::fprintf(stderr, "\n");

  print_pairing();
}

namespace {

/// \brief Median of a copy, so the check can run before/independently of the report (which sorts in place).
double median_copy(std::vector<double> v)
{
  if (v.empty()) {
    return -1.0;
  }
  std::sort(v.begin(), v.end());
  return percentile(v, 0.5);
}

/// \brief The host-participation requirement (dev doc 6.96): the CPU's whole share of a hop is MEASURED.
///
/// The tail mark exists because the head alone (`gap: stage entry -> extraction commit`) is half of the
/// host's participation, and on the fused (production) route the five phase segments are dark by
/// construction - so for two years of legs "how much CPU does one hop cost" had no end-to-end answer, and a
/// mark that silently stops working would put the number back to unreadable without anyone noticing. Hence a
/// check rather than another series: a route that measures the head and no tail is RED ("cannot read" is
/// never "absent", the rule the leg runner enforces on its own reports), and a total shorter than its own
/// head is an instrument defect. Not applicable only when nothing measured the host at all.
const bool lane_host_participation_registered = []() {
  register_phy_pipeline_check(
      {"lane host participation", []() -> std::optional<bool> {
         lane_stats_t&  s           = stats();
         const uint64_t lanes       = s.lanes;
         const uint64_t head        = static_cast<uint64_t>(s.handover_us.size());
         const uint64_t tail        = static_cast<uint64_t>(s.entry_to_lane_commit_us.size());
         const double   head_median = median_copy(s.handover_us);
         const double   tail_median = median_copy(s.entry_to_lane_commit_us);
         std::fprintf(stderr,
                      "tail measured for %llu of %llu lanes (head median %.1fus, total median %.1fus, "
                      "work after the extraction %.1fus; %llu lanes read shorter than their own head)",
                      static_cast<unsigned long long>(tail),
                      static_cast<unsigned long long>(lanes),
                      head_median,
                      tail_median,
                      ((head_median >= 0.0) && (tail_median >= 0.0)) ? (tail_median - head_median) : -1.0,
                      static_cast<unsigned long long>(s.tail_shorter_than_head));
         if ((head == 0) && (tail == 0)) {
           return std::nullopt; // nothing measured the host's side of a hop in this run
         }
         // (a) the head is measured but the tail is not: the instrument went dark on a route that claims to
         //     measure the host (exactly the 7.6.0b state, which is why this is a check and not a comment);
         // (b) a total shorter than its own head: the two marks describe different lanes.
         return (tail > 0) && (s.tail_shorter_than_head == 0);
       }});
  return true;
}();

} // namespace

#endif // OCUDU_METAL_STATS

} // namespace metal
} // namespace ocudu
