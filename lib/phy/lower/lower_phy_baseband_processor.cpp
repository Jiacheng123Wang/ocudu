// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "lower_phy_baseband_processor.h"
#include "ocudu/adt/format.h"
#include "ocudu/adt/interval.h"
#include "ocudu/gateways/baseband/buffer/baseband_gateway_buffer_writer_view.h"
#include "ocudu/instrumentation/traces/ru_traces.h"
#include "ocudu/ocudulog/ocudulog.h"
#include "ocudu/ran/slot_point_extended.h"
#include "ocudu/support/executors/ul_pipeline_probe.h"
#include "ocudu/support/macos_compat.h"
#include <stdlib.h>

using namespace ocudu;

namespace {

/// \brief Host 1-minute load average in hundredths, for the receive-wait worst-event context.
int64_t read_ul_rx_load1_x100()
{
#if defined(__linux__) || defined(__APPLE__)
  double loads[1] = {0.0};
  if (getloadavg(loads, 1) != 1) {
    return -1;
  }
  return static_cast<int64_t>(loads[0] * 100.0);
#else
  return -1;
#endif
}

/// \brief Uplink baseband task state.
///
/// The members are destroyed in reverse declaration order, so the buffer returns to the receive buffer pool before the
/// token lets the processor stop. This prevents a use-after-free crash when the uplink task processing is skipped
/// during the teardown.
struct uplink_task_state {
  /// Stop token of the uplink baseband tasks.
  rt_stop_event_token token;
  /// Received baseband buffer.
  baseband_gateway_buffer_ptr buffer;
};

} // namespace

lower_phy_baseband_processor::lower_phy_baseband_processor(const lower_phy_baseband_processor_configuration& config,
                                                           const lower_phy_baseband_processor_dependencies&  deps) :
  logger(ocudulog::fetch_basic_logger("PHY")),
  srate(config.srate),
  nof_samples_in_all_hyper_frames(config.srate.to_kHz() * NOF_HYPER_SFNS * NOF_SFNS * NOF_SUBFRAMES_PER_FRAME),
  rx_buffer_size(config.rx_buffer_size),
  slot_duration(1000 / pow2(to_numerology_value(config.scs))),
  nof_samples_per_slot(static_cast<unsigned>(srate.to_kHz() * slot_duration.count() / 1000)),
  system_time_throttling_ratio(config.system_time_throttling),
  rx_executor(deps.rx_task_executor),
  tx_executor(deps.tx_task_executor),
  uplink_executor(deps.ul_task_executor),
  receiver(deps.receiver),
  transmitter(deps.transmitter),
  uplink_processor(deps.ul_bb_proc),
  downlink_processor(deps.dl_bb_proc),
  rx_buffers(config.nof_rx_buffers, config.nof_rx_ports, config.rx_buffer_size),
  discard_buffer(config.nof_rx_ports, config.rx_buffer_size),
  tx_time_offset(config.tx_time_offset),
  rx_to_tx_max_delay(config.rx_to_tx_max_delay),
  tx_state(config.stop_nof_slots),
  rx_state(config.stop_nof_slots)
{
  static constexpr interval<float> system_time_throttling_range(0, 20);

  ocudu_assert(rx_buffer_size, "Invalid buffer size.");
  ocudu_assert(system_time_throttling_range.contains(config.system_time_throttling),
               "System time throttling (i.e., {}) is out of the range {}.",
               config.system_time_throttling,
               system_time_throttling_range);
  ocudu_assert(config.nof_rx_ports != 0, "Invalid number of receive ports.");
  ocudu_assert(config.nof_tx_ports != 0, "Invalid number of transmit ports.");
}

void lower_phy_baseband_processor::start(baseband_gateway_timestamp init_time, baseband_gateway_timestamp sfn0_ref_time)
{
  // If it is required to start with system frame number 0, then set a time offset to start an SFN earlier.
  start_time_sfn0     = sfn0_ref_time;
  last_rx_timestamp   = init_time;
  rx_slot_aligned     = false;
  nof_phase_blocks    = 0;
  first_rx_call       = true;
  last_completed_slot = 0;

  rx_state.start();
  report_fatal_error_if_not(rx_executor.defer([this]() { ul_process(); }), "Failed to execute initial uplink task.");

  tx_state.start();
  report_fatal_error_if_not(tx_executor.defer([this, init_time]() { dl_process(init_time + rx_to_tx_max_delay); }),
                            "Failed to execute initial downlink task.");
}

void lower_phy_baseband_processor::request_stop()
{
  rx_state.request_stop();
  tx_state.request_stop();
}

void lower_phy_baseband_processor::wait_stop()
{
  rx_state.wait_stop();
  tx_state.wait_stop();

  // Wait for the uplink baseband tasks queued by the receive loop. The tasks that have not run yet skip the processing.
  ul_task_control.stop();
}

void lower_phy_baseband_processor::dl_process(baseband_gateway_timestamp timestamp)
{
  // Check if it is running, notify stop and return without enqueueing more tasks.
  if (!tx_state.on_process()) {
    return;
  }

  // Throttling mechanism to keep a maximum latency of one millisecond in the transmit buffer based on the latest
  // received timestamp.
  {
    // Calculate maximum waiting time to avoid deadlock.
    std::chrono::microseconds timeout_duration = 2 * slot_duration;
    // Maximum time point to wait for.
    std::chrono::time_point<std::chrono::steady_clock> wait_until_tp =
        std::chrono::steady_clock::now() + timeout_duration;
    // Wait until one of these conditions is met:
    // - The reception timestamp reaches the desired value;
    // - The system time reaches the maximum waiting time; or
    // - The lower PHY was stopped.
    while ((timestamp > (last_rx_timestamp.load(std::memory_order_acquire) + rx_to_tx_max_delay)) &&
           (std::chrono::steady_clock::now() < wait_until_tp)) {
      std::this_thread::sleep_for(std::chrono::microseconds(10));
    }
  }

  // Throttling mechanism to slow down the baseband processing.
  if ((system_time_throttling_ratio > 0.0) && (last_tx_time.has_value()) && (last_tx_buffer_size != 0)) {
    // Get current time and calculate the elapsed time since the last call.
    std::chrono::time_point<std::chrono::steady_clock> now     = std::chrono::steady_clock::now();
    std::chrono::nanoseconds                           elapsed = now - *last_tx_time;

    // Calculate the number of samples from the previous transmission to the next one and convert it seconds.
    float expected_elapsed_s = static_cast<double>(last_tx_buffer_size) / srate.to_Hz<float>();

    // Calculate the minimum elapsed time required to satisfy the throttling time.
    std::chrono::nanoseconds minimum_elapsed(
        static_cast<uint64_t>(expected_elapsed_s * 1e9 * system_time_throttling_ratio));

    if (elapsed < minimum_elapsed) {
      std::this_thread::sleep_until(*last_tx_time + minimum_elapsed);
    }
  }
  last_tx_time.emplace(std::chrono::steady_clock::now());

  // Process downlink buffer.
  downlink_processor_baseband::processing_result result =
      downlink_processor.process(apply_timestamp_sfn0_ref(timestamp));
  ocudu_assert(result.buffer, "The buffer must be valid.");

  // Set transmission timestamp.
  result.metadata.ts = timestamp + tx_time_offset;

  // Enqueue transmission.
  trace_point tx_tp = ru_tracer.now();

  // Transmit buffer.
  transmitter.transmit(result.buffer->get_reader(), result.metadata);

  ru_tracer << trace_event("transmit_baseband", tx_tp);

  // Update last buffer size.
  last_tx_buffer_size = result.buffer->get_nof_samples();

  // Enqueue DL process task.
  report_fatal_error_if_not(
      tx_executor.defer([this, new_timestamp = timestamp + last_tx_buffer_size]() { dl_process(new_timestamp); }),
      "Failed to execute downlink processing task");
}

void lower_phy_baseband_processor::ul_process()
{
  // Check if it is running, notify stop and return without enqueueing more tasks.
  if (!rx_state.on_process()) {
    return;
  }

  // Get receive buffer.
  baseband_gateway_buffer_ptr rx_buffer = rx_buffers.get();
  if (!rx_buffer) {
    logger.warning("Insufficient number of receive buffers in the baseband processor (i.e., {}). Discarding...",
                   rx_buffers.capacity());

    // Receive baseband.
    baseband_gateway_receiver::metadata rx_metadata = receiver.receive(discard_buffer.get_writer());

    // Update the receive timestamp only for blocks that carry a radio timestamp (see the normal path below).
    if (rx_metadata.ts != 0) {
      last_rx_timestamp.store(rx_metadata.ts + discard_buffer.get_nof_samples(), std::memory_order_release);
    }

    // Enqueue next iteration if it is running.
    report_fatal_error_if_not(rx_executor.defer([this]() { ul_process(); }), "Failed to execute receive task.");
    return;
  }

  // A block that starts inside a slot cuts one OFDM symbol at its end. While the stream is not aligned to
  // slot boundaries, request only the samples that close the slot. Once aligned, request whole slots so each
  // symbol remains inside one receive block and can be processed in place.
  const bool slot_sized_buffer = (rx_buffer_size == nof_samples_per_slot);
  unsigned   requested_samples = rx_buffer->get_nof_samples();
  if (!rx_slot_aligned && slot_sized_buffer) {
    unsigned phase    = static_cast<unsigned>(last_rx_timestamp.load(std::memory_order_acquire) % nof_samples_per_slot);
    requested_samples = (phase != 0) ? (nof_samples_per_slot - phase) : nof_samples_per_slot;
  }

  // Restore the receive-side UL pipeline probe. The series starts before receive() because the receive wait is
  // part of the end-to-end pipeline; phase-establishment blocks are skipped until the stream is slot-aligned.
  const uint64_t nof_slots_per_sfn_cycle = (nof_samples_in_all_hyper_frames / NOF_HYPER_SFNS) / nof_samples_per_slot;
  const baseband_gateway_timestamp rx_start_timestamp   = last_rx_timestamp.load(std::memory_order_acquire);
  const bool                       block_starts_aligned = (rx_start_timestamp % nof_samples_per_slot) == 0;
  const bool                       record_receive_start = rx_slot_aligned || !slot_sized_buffer || block_starts_aligned;
  if (record_receive_start) {
    const uint64_t slot_now =
        (apply_timestamp_sfn0_ref(rx_start_timestamp) / nof_samples_per_slot) % nof_slots_per_sfn_cycle;
    ul_pipeline_probe::get().record_start(slot_now);
    ul_pipeline_probe::get().record_thread_cpu_boundary(slot_now);
  }

  // Receive baseband.
  const auto rx_call_begin = std::chrono::steady_clock::now();
  {
    const int64_t snapshot_now_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(rx_call_begin.time_since_epoch()).count();
    if (ul_pipeline_probe::get().timing_event_snapshot_wanted(snapshot_now_ns)) {
      ul_pipeline_probe::get().timing_event_snapshot(snapshot_now_ns);
    }
  }
  trace_point                         tp = ru_tracer.now();
  baseband_gateway_receiver::metadata rx_metadata;
  if (requested_samples == rx_buffer->get_nof_samples()) {
    rx_metadata = receiver.receive(rx_buffer->get_writer());
  } else {
    baseband_gateway_buffer_writer_view rx_writer(rx_buffer->get_writer(), 0, requested_samples);
    rx_metadata = receiver.receive(rx_writer);
  }
  const auto rx_call_end = std::chrono::steady_clock::now();
  ru_tracer << trace_event("receive_baseband", tp);

  const int64_t rx_begin_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(rx_call_begin.time_since_epoch()).count();
  const int64_t rx_end_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(rx_call_end.time_since_epoch()).count();
  const int64_t rx_wait_ns         = rx_end_ns - rx_begin_ns;
  const bool    spans_stream_start = first_rx_call;
  first_rx_call                    = false;
  const int64_t air_us             = (requested_samples != 0)
                                         ? (static_cast<int64_t>(requested_samples) * 1000 / static_cast<int64_t>(srate.to_kHz()))
                                         : 0;
  const bool    wants_rx_event     = ul_pipeline_probe::timing_event_wanted_rx(rx_wait_ns);
  const int64_t load1_x100         = wants_rx_event ? read_ul_rx_load1_x100() : -1;
  ul_pipeline_probe::get().record_rx_wait(rx_wait_ns, spans_stream_start, rx_begin_ns, rx_end_ns, air_us, load1_x100);

  // Update the receive timestamp only for blocks that carry a radio timestamp. A block with timestamp 0 is
  // the radio's stop/error return, not a block of the stream; using it would poison the TX throttle and the
  // next block's continuity expectation.
  if (rx_metadata.ts != 0) {
    last_rx_timestamp.store(rx_metadata.ts + requested_samples, std::memory_order_release);
  }

  // A block the transport did not deliver (see rx_error::no_data) carries silence/stale samples and is not a
  // block of the stream. It is dropped without queueing an uplink task; the receive loop must still run so a
  // dead radio cannot park the lower PHY's stop countdown. The pool buffer returns to the pool here.
  if (rx_metadata.error == baseband_gateway_receiver::rx_error::no_data) {
    static std::atomic<bool> no_data_drop_logged{false};
    bool                     expected = false;
    if (no_data_drop_logged.compare_exchange_strong(expected, true, std::memory_order_relaxed)) {
      ocudulog::fetch_basic_logger("PHY").error("Uplink block dropped: the transport did not deliver it ({} samples)",
                                                requested_samples);
    }

    report_fatal_error_if_not(rx_executor.defer([this]() { ul_process(); }), "Failed to execute receive task.");
    return;
  }

#if defined(OCUDU_FLOW_PROBES)
  // Record slot completion once per completed slot. A phase-establishment block can complete the same slot as
  // its successor, hence the monotonic absolute-slot guard.
  if (rx_metadata.ts != 0) {
    const uint64_t block_begin = apply_timestamp_sfn0_ref(rx_metadata.ts);
    uint64_t       completed   = 0;
    if (ul_slot_completed_by_block(block_begin, requested_samples, nof_samples_per_slot, completed) &&
        (completed > last_completed_slot)) {
      last_completed_slot = completed;
      ul_pipeline_probe::get().record_slot_samples_complete(completed % nof_slots_per_sfn_cycle,
                                                            requested_samples,
                                                            rx_wait_ns,
                                                            std::chrono::high_resolution_clock::now());
      ul_pipeline_probe::get().record_slot_rx_wait(completed % nof_slots_per_sfn_cycle, rx_wait_ns, spans_stream_start);
    }
  }
#endif

  // Feed the lane-grid anchor with the radio's own receive frontier. lane_grid_note_slot() keeps only one
  // observation per slot, so calling it for every receive block is intentional.
  if ((rx_metadata.ts != 0) && compat::lane_grid_enabled()) {
    const uint64_t frontier        = apply_timestamp_sfn0_ref(rx_metadata.ts + requested_samples);
    const uint64_t slot_now        = (frontier / nof_samples_per_slot) % nof_slots_per_sfn_cycle;
    int64_t        frontier_abs_ns = -1;
    if (rx_metadata.absolute_ns >= 0) {
      frontier_abs_ns = rx_metadata.absolute_ns +
                        static_cast<int64_t>(requested_samples) * 1000000 / static_cast<int64_t>(srate.to_kHz());
    }
    compat::lane_grid_note_slot(slot_now, rx_end_ns, frontier_abs_ns);
  }

  // Drop receive blocks that cannot be read as whole slots. The radio's stream start is not controlled by the
  // lower PHY, so the first blocks can start inside a slot. Dropping them establishes a slot-aligned stream:
  // every later block holds whole symbols, so symbols are never copied on the host. The bound prevents a stream
  // that never aligns from dropping samples indefinitely; the uplink processor then assembles any split symbol.
  if (!rx_slot_aligned && slot_sized_buffer) {
    const bool block_aligned = (rx_metadata.ts != 0) && (requested_samples == nof_samples_per_slot) &&
                               ((rx_metadata.ts % nof_samples_per_slot) == 0);
    if (block_aligned) {
      rx_slot_aligned = true;
    } else {
      const bool next_aligned =
          (rx_metadata.ts != 0) && ((last_rx_timestamp.load(std::memory_order_acquire) % nof_samples_per_slot) == 0);
      if (next_aligned) {
        rx_slot_aligned = true;
      } else if (nof_phase_blocks < max_phase_blocks) {
        ++nof_phase_blocks;
      } else {
        rx_slot_aligned = true;
        logger.warning("Unable to align the uplink receive stream to slot boundaries; continuing with slot-sized "
                       "blocks.");
      }

      report_fatal_error_if_not(rx_executor.defer([this]() { ul_process(); }), "Failed to execute receive task.");
      return;
    }
  }

  // Queue uplink buffer processing. The task keeps a token until it is destroyed, so stopping waits for it.
  bool success = uplink_executor.defer(
      [this, state = uplink_task_state{ul_task_control.get_token(), std::move(rx_buffer)}, rx_metadata]() mutable {
        // Skip the processing if the processor is stopping.
        if (state.token.is_stop_requested()) {
          return;
        }

        trace_point ul_tp = ru_tracer.now();

        // Process UL.
        uplink_processor.process(std::move(state.buffer), apply_timestamp_sfn0_ref(rx_metadata.ts));

        ru_tracer << trace_event("uplink_baseband", ul_tp);
      });

  if (!success) {
    logger.warning("Failed to execute uplink processing task. Dropping baseband buffer processing...");
  }

  // Enqueue next iteration if it is running.
  report_fatal_error_if_not(rx_executor.defer([this]() { ul_process(); }), "Failed to execute receive task.");
}
