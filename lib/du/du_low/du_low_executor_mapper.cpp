// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "ocudu/du/du_low/du_low_executor_mapper.h"
#include "ocudu/adt/mpmc_queue.h"
#include "ocudu/phy/phy_pipeline_report.h" // register_p0_report
#include "ocudu/phy/upper/upper_phy_execution_configuration.h"
#include "ocudu/support/error_handling.h"
#include "ocudu/support/executors/executor_decoration_factory.h"
#include "ocudu/support/executors/inline_task_executor.h"
#include "ocudu/support/executors/paced_task_executor.h"
#include "ocudu/support/executors/strand_executor.h"
#include "ocudu/support/executors/task_fork_limiter.h"
#include "ocudu/support/macos_compat.h" // lane_grid_set_slot_duration_ns
#include "ocudu/support/ocudu_assert.h"
#include <algorithm> // std::max (the paced thread count)
#include <cstdio>
#include <cstdlib> // std::getenv / std::strtol (the pacing knobs)

using namespace ocudu;
using namespace odu;

namespace {

/// The paced lane's exit report is `paced_task_executor::report_all_live()`, and it is NOT a pointer to the
/// executor this file creates. It used to be - and that pointer dangles on every air leg, because the executor
/// is owned by this mapper, i.e. by a local of `main`, so it is destroyed BEFORE the atexit handlers run. The
/// handler then locked a mutex inside freed memory and p233/p234/p235 died of it (`Abort trap: 6`,
/// `mutex lock failed: Invalid argument`) halfway through the exit report. The executor keeps a registry of
/// live instances precisely so a report can never reach a dead one; see the header.

/// Helper class to decorate executors with extra functionalities.
struct executor_decorator {
  template <typename Exec, typename Tracer = detail::null_event_tracer>
  task_executor& decorate(Exec&&                             exec,
                          bool                               is_sync,
                          bool                               tracing_enabled,
                          std::optional<unsigned>            throttle_thres,
                          executor_metrics_channel_registry* metrics_channel_registry,
                          const std::string&                 exec_name = "",
                          Tracer*                            tracer    = nullptr)
  {
    if (not is_sync and not tracing_enabled and not metrics_channel_registry and not throttle_thres) {
      // No decoration needed, return the original executor.
      return exec;
    }

    execution_decoration_config cfg;
    if (is_sync) {
      cfg.sync = execution_decoration_config::sync_option{};
    }
    if (throttle_thres.has_value()) {
      cfg.throttle = execution_decoration_config::throttle_option{*throttle_thres};
    }
    if (metrics_channel_registry != nullptr) {
      if constexpr (std::is_same_v<Tracer, file_event_tracer<true>>) {
        cfg.metrics.emplace(exec_name, *metrics_channel_registry, tracing_enabled, tracer);
      } else {
        cfg.metrics.emplace(exec_name, *metrics_channel_registry, tracing_enabled);
      }
    } else if (tracing_enabled) {
      cfg.trace = execution_decoration_config::trace_option{exec_name};
    }
    decorators.push_back(decorate_executor(std::forward<Exec>(exec), cfg));

    return *decorators.back();
  }

private:
  std::vector<std::unique_ptr<task_executor>> decorators;
};

class du_low_executor_mapper_impl : public du_low_executor_mapper
{
public:
  du_low_executor_mapper_impl(const du_low_executor_mapper_config& config)
  {
    if (std::holds_alternative<du_low_executor_mapper_single_exec_config>(config.executors)) {
      const auto& single = std::get<du_low_executor_mapper_single_exec_config>(config.executors);

      ocudu_assert(single.common_executor.executor != nullptr, "Invalid common executor.");
      ocudu_assert(single.common_executor.max_concurrency != 0, "Invalid common executor maximum concurrency.");

      phy_config.pdcch_executor   = single.common_executor;
      phy_config.pdsch_executor   = single.common_executor;
      phy_config.ssb_executor     = single.common_executor;
      phy_config.csi_rs_executor  = single.common_executor;
      phy_config.prs_executor     = single.common_executor;
      phy_config.dl_grid_executor = single.common_executor;
      phy_config.prach_executor   = single.common_executor;
      phy_config.pusch_executor   = single.common_executor;
      phy_config.pucch_executor   = single.common_executor;
      phy_config.srs_executor     = single.common_executor;

      phy_config.pusch_ch_estimator_executor = create_inline_task_executor();

      // The PDSCH processor and the PUSCH decoder shall work synchronously.
      phy_config.pdsch_codeblock_executor = {};
      phy_config.pusch_decoder_executor   = {};
    } else if (std::holds_alternative<du_low_executor_mapper_flexible_exec_config>(config.executors)) {
      const unsigned                           max_pucch_batch_size = 16;
      const unsigned                           max_pusch_batch_size = 1;
      const unsigned                           max_pdsch_batch_size = 16;
      static constexpr std::array<unsigned, 1> pdsch_queue_sizes{default_queue_size};
      static constexpr std::array<unsigned, 1> pucch_queue_sizes{default_queue_size};
      static constexpr std::array<unsigned, 3> pusch_srs_queue_sizes{
          default_queue_size, default_queue_size, default_queue_size};

      // A COPY, so the lane's concurrency can be overridden below without touching the caller's config.
      auto flexible = std::get<du_low_executor_mapper_flexible_exec_config>(config.executors);

      // ---- the STRAND CONTROL: `OCUDU_UL_LANE_CONCURRENCY=1` serialises the lane exactly the way a single
      // paced thread does, and it is the arm the first band sweep was missing. That sweep compared a paced
      // thread against a pool running TWO hops at once and read the whole throughput difference as the price
      // of pacing; but a hop's chain costs more WALL time (GPU waits included) than a slot, so one worker
      // cannot sustain what two could - and the two effects are confounded until this knob separates them.
      // With the pool serialised too, the only difference left between the arms is WHEN the work runs.
      if (const char* lane_conc = std::getenv("OCUDU_UL_LANE_CONCURRENCY");
          (lane_conc != nullptr) && (lane_conc[0] != '\0')) {
        const long over = std::strtol(lane_conc, nullptr, 10);
        if (over > 0) {
          const unsigned derived                 = flexible.max_pusch_and_srs_concurrency;
          flexible.max_pusch_and_srs_concurrency = static_cast<unsigned>(over);
          std::fprintf(stderr,
                       "[ul_lane_exec] OCUDU_UL_LANE_CONCURRENCY=%ld OVERRIDES the derived lane concurrency "
                       "(%u): this is the control arm that separates \"one worker\" from \"work run on a "
                       "grid\"\n",
                       over,
                       derived);
        }
      }

      report_error_if_not(
          flexible.max_pusch_and_srs_concurrency <= flexible.non_rt_medium_prio_exec.max_concurrency,
          "Maximum PUSCH and SRS concurrency (i.e., {}) exceeds the number of main pool threads (i.e., {}).",
          flexible.max_pusch_and_srs_concurrency,
          flexible.non_rt_medium_prio_exec.max_concurrency);

      auto pdsch_executors = create_task_fork_limiter(
          flexible.rt_hi_prio_exec, flexible.max_pdsch_concurrency, pdsch_queue_sizes, max_pdsch_batch_size);

      phy_config.pdcch_executor           = flexible.rt_hi_prio_exec;
      phy_config.pdsch_executor           = pdsch_executors[0];
      phy_config.ssb_executor             = flexible.rt_hi_prio_exec;
      phy_config.csi_rs_executor          = flexible.rt_hi_prio_exec;
      phy_config.prs_executor             = flexible.rt_hi_prio_exec;
      phy_config.dl_grid_executor         = flexible.non_rt_hi_prio_exec;
      phy_config.pdsch_codeblock_executor = pdsch_executors[0];
      phy_config.prach_executor           = flexible.non_rt_hi_prio_exec;
      phy_config.pucch_executor =
          create_task_fork_limiter(
              flexible.non_rt_hi_prio_exec, flexible.max_pucch_concurrency, pucch_queue_sizes, max_pucch_batch_size)
              .front();
      auto pusch_srs_execs                   = create_task_fork_limiter(flexible.non_rt_medium_prio_exec,
                                                      flexible.max_pusch_and_srs_concurrency,
                                                      pusch_srs_queue_sizes,
                                                      max_pusch_batch_size);
      phy_config.pusch_ch_estimator_executor = pusch_srs_execs[0];
      phy_config.pusch_executor              = pusch_srs_execs[1];
      // ---- P6.1: the UL lane can run on its OWN, GRID-PACED thread (plan doc §11.17) ------------------
      //
      // The lane's work is enqueued exactly as before; what changes is WHEN the thread runs it: it wakes on the
      // radio-derived grid, waits a BOUNDED time for work, runs what arrived, and counts a skip when nothing
      // did. That is the elastic band, and it is the one shape that can make the commit cadence independent of
      // the arrival jitter - a delay on the existing dispatch path cannot (p224/p225).
      //
      // The period is a PARAMETER, not a constant: `OCUDU_UL_PACED_LANE` carries it in microseconds (500 at
      // 30 kHz, 1000 at 15 kHz), and the same number is handed to the grid so the thread's ticks and the lane's
      // clamp describe one clock. Lead and band come from OCUDU_UL_PACED_LEAD_US / _WAIT_US; all three are
      // printed by the leg's own header, so a leg records what it ran with.
      if (const char* paced_us = std::getenv("OCUDU_UL_PACED_LANE");
          (paced_us != nullptr) && (paced_us[0] != '\0') && (paced_us[0] != '0')) {
        const int64_t period_us = std::strtol(paced_us, nullptr, 10);
        const auto    env_us    = [](const char* name, int64_t fallback) {
          const char* v = std::getenv(name);
          return ((v == nullptr) || (v[0] == '\0')) ? fallback : std::strtol(v, nullptr, 10);
        };
        const int64_t lead_us = env_us("OCUDU_UL_PACED_LEAD_US", 0);
        const int64_t wait_us = env_us("OCUDU_UL_PACED_WAIT_US", 300);
        // HOW MANY THREADS SHARE THE GRID. One thread serialises what the pool ran concurrently, and the first
        // air sweep against a 2-concurrent pool showed the difference being read as the price of pacing - a
        // hop's chain costs more wall time (GPU waits included) than a slot, so one thread cannot sustain the
        // slot rate two can. The default is 1 (the arm that was flown); 2 is the like-for-like comparison.
        const int64_t threads = std::max(int64_t{1}, env_us("OCUDU_UL_PACED_THREADS", 1));
        ocudu::compat::lane_grid_set_slot_duration_ns(period_us * 1000);
        // The thread is created with the same realtime INTENT the pool workers carry, so that a leg with the
        // pacing on and the constraint off compares like for like: with `no_realtime()` this thread would sit a
        // tier below the pool it replaced, and the arm would be measuring the tier as much as the pacing. With a
        // constraint declared the intent is moot - Darwin drops the QoS class and the reservation takes over,
        // which the [sched_tc] line says out loud.
        auto paced                = std::make_unique<paced_task_executor>("pusch_lane",
                                                           default_queue_size,
                                                           std::chrono::microseconds{period_us},
                                                           std::chrono::microseconds{lead_us},
                                                           std::chrono::microseconds{wait_us},
                                                           static_cast<unsigned>(threads),
                                                           os_thread_realtime_priority::max() - 2);
        phy_config.pusch_executor = {paced.get(), 1};
        // The mapper owns it: `executors` is where this class keeps the executor instances it creates, and the
        // thread must outlive the PHY that calls into it.
        executors.push_back(std::move(paced));
        std::fprintf(stderr,
                     "[paced_exec] OCUDU_UL_PACED_LANE=%lldus: the PUSCH lane runs on %lld grid-paced "
                     "thread(s) \"pusch_lane\" (lead=%lldus, band=%lldus - and the band is CLAMPED below the "
                     "period, because a longer wait spans several ticks); declare their reservation with "
                     "OCUDU_SCHED_TIME_CONSTRAINT=pusch_lane=<period>/<computation>/<constraint>\n",
                     static_cast<long long>(period_us),
                     static_cast<long long>(threads),
                     static_cast<long long>(lead_us),
                     static_cast<long long>(wait_us));
        // BOTH exit paths, and that is the rule this file learned the hard way from the other direction: the
        // lane grid was registered with atexit only and was lost on a forced exit, while this one was
        // registered with the P0 registry only and was lost on a GRACEFUL exit - an air leg's stop prints the
        // atexit reports, and no P0 dump runs. A reading that is only on one path is a reading that goes
        // missing exactly when someone needs it.
        register_exit_report(paced_task_executor::report_all_live);
      }
      // ---- P0-6: the SHAPE that value produced, next to the value itself ---------------------------
      // All three views come from one create_task_fork_limiter(), so they share max_concurrency. A value
      // of 1 (or less) is not "a limit of one" - it is create_task_fork_limiter() returning a STRAND,
      // i.e. the PUSCH lane serialises: one hop in it at a time. That distinction is what the latency
      // workstream opens with (doc_chinese/phy_latency/high_level_status_and_plan.md, Q8): a long channel-estimation
      // segment is lane QUEUEING only if the lane really is serial, and the "single lane" readings on
      // record came from n1 legs whose derived value differs from an n78 cell's.
      std::fprintf(stderr,
                   "[ul_lane_exec] PUSCH lane executor: max_pusch_and_srs_concurrency=%u, medium pool "
                   "max_concurrency=%u -> pusch_executor.max_concurrency=%u (%s)\n",
                   flexible.max_pusch_and_srs_concurrency,
                   flexible.non_rt_medium_prio_exec.max_concurrency,
                   phy_config.pusch_executor.max_concurrency,
                   (phy_config.pusch_executor.max_concurrency <= 1)
                       ? "a serialising STRAND: ONE PUSCH hop at a time (5.9.33/5.9.35's 'single lane')"
                       : "a task fork limiter: that many PUSCH hops may overlap");
      // The PUSCH decoder and the SRS go to the NON-REAL-TIME LOW PRIORITY pool instead of the third view of the
      // medium-priority one. The fused uplink lane - the estimator, the equalizer and the demapper of one hop, which
      // the PUSCH task above runs - shares the medium pool with them, and a decode occupying one of its slots makes
      // the LANE wait for a thread: measured with the phase segments (s43), the lane's start, from the front end
      // handing its grid over to the estimator stage completing, has a p95 of 3387us against the control arm's
      // 205us, while a hop's own device work is bounded (lane residency p95 1084us, max 2581us). Both pools already
      // exist and the low priority one is otherwise idle on the uplink, so this moves work between them rather than
      // adding threads (design document 5.9.33).
      phy_config.pusch_decoder_executor = flexible.non_rt_low_prio_exec;
      phy_config.srs_executor           = flexible.non_rt_low_prio_exec;

      // ---- dev doc 11.72: the PUSCH CHAIN INLINE on the thread that produced the grid --------------------
      //
      // WHY. On p284/p285 running the front end on the receive thread bought 13.2us of `[ul_time_frequency]` and
      // the end-to-end `[ul_pipeline]` gained NOTHING (-2.0us, the two legs' window populations overlapping): the
      // downstream phases grew by +3.6/+3.0/+2.0us, because the work that left the pool arrived on a thread that
      // then competed with the pool for the same cores. This is the other half of that trade - run the chain ON
      // THE THREAD THAT PRODUCED THE GRID, so neither a dispatch nor a competing thread stands between them.
      // Measured on air (p286): the grid -> lane dispatch is p50 19us / p99 56us, and the merged receive thread
      // carries 99.2us of work per 500us slot, so the chain (CE ~22us + equalization ~52us + LDPC ~65us in cpu
      // mode) fits inside the slot with room to spare.
      //
      // WHY IT IS A KNOB, default off. It changes WHO runs the work, so it is one arm of an A/B and nothing else
      // (the workflow's two-key rule); the reading that judges it is the same pair of legs with and without it.
      //
      // WHY IT REFUSES THE PACED LANE. Both want to own `pusch_executor`; a leg that silently kept the last writer
      // would carry a header line for a knob that did nothing - the failure mode this map has met before.
      if (const char* inline_pusch = std::getenv("OCUDU_UL_INLINE_PUSCH");
          (inline_pusch != nullptr) && (inline_pusch[0] != '\0') && (inline_pusch[0] != '0')) {
        if (const char* paced_us = std::getenv("OCUDU_UL_PACED_LANE");
            (paced_us != nullptr) && (paced_us[0] != '\0') && (paced_us[0] != '0')) {
          report_fatal_error(
              "OCUDU_UL_INLINE_PUSCH=1 and OCUDU_UL_PACED_LANE={} both want to own the PUSCH executor; enable one",
              paced_us);
        }
        executors.emplace_back(std::make_unique<inline_task_executor>());
        // THE CONCURRENCY NUMBER IS NOT ABOUT THE INLINE EXECUTOR - IT IS ABOUT HOW MANY INSTANCES THE UPPER PHY
        // BUILDS, and the first version of this block got that wrong (p288, 2026-10-05). The factory reads it in
        // two places: `max_nof_concurrent_threads` sizes the vector of concurrent estimator/demodulator/decoder
        // instances (processor_factories.cpp:162), and when the decoder has no executor of its own it also sizes
        // the number of PUSCH processors (upper_phy_factories.cpp:966). Writing 1 there therefore SERIALISED the
        // LDPC decode - one decoder instead of two - and that, not a measurement boundary, is why
        // [ul_ldpc_decode] read 169us in the arm against 66us in the control. The lane's own fork limiter is not
        // involved here at all (the executor is assigned directly), so the honest value is the one the CONTROL
        // would have used: the configured PUSCH/SRS concurrency. One change per arm.
        const unsigned inline_concurrency      = std::max(1U, flexible.max_pusch_and_srs_concurrency);
        phy_config.pusch_ch_estimator_executor = {executors.back().get(), inline_concurrency};
        phy_config.pusch_executor              = {executors.back().get(), inline_concurrency};
        // THE DECODER KEEPS THE LOW-PRIORITY POOL IT ALREADY HAD - NOT `{}`, WHICH IS WHAT THE FIRST VERSION DID
        // (p288) AND WHAT MADE [ul_ldpc_decode] READ 169us INSTEAD OF 66us.
        //
        // The dependency first, because it decides what "parallel" can even mean here: inside one PUSCH the LLRs
        // must exist before the decode starts, so those two stages can NEVER overlap (the user's point, and it is
        // right). What CAN overlap is the CODEBLOCKS OF ONE TRANSPORT BLOCK: the decoder splits the TB into N
        // codeblocks and hands each one to its executor as a separate task
        // (pusch_decoder_impl.cpp:396: `if ((executor != nullptr) && (nof_codeblocks > 1)) executor->defer(...)`),
        // waiting for all of them at a barrier (cb_task_counter -> join_and_notify). With `{}` there is no
        // executor, the code falls through to its synchronous path, and the codeblocks are decoded one after
        // another on the calling thread - which is exactly the extra ~100us that reappeared in the arm.
        //
        // So this arm inlines everything UP TO THE LLRs and leaves the decode where the control had it. That is
        // also the shape a thread declaration can budget for: the grid thread carries the receive, the FFT, the
        // grid, the CE and the equalization (~150us p99.9 per activation measured), not the decode.
        fmt::print("Upper PHY PUSCH chain: INLINE up to the LLRs on the calling thread (OCUDU_UL_INLINE_PUSCH=1) - no "
                   "lane dispatch, no fork limiter, the channel estimator runs inline too; the LDPC decoder KEEPS its "
                   "own pool, so the codeblocks of a transport block still overlap; the upper PHY keeps {} concurrent "
                   "instance(s)\n",
                   inline_concurrency);
        // WHERE THIS KNOB IS NOT THE DELIVERY SHAPE. It is mode-agnostic, and in the FUSED LANE the work it moves
        // onto the calling thread includes the Metal submission and its wait: measured in gpu mode, the host stands
        // ~680us in `[cb waitUntilCompleted]` per hop (dev doc 11.94), which does not fit a 500us slot and would
        // leave the receive thread permanently behind. There the POOL WORKER that runs the lane is the thread to
        // declare, and this knob is a DIAGNOSTIC arm (it measures what the lane costs on the front end's thread).
        // Said out loud rather than refused: a leg may want exactly that reading, and a leg that states an arm it
        // did not get is worse than one that fails loudly - but a silent one would be read as the delivery shape.
        fmt::print("  NOTE: in the fused-lane (gpu) pipeline this moves the Metal submit+wait onto the calling "
                   "thread too - a DIAGNOSTIC arm there, not the shape to declare\n");
      }
      // ---- dev doc 11.85: the LDPC DECODE inline as well, so the whole chain IQ -> CRC OK is ONE thread ---------
      //
      // WHY IT IS A SEPARATE KNOB from OCUDU_UL_INLINE_PUSCH. They answer two different questions and the user
      // asked for both together, so each has to be selectable on its own:
      //   * INLINE_PUSCH   = "no dispatch between the grid and the LLRs"      (keeps the decode's pool)
      //   * INLINE_DECODE  = "no dispatch between the LLRs and the CRC verdict"
      // With both on, the whole path from the samples to the CRC verdict runs on the thread that produced the grid.
      //
      // WHAT IT TRADES. The decoder turns one transport block into N codeblocks and can decode them CONCURRENTLY on
      // its pool (pusch_decoder_impl.cpp:396 defers one task per codeblock and waits at a barrier); with `{}` there
      // is no executor, the code takes its synchronous path, and the codeblocks are decoded one after another. That
      // is a real cost - measured at +100us on p288, when it happened by accident - and it is accepted here ON
      // PURPOSE for a different property: with no dispatch inside the chain, the END-TO-END path is ONE reservation
      // subject, so a Mach time constraint on this thread covers IQ samples -> CRC verdict as one thing. A decode
      // left on the pool is protected only by ITS OWN reservation (or by none at all), which is the shape the tail
      // reading just pointed at.
      //
      // NOTE the instance count is NOT touched here: `pusch_executor.max_concurrency` still feeds
      // max_nof_concurrent_threads and the PUSCH processor count (see the INLINE_PUSCH block above), so this knob
      // drops the codeblock parallelism on purpose and nothing else.
      if (const char* inline_decode = std::getenv("OCUDU_UL_INLINE_DECODE");
          (inline_decode != nullptr) && (inline_decode[0] != '\0') && (inline_decode[0] != '0')) {
        phy_config.pusch_decoder_executor = {};
        fmt::print("Upper PHY PUSCH decode: INLINE on the calling thread (OCUDU_UL_INLINE_DECODE=1) - the codeblocks "
                   "of one transport block are decoded one after another, in exchange for having no dispatch "
                   "between the LLRs and the CRC verdict\\n");
      }
    }

    ocudu_assert(phy_config.pdcch_executor.is_valid(), "Invalid PDCCH executor.");
    ocudu_assert(phy_config.pdsch_executor.is_valid(), "Invalid PDSCH executor.");
    ocudu_assert(phy_config.ssb_executor.is_valid(), "Invalid SSB executor.");
    ocudu_assert(phy_config.csi_rs_executor.is_valid(), "Invalid NZP-CSI-RS executor.");
    ocudu_assert(phy_config.prs_executor.is_valid(), "Invalid PRS executor.");
    ocudu_assert(phy_config.dl_grid_executor.is_valid(), "Invalid DL grid pool executor.");
    ocudu_assert(phy_config.pucch_executor.is_valid(), "Invalid PUCCH executor.");
    ocudu_assert(phy_config.pusch_executor.is_valid(), "Invalid PUSCH executor.");
    ocudu_assert(phy_config.pusch_ch_estimator_executor.is_valid(), "Invalid PUSCH channel estimator executor.");
    ocudu_assert(phy_config.prach_executor.is_valid(), "Invalid PRACH executor.");
    ocudu_assert(phy_config.srs_executor.is_valid(), "Invalid SRS executor.");

    if (config.exec_metrics_channel_registry || config.executor_tracing_enable) {
      bool                               executor_tracing_enable  = config.executor_tracing_enable;
      executor_metrics_channel_registry* metrics_channel_registry = config.exec_metrics_channel_registry;

      phy_config.pdcch_executor = wrap_executor_with_metric_tracing(
          phy_config.pdcch_executor, "pdcch_exec", executor_tracing_enable, metrics_channel_registry);
      phy_config.pdsch_executor = wrap_executor_with_metric_tracing(
          phy_config.pdsch_executor, "pdsch_exec", executor_tracing_enable, metrics_channel_registry);
      phy_config.ssb_executor = wrap_executor_with_metric_tracing(
          phy_config.ssb_executor, "ssb_exec", executor_tracing_enable, metrics_channel_registry);
      phy_config.csi_rs_executor = wrap_executor_with_metric_tracing(
          phy_config.csi_rs_executor, "csi_rs_exec", executor_tracing_enable, metrics_channel_registry);
      phy_config.prs_executor = wrap_executor_with_metric_tracing(
          phy_config.prs_executor, "prs_exec", executor_tracing_enable, metrics_channel_registry);
      if (phy_config.pdsch_codeblock_executor.is_valid()) {
        phy_config.pdsch_codeblock_executor = wrap_executor_with_metric_tracing(phy_config.pdsch_codeblock_executor,
                                                                                "pdsch_codeblock_exec",
                                                                                config.executor_tracing_enable,
                                                                                config.exec_metrics_channel_registry);
      }
      phy_config.prach_executor = wrap_executor_with_metric_tracing(
          phy_config.prach_executor, "prach_exec", executor_tracing_enable, metrics_channel_registry);
      phy_config.pusch_executor = wrap_executor_with_metric_tracing(
          phy_config.pusch_executor, "pusch_exec", executor_tracing_enable, metrics_channel_registry);
      phy_config.pusch_ch_estimator_executor = wrap_executor_with_metric_tracing(phy_config.pusch_ch_estimator_executor,
                                                                                 "pusch_ch_est_exec",
                                                                                 config.executor_tracing_enable,
                                                                                 config.exec_metrics_channel_registry);
      if (phy_config.pusch_decoder_executor.is_valid()) {
        phy_config.pusch_decoder_executor = wrap_executor_with_metric_tracing(phy_config.pusch_decoder_executor,
                                                                              "pusch_dec_exec",
                                                                              config.executor_tracing_enable,
                                                                              config.exec_metrics_channel_registry);
      }
      phy_config.pucch_executor = wrap_executor_with_metric_tracing(
          phy_config.pucch_executor, "pucch_exec", executor_tracing_enable, metrics_channel_registry);
      phy_config.srs_executor = wrap_executor_with_metric_tracing(
          phy_config.srs_executor, "srs_exec", executor_tracing_enable, metrics_channel_registry);
    }
  }

  // See interface for documentation.
  const upper_phy_execution_configuration& get_upper_phy_execution_config() const override { return phy_config; }

private:
  /// Default queue size for DU low executors.
  static constexpr unsigned default_queue_size = 2048;

  /// Creates a strand on the top of a given executor.
  std::vector<upper_phy_executor>
  create_strand(upper_phy_executor base_executor, span<const unsigned> queue_sizes, unsigned max_batch)
  {
    ocudu_assert(base_executor.is_valid(), "Invalid executor.");
    ocudu_assert(!queue_sizes.empty(), "Queue sizes must not be empty.");

    // Only one priority level is requested.
    if ((queue_sizes.size() == 1)) {
      // Skip creating a strand if the base executor maximum concurrency is one.
      if (base_executor.max_concurrency == 1) {
        return {base_executor};
      }

      // Create strand without priority queues.
      executors.emplace_back(make_task_strand_ptr<concurrent_queue_policy::lockfree_mpmc>(
          *base_executor.executor, queue_sizes[0], max_batch));
      return {{executors.back().get(), 1}};
    }

    // Instantiate a priority task strand if several priority levels are requested.
    std::vector<concurrent_queue_params> qparams;
    qparams.reserve(queue_sizes.size());
    for (auto qsize : queue_sizes) {
      qparams.emplace_back(concurrent_queue_params{concurrent_queue_policy::lockfree_mpmc, qsize});
    }
    auto prio_strand_ptr = make_priority_task_strand_ptr(*base_executor.executor, qparams);

    // Save executors.
    auto exec_list = prio_strand_ptr->get_executors();
    adaptors.emplace_back(std::move(prio_strand_ptr));

    std::vector<upper_phy_executor> ret;
    for (task_executor& exec : exec_list) {
      ret.emplace_back(upper_phy_executor{.executor = &exec, .max_concurrency = 1});
    }
    return ret;
  }

  /// Creates a task fork limiter on the top of a given executor.
  std::vector<upper_phy_executor> create_task_fork_limiter(upper_phy_executor   base_executor,
                                                           unsigned             max_nof_threads,
                                                           span<const unsigned> queue_sizes,
                                                           unsigned             max_batch)
  {
    ocudu_assert(base_executor.is_valid(), "Invalid executor.");
    ocudu_assert(!queue_sizes.empty(), "Queue sizes must not be empty.");

    // Limit maximum number of threads to the base executor maximum concurrency.
    if ((max_nof_threads == 0) || (max_nof_threads > base_executor.max_concurrency)) {
      max_nof_threads = base_executor.max_concurrency;
    }

    // If the resultant maximum number of threads is one, create a strand.
    if (max_nof_threads <= 1) {
      return create_strand(base_executor, queue_sizes, max_batch);
    }

    // Skip creation of the fork limiter if there is only one queue and the maximum number of threads is equal to the
    // base executor maximum concurrency.
    if ((queue_sizes.size() == 1) && (max_nof_threads == base_executor.max_concurrency)) {
      return {base_executor};
    }

    // Create fork limiter.
    auto fork_limiter = std::make_unique<task_fork_limiter<task_executor&>>(
        *base_executor.executor, max_nof_threads, queue_sizes, max_batch);
    auto execs = fork_limiter->get_executors();
    adaptors.emplace_back(std::move(fork_limiter));

    std::vector<upper_phy_executor> ret;
    for (task_executor& exec : execs) {
      ret.emplace_back(upper_phy_executor{.executor = &exec, .max_concurrency = max_nof_threads});
    }
    return ret;
  }

  /// Creates an inline task executor.
  upper_phy_executor create_inline_task_executor()
  {
    executors.emplace_back(std::make_unique<inline_task_executor>());
    return {executors.back().get(), 1};
  }

  /// Wraps an executor with a metric decorator.
  upper_phy_executor wrap_executor_with_metric_tracing(upper_phy_executor                 base_executor,
                                                       std::string                        exec_name,
                                                       bool                               tracing_enabled,
                                                       executor_metrics_channel_registry* metrics_channel_registry)
  {
    ocudu_assert(base_executor.is_valid(), "Invalid executor.");
    auto* decorated_executor = &decorator.decorate(
        *base_executor.executor, false, tracing_enabled, std::nullopt, metrics_channel_registry, exec_name);
    return {decorated_executor, base_executor.max_concurrency};
  }

  /// Upper physical layer executor configuration.
  upper_phy_execution_configuration phy_config;
  /// List of internal executor instances.
  std::vector<std::unique_ptr<task_executor>> executors;
  /// Strands and task fork limiters used by the mapper.
  std::vector<std::variant<std::unique_ptr<priority_task_strand<task_executor&>>,
                           std::unique_ptr<task_fork_limiter<task_executor&>>>>
                     adaptors;
  executor_decorator decorator;
};

} // namespace

std::unique_ptr<du_low_executor_mapper>
ocudu::odu::create_du_low_executor_mapper(const du_low_executor_mapper_config& config)
{
  return std::make_unique<du_low_executor_mapper_impl>(config);
}
