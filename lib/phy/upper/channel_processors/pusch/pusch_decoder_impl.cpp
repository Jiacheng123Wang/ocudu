// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "pusch_decoder_impl.h"
#include "ul_capture_frame.h"
#include "ocudu/instrumentation/traces/du_traces.h"
#include "ocudu/ocuduvec/bit.h"
#include "ocudu/ocuduvec/copy.h"
#include "ocudu/ocuduvec/zero.h"
#include "ocudu/phy/upper/channel_processors/pusch/pusch_decoder_notifier.h"
#include "ocudu/phy/upper/channel_processors/pusch/pusch_decoder_result.h"
#include "ocudu/phy/upper/rx_buffer.h"
#include "ocudu/ran/sch/sch_segmentation.h"
#include "ocudu/support/executors/ul_pipeline_probe.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

using namespace ocudu;

/// Number of bits in one byte.
static constexpr unsigned BITS_PER_BYTE = 8;

/// Maximum TBS that implies a 16-bit CRC.
static constexpr unsigned MAX_BITS_CRC16 = 3824;

// Select the CRC for the decoder based on the TBS and the number of codeblocks.
static crc_calculator* select_crc(pusch_decoder_impl::sch_crc& crcs, unsigned tbs, unsigned nof_blocks)
{
  if (nof_blocks > 1) {
    return crcs.crc24B.get();
  }
  // From here, we have only 1 codeblock.
  if (tbs > MAX_BITS_CRC16) {
    return crcs.crc24A.get();
  }
  // One short codeblock.
  return crcs.crc16.get();
}

// Returns, in order, the codeblock length, the message length and the number of data bits.
// The message length is the number of systematic bits of the codeblock. This includes data and, if applicable, CRC,
// zero padding and filler bits.
static std::tuple<unsigned, unsigned, unsigned> get_cblk_bit_breakdown(const codeblock_metadata& cb_meta)
{
  // Get codeblock length, without rate matching.
  unsigned cb_length = cb_meta.cb_specific.full_length;

  // Compute the message length.
  // BG1 has rate 1/3 and BG2 has rate 1/5.
  constexpr unsigned INVERSE_BG1_RATE = 3;
  constexpr unsigned INVERSE_BG2_RATE = 5;
  unsigned           inverse_rate =
      (cb_meta.tb_common.base_graph == ldpc_base_graph_type::BG1) ? INVERSE_BG1_RATE : INVERSE_BG2_RATE;
  unsigned msg_length = cb_length / inverse_rate;

  // Number of data bits (no CRC, no filler bits - may contain zero-padding).
  unsigned nof_data_bits = msg_length - cb_meta.cb_specific.nof_crc_bits - cb_meta.cb_specific.nof_filler_bits;

  return {cb_length, msg_length, nof_data_bits};
}

// Computes the number of entire CBs present in the CW buffer, given the CB segmentation information and the number of
// available CW softbits.
static unsigned
get_nof_available_codeblocks(static_vector<described_rx_codeblock, MAX_NOF_SEGMENTS>& described_codeblocks,
                             unsigned                                                 nof_cw_softbits)
{
  unsigned i_cb = 0;
  for (unsigned nof_cbs = described_codeblocks.size(); i_cb != nof_cbs; ++i_cb) {
    unsigned i_cb_end = described_codeblocks[i_cb].second.cb_specific.cw_offset +
                        described_codeblocks[i_cb].second.cb_specific.rm_length;

    // Stop counting codeblocks if not all softbits of the current codeblock are available.
    if (i_cb_end > nof_cw_softbits) {
      break;
    }
  }
  return i_cb;
}

pusch_decoder_buffer& pusch_decoder_impl::new_data(span<uint8_t>                       transport_block_,
                                                   unique_rx_buffer                    unique_rm_buffer_,
                                                   pusch_decoder_notifier&             notifier,
                                                   const pusch_decoder::configuration& cfg)
{
  internal_states previous_state = current_state.exchange(internal_states::collecting);
  ocudu_assert(previous_state == internal_states::idle,
               "Invalid state. It was expected to be {} but it was {}.",
               to_string(internal_states::idle),
               to_string(previous_state));

  transport_block  = transport_block_;
  unique_rm_buffer = std::move(unique_rm_buffer_);
  result_notifier  = &notifier;
  current_config   = cfg;
  softbits_count   = 0;
  codeblock_llrs.clear();

  // Reset the LDPC decode block timestamp: it is set again when the first codeblock decode starts.
  decode_start_time = {};

  // Reset the Metal library total call duration accumulator: the codeblock tasks add to it when the decoder
  // reports a Metal GPU-side duration for the current transport block.
  metal_decode_elapsed_ns.store(0, std::memory_order_relaxed);
  // Reset the number of iterations per codeblock.
  ocuduvec::zero(cb_stats);

  // Reset the depth-4 usage flag: it is set again by decode() if the model served any codeblock.
  depth4_used = false;

  // Unset the expected number of UL-SCH softbits.
  nof_ulsch_softbits.reset();

  // Compute segmentation configuration.
  segmentation_config.transport_block_size = units::bytes(transport_block.size());
  segmentation_config.base_graph           = current_config.base_graph;
  segmentation_config.rv                   = current_config.rv;
  segmentation_config.mod                  = current_config.mod;
  segmentation_config.Nref                 = current_config.Nref;
  segmentation_config.nof_layers           = current_config.nof_layers;

  // Set the CB counters.
  unsigned tb_size     = transport_block.size() * BITS_PER_BYTE;
  nof_codeblocks       = compute_nof_codeblocks(units::bits(tb_size), segmentation_config.base_graph);
  cb_task_counter      = nof_codeblocks;
  available_cb_counter = 0;

  ocudu_assert(nof_codeblocks == unique_rm_buffer->get_nof_codeblocks(),
               "Wrong number of codeblocks {} (expected {}).",
               unique_rm_buffer->get_nof_codeblocks(),
               nof_codeblocks);

  // Select CRC calculator for inner codeblock checks.
  block_crc = select_crc(crc_set, tb_size, nof_codeblocks);

  return *this;
}

span<log_likelihood_ratio> pusch_decoder_impl::get_next_block_view(unsigned block_size)
{
  internal_states state = current_state.load();
  ocudu_assert(state == internal_states::collecting,
               "Invalid state. It was expected to be {} but it was {}.",
               to_string(internal_states::collecting),
               to_string(state));

  // Makes sure the block size does not overflow the buffer.
  ocudu_assert(softbits_count + block_size <= softbits_buffer.size(),
               "The sum of current buffer number of elements (i.e., {}) and the block size (i.e., {}), exceeds the "
               "total number of elements of the buffer (i.e., {}).",
               softbits_count,
               block_size,
               softbits_buffer.size());

  return span<log_likelihood_ratio>(softbits_buffer).subspan(softbits_count, block_size);
}

void pusch_decoder_impl::set_nof_softbits(units::bits nof_softbits)
{
  internal_states state = current_state.load();
  ocudu_assert(state == internal_states::collecting,
               "Invalid state. It was expected to be {} but it was {}.",
               to_string(internal_states::collecting),
               to_string(state));

  nof_ulsch_softbits.emplace(nof_softbits);

  unsigned modulation_order = get_bits_per_symbol(current_config.mod);
  ocudu_assert(nof_ulsch_softbits->value() % modulation_order == 0,
               "The number of soft bits (i.e., {}) must be multiple of the modulation order (i.e., {}).",
               nof_ulsch_softbits->value(),
               modulation_order);

  // Set derived parameters.
  segmentation_config.nof_ch_symbols = nof_ulsch_softbits->value() / modulation_order;

  // Select view of LLRs.
  span<const log_likelihood_ratio> llrs =
      span<const log_likelihood_ratio>(softbits_buffer).first(nof_ulsch_softbits->value());

  // Generate segmentation information and CB views.
  segmenter->segment(codeblock_llrs, llrs, segmentation_config);

  // All information about the CW segments should be available.
  ocudu_assert(
      nof_codeblocks == codeblock_llrs.size(),
      "The number of described CW segments, i.e., {}, does not match the expected number of codeblocks, i.e., {}.",
      codeblock_llrs.size(),
      nof_codeblocks);

  // Compute the number of currently available codeblocks.
  available_cb_counter = get_nof_available_codeblocks(codeblock_llrs, softbits_count);

  // If there are available codeblocks, start as many decoding tasks as possible.
  if (available_cb_counter > 0) {
    // Fork tasks for new codeblocks.
    for (unsigned i_cb = 0; i_cb != available_cb_counter; ++i_cb) {
      fork_codeblock_task(i_cb);
    }
  }
}

void pusch_decoder_impl::on_new_softbits(span<const log_likelihood_ratio> softbits)
{
  internal_states state = current_state.load();
  ocudu_assert(state == internal_states::collecting,
               "Invalid state. It was expected to be {} but it was {}.",
               to_string(internal_states::collecting),
               to_string(state));

  span<log_likelihood_ratio> block = get_next_block_view(softbits.size());

  // Copy only if the soft bits do not match.
  if (block.data() != softbits.data()) {
    ocuduvec::copy(block, softbits);
  }

  softbits_count += softbits.size();

  if (nof_ulsch_softbits.has_value()) {
    // Codeblocks that have already been dispatched to the decoder.
    unsigned dispatched_codeblocks = available_cb_counter;

    // Update the number of currently available codeblocks.
    available_cb_counter = get_nof_available_codeblocks(codeblock_llrs, softbits_count);

    // Fork tasks for new codeblocks.
    for (unsigned i_cb = dispatched_codeblocks, i_cb_end = available_cb_counter; i_cb != i_cb_end; ++i_cb) {
      fork_codeblock_task(i_cb);
    }
  }
}

void pusch_decoder_impl::on_end_softbits()
{
  // Verify the number of bits match with the configured one.
  ocudu_assert(!nof_ulsch_softbits.has_value() || (*nof_ulsch_softbits == units::bits(softbits_count)),
               "The number of UL-SCH softbits, i.e., {}, does not match the expected value, i.e., {}.",
               units::bits(softbits_count),
               *nof_ulsch_softbits);

  unsigned modulation_order = get_bits_per_symbol(current_config.mod);
  ocudu_assert(softbits_count % modulation_order == 0,
               "The number of soft bits (i.e., {}) must be multiple of the modulation order (i.e., {}).",
               units::bits(softbits_count),
               modulation_order);

  // Skip processing if all codeblock decoding tasks have already been dispatched. This should be the case if the
  // number of CW softbits has been provided by calling set_nof_sofbits.
  if (available_cb_counter == nof_codeblocks) {
    ocudu_assert(nof_ulsch_softbits->value() == softbits_count,
                 "The number of provided softbits (i.e., {}), does not match the expected number (i.e. {}).",
                 units::bits(softbits_count),
                 *nof_ulsch_softbits);

    // Try to transition from collecting to decoding.
    internal_states expected_state = internal_states::collecting;
    if (!current_state.compare_exchange_strong(expected_state, internal_states::decoding)) {
      // If the previous state was not collecting, the only valid state is decoded.
      internal_states state = current_state.load();
      ocudu_assert(state == internal_states::decoded,
                   "Invalid state. It was expected to be {} but it was {}.",
                   to_string(internal_states::decoded),
                   to_string(state));

      // In this case, all the codeblocks have already been decoded. Notify the completion.
      join_and_notify();
    }

    // All codeblocks have already been forked. There is nothing else to do.
    return;
  }

  // Transition to decoding.
  internal_states previous_state = current_state.exchange(internal_states::decoding);
  ocudu_assert(previous_state == internal_states::collecting,
               "Invalid state. It was expected to be {} but it was {}.",
               to_string(internal_states::collecting),
               to_string(previous_state));

  ocudu_assert(!nof_ulsch_softbits.has_value(),
               "The number of CW softbits has been provided and not all CB decoding tasks have been dispatched.");

  // Compute segmentation.
  span<const log_likelihood_ratio> llrs = span<const log_likelihood_ratio>(softbits_buffer).first(softbits_count);

  // Recall that the TB is in packed format.
  segmentation_config.nof_ch_symbols = softbits_count / modulation_order;
  segmenter->segment(codeblock_llrs, llrs, segmentation_config);

  // All information about the CW segments should be available.
  ocudu_assert(
      nof_codeblocks == codeblock_llrs.size(),
      "The number of described CW segments, i.e., {}, does not match the expected number of codeblocks, i.e., {}.",
      codeblock_llrs.size(),
      nof_codeblocks);

  // Iterate for each remaining code block.
  for (unsigned cb_id = 0; cb_id != nof_codeblocks; ++cb_id) {
    fork_codeblock_task(cb_id);
  }
}

void pusch_decoder_impl::codeblock_decode(unsigned cb_id)
{
  auto cb_process_task = [this, cb_id]() {
    span<const log_likelihood_ratio> cb_llrs = codeblock_llrs[cb_id].first;
    const codeblock_metadata&        cb_meta = codeblock_llrs[cb_id].second;
    ocudu_assert(cb_llrs.size() == cb_meta.cb_specific.rm_length, "Wrong rate-matched codeblock length.");

    // Get codeblock length, without rate matching, the message length and the number of data bits (no CRC, no filler
    // bits - may contain zero-padding).
    unsigned cb_length                             = 0;
    unsigned msg_length                            = 0;
    unsigned nof_data_bits                         = 0;
    std::tie(cb_length, msg_length, nof_data_bits) = get_cblk_bit_breakdown(cb_meta);

    // Get data bits from previous transmissions, if any.
    // Messages are written on a dedicated buffer associated to the softbuffer. By doing this, we keep the decoded
    // message in memory and we don't need to compute it again if there is a retransmission.
    bit_buffer message = unique_rm_buffer->get_codeblock_data_bits(cb_id, msg_length);

    // Get the LLRs from previous transmissions, if any, or a clean buffer.
    span<log_likelihood_ratio> rm_buffer = unique_rm_buffer->get_codeblock_soft_bits(cb_id, cb_length);

    span<bool> cb_crcs = unique_rm_buffer->get_codeblocks_crc();

    // The buffer holds new data until a previous decode completes. It is safe to read the flag here because this task
    // runs from the in-sequence decode callback, so the previous repetition has already updated it.
    bool new_data = unique_rm_buffer->is_new_data();

    // Code block processing task.
    trace_point tp = l1_ul_tracer.now();

    // Check current CRC status.
    if (cb_crcs[cb_id]) {
      ocudu_assert(!new_data, "New data reservations reset the CRCs, so a valid CRC implies a retransmission.");

      // Dematch the new LLRs and combine them with the ones from previous transmissions. We do this everytime,
      // including when the CRC for the codeblock is OK (from previous retransmissions), because we may need to
      // decode it again if, eventually, we find out that the CRC of the entire transport block is KO.
      auto decoder_ptr = decoder_pool->get();
      if (decoder_ptr) {
        decoder_ptr->rate_match(rm_buffer, cb_llrs, new_data, cb_meta);
      } else {
        logger.error("Not enough codeblock decoder instances (RM only).");
      }

      if (cb_task_counter.fetch_sub(1) == 1) {
        join_and_notify();
      }
      return;
    }

    // Try to decode.
    std::optional<unsigned> nof_iters;
    auto                    decoder_ptr = decoder_pool->get();
    if (decoder_ptr) {
      // T_start of the pure LDPC decode measurement: the first codeblock's decode
      // invocation (the light link uses single-CB TBs, where this is exact; the
      // slot-keyed pairing in the probe drops leftover starts of the corner cases).
      if (cb_id == 0) {
        ul_pipeline_probe::get().record_ldpc_start(current_config.slot.count());
        decode_start_time = std::chrono::steady_clock::now();
      }
      nof_iters = decoder_ptr->decode(message,
                                      rm_buffer,
                                      cb_llrs,
                                      new_data,
                                      block_crc->get_generator_poly(),
                                      current_config.use_early_stop,
                                      current_config.nof_ldpc_iterations,
                                      cb_meta);
      if (nof_iters.has_value() && decoder_ptr->last_decode_used_depth4()) {
        depth4_used = true;
      }

      // Sum the Metal library call durations of the individual codeblock decodes (one Metal command buffer per
      // codeblock, regardless of the CRC outcome); CPU decoders report no value and contribute nothing.
      if (auto metal_elapsed = decoder_ptr->get_last_decode_metal_elapsed(); metal_elapsed.has_value()) {
        metal_decode_elapsed_ns.fetch_add(static_cast<uint64_t>(metal_elapsed->count()), std::memory_order_relaxed);
      }
    } else {
      // This codeblock was not rate matched, so zero its new data soft bits to avoid combining a retransmission with a
      // previous transport block.
      if (new_data) {
        ocuduvec::zero(rm_buffer);
      }

      logger.error("Not enough codeblock decoder instances.");
    }

    if (nof_iters.has_value()) {
      // If successful decoding, flag the CRC, record number of iterations and copy bits to the TB buffer.
      cb_crcs[cb_id]  = true;
      cb_stats[cb_id] = *nof_iters;
    } else {
      cb_stats[cb_id] = current_config.nof_ldpc_iterations;
    }

    if (cb_task_counter.fetch_sub(1) == 1) {
      join_and_notify();
    }

    l1_ul_tracer << trace_event("cb_decode", tp);
  };

  // Execute task asynchronously if an executor is available and the number of codeblocks is larger than one.
  bool enqueued = false;
  if ((executor != nullptr) && (nof_codeblocks > 1)) {
    enqueued = executor->defer(cb_process_task);
  }

  // Process task synchronously if is not successfully enqueued.
  if (!enqueued) {
    cb_process_task();
  }
}

void pusch_decoder_impl::fork_codeblock_task(unsigned cb_id)
{
  unique_rm_buffer.decode_cb_in_sequence(cb_id, *this);
}

void pusch_decoder_impl::join_and_notify()
{
  // Transition to decoded if the current state is collecting. In this case, skip notifying.
  internal_states expected_state_collecting = internal_states::collecting;
  if (current_state.compare_exchange_strong(expected_state_collecting, internal_states::decoded)) {
    return;
  }

  unsigned   nof_cbs = codeblock_llrs.size();
  span<bool> cb_crcs = unique_rm_buffer->get_codeblocks_crc();

  // Initialize decoder status.
  pusch_decoder_result stats;
  stats.tb_crc_ok            = false;
  stats.nof_codeblocks_total = nof_cbs;
  stats.ldpc_decoder_stats.reset();

  // Record the LDPC decoder implementation type and the uncoded payload (MAC PDU) size for every decoding attempt,
  // regardless of the CRC outcome.
  stats.ldpc_decoder_type = depth4_used ? "depth4" : ldpc_decoder_type;
  stats.mac_pdu_bytes     = transport_block.size();

  // RX phase-segment elapsed times (time-frequency transform, channel estimation, equalization+demodulation),
  // as assembled by the pipeline probe from the per-slot timestamps. Recorded for every decoding attempt,
  // regardless of the CRC outcome; absent when the phase timestamps were not assembled for this TB (e.g. the
  // decode was skipped because the codeblock CRC was already OK).
  if (const auto phases = ul_pipeline_probe::get().get_phase_durations(current_config.slot.count())) {
    stats.t2f_elapsed   = phases->time_frequency;
    stats.ce_elapsed    = phases->channel_estimation;
    stats.eqdem_elapsed = phases->equalization_demod;
  }

  // Record the wall-clock time spent in the LDPC decode block, from the first codeblock decode invocation to the
  // completion of the last one (whether the decoding converged or ran until the maximum number of iterations).
  if (decode_start_time != std::chrono::time_point<std::chrono::steady_clock>()) {
    stats.ldpc_decode_elapsed = std::chrono::steady_clock::now() - decode_start_time;
  }

  // Record the Metal library total call duration, summed over the codeblock decode calls. A zero total means no
  // codeblock invoked the Metal GPU (CPU decoder or a decode that was skipped): report it as not applicable.
  const uint64_t metal_elapsed_ns = metal_decode_elapsed_ns.load(std::memory_order_relaxed);
  if (metal_elapsed_ns != 0) {
    stats.ldpc_metal_elapsed = std::chrono::nanoseconds(metal_elapsed_ns);
  }

  // Calculate statistics.
  std::for_each_n(cb_stats.begin(), nof_cbs, [&stats](unsigned element) { stats.ldpc_decoder_stats.update(element); });

  if (nof_cbs == 1) {
    // When only one codeblock, the CRC of codeblock and transport block are the same.
    stats.tb_crc_ok = cb_crcs[0];

    // Copy the code block only nif the CRC is OK.
    if (stats.tb_crc_ok) {
      const bit_buffer cb_data = unique_rm_buffer->get_codeblock_data_bits(0, transport_block.size() * BITS_PER_BYTE);
      ocuduvec::copy(transport_block, cb_data.get_buffer());
    }
  } else if (std::all_of(cb_crcs.begin(), cb_crcs.end(), [](bool a) { return a; })) {
    // When more than one codeblock, we need to check the global transport block CRC. Note that there is no need to
    // compute the CRC if any of the codeblocks was not decoded correctly.
    unsigned tb_checksum = concatenate_codeblocks();

    bit_buffer tb_data = bit_buffer::from_bytes(transport_block);
    if (crc_set.crc24A->calculate(tb_data) == tb_checksum) {
      stats.tb_crc_ok = true;
    } else {
      // If the checksum is wrong, then at least one of the codeblocks is a false negative. Reset all of them.
      unique_rm_buffer->reset_codeblocks_crc();
    }
  }

  // In case there are multiple codeblocks and at least one has a corrupted codeblock CRC, nothing to do.

  // Transfer last repetition flag, receive buffer ownership and the pointer to the notifier to the stack.
  bool                    last_repetition   = current_config.last_repetition;
  unique_rx_buffer        current_rm_buffer = std::move(unique_rm_buffer);
  pusch_decoder_notifier* notifier          = std::exchange(result_notifier, nullptr);

  // Transition back to idle.
  [[maybe_unused]] internal_states previous_state = current_state.exchange(internal_states::idle);
  ocudu_assert((previous_state == internal_states::decoding) || (previous_state == internal_states::decoded),
               "Invalid state. It expected to be {} or {} but it was {}.",
               to_string(internal_states::decoding),
               to_string(internal_states::decoded),
               to_string(previous_state));

  // G-5 DD-label data hook: dump the decoded TB of CRC-OK slots. Paired with the
  // CE input dump (meta.csv) and the rx grid dump (rx_*.f32); the trailing slot
  // column matches rx_meta.csv's slot column exactly (the async LDPC decode can
  // finish 0.2-3 slots after its grant, so the steady-clock timestamp alone is
  // ambiguous when grants land in adjacent slots).
  if (stats.tb_crc_ok) {
    if (const char* dump_dir = std::getenv("OCUDU_HELENA_DUMP_DIR"); dump_dir != nullptr) {
      static std::atomic<unsigned> dd_idx{0};
      const unsigned               idx = dd_idx.fetch_add(1, std::memory_order_relaxed);
      const auto                   t_us =
          std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
              .count();
      char           path[512];
      const unsigned tb_bits = transport_block.size() * BITS_PER_BYTE;
      std::snprintf(path, sizeof(path), "%s/tb_%08u_tbs%u.bits", dump_dir, idx, tb_bits);
      FILE* f = std::fopen(path, "wb");
      if (f != nullptr) {
        std::fwrite(transport_block.data(), 1, transport_block.size(), f);
        std::fclose(f);
      }
      std::snprintf(path, sizeof(path), "%s/dd_meta.csv", dump_dir);
      f = std::fopen(path, "a");
      if (f != nullptr) {
        // THE SLOT COLUMN IS THE MONOTONIC SLOT INDEX, the same number the capture's PDU sidecar writes
        // (`pdu.slot.count()`). It used to be system_slot(), which restarts with the frame number every 10.24 s: on a
        // long leg its values repeat, so matching a live transport block back to the reception that produced it was
        // ambiguous by construction and the first attempt at label recovery matched the wrong ones (2026-10-27).
        // THE FRAME COLUMN IS THE MONOTONIC ONE (see ul_capture_frame.h): the slot alone repeats every 10.24 s, so a
        // retransmission's block could not be told apart from one decoded ten seconds earlier -- which is exactly the
        // ambiguity that made the first recovery attempt match nothing (2026-10-27).
        //
        // THE ITERATION COLUMNS BELONG TO THE DECODE THAT PASSED THE CRC. On a retransmission the soft buffer holds the
        // earlier transmissions, so these counts describe the block after soft combining, and no other record of them
        // exists: a replay of the first transmission alone never combines and reports only its own attempt. A zero pair
        // means the decode produced no observation (it was skipped because the codeblock CRC was already OK from an
        // earlier transmission); the mean truncates, so a decode that converged immediately also reports zero there,
        // which leaves the max as the column that tells the two apart.
        const unsigned nof_iterations = stats.ldpc_decoder_stats.get_nof_observations();
        const unsigned iterations_mean =
            (nof_iterations != 0) ? static_cast<unsigned>(stats.ldpc_decoder_stats.get_mean()) : 0;
        const unsigned iterations_max = (nof_iterations != 0) ? stats.ldpc_decoder_stats.get_max() : 0;
        std::fprintf(f,
                     "%u,%lld,%u,%u,%u,%llu,%u,%u\n",
                     idx,
                     static_cast<long long>(t_us),
                     tb_bits,
                     stats.nof_codeblocks_total,
                     extended_frame(current_config.slot),
                     static_cast<unsigned long long>(current_config.slot.count()),
                     iterations_mean,
                     iterations_max);
        std::fclose(f);
      }
    }
  }

  // Finally, notify the decoding result. The decoder will become available again. Make sure no more class attributes
  // are used after the notfication, including the noti
  notifier->on_sch_data(stats);

  // Release soft buffer if the CRC is OK and it is the last repetition, otherwise unlock.
  if (stats.tb_crc_ok && last_repetition) {
    current_rm_buffer.on_successful_decode();
  } else {
    current_rm_buffer.on_complete_decode();
  }
}

unsigned pusch_decoder_impl::concatenate_codeblocks()
{
  unsigned   nof_cbs = codeblock_llrs.size();
  bit_buffer tb_data = bit_buffer::from_bytes(transport_block);

  // Transport block write position. Bit index where the code block is copied.
  unsigned tb_offset = 0;

  unsigned tb_checksum = 0;

  for (unsigned cb_id = 0; cb_id != nof_cbs; ++cb_id) {
    const span<const log_likelihood_ratio>& cb_llrs = codeblock_llrs[cb_id].first;
    const codeblock_metadata&               cb_meta = codeblock_llrs[cb_id].second;
    ocudu_assert(cb_llrs.size() == cb_meta.cb_specific.rm_length, "Wrong rate-matched codeblock length.");

    // Get codeblock length, without rate matching, the message length and the number of data bits (no CRC, no filler
    // bits - may contain zero-padding).
    unsigned cb_length                             = 0;
    unsigned msg_length                            = 0;
    unsigned nof_data_bits                         = 0;
    std::tie(cb_length, msg_length, nof_data_bits) = get_cblk_bit_breakdown(cb_meta);

    // Number of TB bits still "empty".
    unsigned free_tb_bits = tb_data.size() - tb_offset;
    // Avoid including zero-padding in the TB.
    unsigned nof_new_bits = std::min(free_tb_bits, nof_data_bits);

    // Get code block data from the buffer.
    bit_buffer cb_data = unique_rm_buffer->get_codeblock_data_bits(cb_id, nof_data_bits);

    // Copy the decoded code block into the transport block buffer.
    ocuduvec::copy_offset(tb_data, tb_offset, cb_data, 0, nof_new_bits);

    // Pack checksum if it is the last code block.
    if (cb_id == nof_cbs - 1) {
      for (unsigned i_byte = 0; i_byte != 3; ++i_byte) {
        tb_checksum = (tb_checksum << 8U) | cb_data.extract(nof_new_bits + i_byte * 8, 8);
      }
    }

    // Increment transport block offset.
    tb_offset += nof_new_bits;
  }

  ocudu_assert(tb_offset == tb_data.size(), "All TB bits should be filled at this point.");

  return tb_checksum;
}
