// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "uplink_processor_impl.h"
#include "ocudu/gateways/baseband/buffer/baseband_gateway_buffer_reader_view.h"
#include "ocudu/ocuduvec/copy.h"
#include "ocudu/phy/lower/lower_phy_rx_symbol_context.h"
#include "ocudu/phy/lower/lower_phy_timing_context.h"
#include "ocudu/phy/lower/processors/uplink/prach/prach_processor_baseband.h"
#include "ocudu/phy/lower/processors/uplink/puxch/puxch_processor_baseband.h"
#include "ocudu/phy/lower/processors/uplink/uplink_processor_notifier.h"
#include "ocudu/phy/phy_pipeline_contract.h"
#include "ocudu/support/math/stats.h"
#include <atomic>
#include <cstdint>
#include <cstdio>

using namespace ocudu;

namespace {

/// \brief Host passes over the uplink samples that this processor still makes, per symbol.
///
/// The symbols that fit entirely in the received block and need no CFO compensation are handed to the
/// PRACH and PUxCH processors as views of the receive buffer. The Metal DFT engine wraps that page-aligned
/// allocation with an offset, so the samples are never copied on the host. A symbol that straddles two
/// receive blocks or needs compensation is assembled in a page-aligned temporary buffer; the counters below
/// make both paths checkable in the pipeline-contract report.
class ul_host_stats
{
#if defined(OCUDU_METAL_STATS)
  /// Symbols whose samples went through the compensation round trip.
  std::atomic<uint64_t> round_trips{0};
  /// Symbols processed, so a zero round-trip count can be told from "nothing ran".
  std::atomic<uint64_t> symbols{0};
  /// Commands accepted by the compensation.
  std::atomic<uint64_t> commands{0};
  /// Offset in effect, in hertz, as last observed.
  std::atomic<float> cfo_hz{0.0F};
  /// Symbols read where the radio put them (in-place view of the receive buffer).
  std::atomic<uint64_t> in_place{0};
  /// Symbols copied into a page-aligned temporary buffer.
  std::atomic<uint64_t> assembled{0};
#endif

public:
#if defined(OCUDU_METAL_STATS)
  void count_round_trip() { round_trips.fetch_add(1, std::memory_order_relaxed); }
  void count_symbol() { symbols.fetch_add(1, std::memory_order_relaxed); }
  void count_assembled() { assembled.fetch_add(1, std::memory_order_relaxed); }
  void count_in_place() { in_place.fetch_add(1, std::memory_order_relaxed); }

  uint64_t get_round_trips() const { return round_trips.load(std::memory_order_relaxed); }
  uint64_t get_commands() const { return commands.load(std::memory_order_relaxed); }
  uint64_t get_symbols() const { return symbols.load(std::memory_order_relaxed); }
  uint64_t get_assembled() const { return assembled.load(std::memory_order_relaxed); }
  uint64_t get_in_place() const { return in_place.load(std::memory_order_relaxed); }
  float    get_cfo_hz() const { return cfo_hz.load(std::memory_order_relaxed); }

  /// Samples the state of the compensation (called once per processed symbol).
  void observe(float cfo_Hz, uint64_t nof_commands)
  {
    uint64_t seen = commands.load(std::memory_order_relaxed);
    while ((nof_commands > seen) && !commands.compare_exchange_weak(seen, nof_commands, std::memory_order_relaxed)) {
    }
    cfo_hz.store(cfo_Hz, std::memory_order_relaxed);
  }

  /// Reports once at exit when at least one symbol was processed.
  ~ul_host_stats()
  {
    uint64_t nof_symbols = symbols.load(std::memory_order_relaxed);
    if (nof_symbols == 0) {
      return;
    }
    std::fprintf(stderr,
                 "[ul_host] symbols=%llu in_place=%llu cfo_round_trips=%llu cfo_commands=%llu cfo_hz=%.3f "
                 "assembled=%llu\n",
                 static_cast<unsigned long long>(nof_symbols),
                 static_cast<unsigned long long>(in_place.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(round_trips.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(commands.load(std::memory_order_relaxed)),
                 static_cast<double>(cfo_hz.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(assembled.load(std::memory_order_relaxed)));
  }
#else
  void count_round_trip() {}
  void count_symbol() {}
  void count_assembled() {}
  void count_in_place() {}
  void observe(float /*cfo_Hz*/, uint64_t /*nof_commands*/) {}
#endif
};

ul_host_stats& ul_host_counters()
{
  static ul_host_stats s;
  return s;
}

#if defined(OCUDU_METAL_STATS)
/// Registers the host-side requirements with the pipeline contract.
void register_ul_host_contract_checks()
{
  register_phy_pipeline_check({"cfo compensation", []() -> std::optional<bool> {
                                 const ul_host_stats& c           = ul_host_counters();
                                 uint64_t             round_trips = c.get_round_trips();
                                 uint64_t             commands    = c.get_commands();
                                 float                cfo_hz      = c.get_cfo_hz();
                                 std::fprintf(stderr,
                                              "%llu round trips over %llu symbols, %llu commands, offset %.3f Hz",
                                              static_cast<unsigned long long>(round_trips),
                                              static_cast<unsigned long long>(c.get_symbols()),
                                              static_cast<unsigned long long>(commands),
                                              static_cast<double>(cfo_hz));
                                 if (!phy_pipeline_mode_registry::is_published()) {
                                   return std::nullopt;
                                 }
                                 // Every round trip is counted only while an offset is in effect. A command was
                                 // accepted at some point in the run, so a non-zero round-trip count is legitimate even
                                 // if the last observed offset is zero again by shutdown.
                                 return (round_trips == 0) || (commands != 0);
                               }});

  register_phy_pipeline_check(
      {"host sample assembly", []() -> std::optional<bool> {
         const ul_host_stats& c         = ul_host_counters();
         uint64_t             in_place  = c.get_in_place();
         uint64_t             assembled = c.get_assembled();
         uint64_t             symbols   = c.get_symbols();
         phy_pipeline_mode    mode      = phy_pipeline_mode_registry::get();
         std::fprintf(stderr,
                      "%llu of %llu symbols read where the radio put them, %llu copied into a symbol buffer "
                      "(mode=%s)",
                      static_cast<unsigned long long>(in_place),
                      static_cast<unsigned long long>(symbols),
                      static_cast<unsigned long long>(assembled),
                      to_string(mode));
         if (!phy_pipeline_mode_registry::is_published() || (symbols == 0)) {
           return std::nullopt;
         }
         return (assembled * 100) <= symbols;
       }});
}
#endif // OCUDU_METAL_STATS

} // namespace

lower_phy_uplink_processor_impl::lower_phy_uplink_processor_impl(std::unique_ptr<prach_processor> prach_proc_,
                                                                 std::unique_ptr<puxch_processor> puxch_proc_,
                                                                 const configuration&             config) :
  sector_id(config.sector_id),
  scs(config.scs),
  nof_rx_ports(config.nof_rx_ports),
  nof_slots_per_subframe(get_nof_slots_per_subframe(config.scs)),
  nof_symbols_per_slot(get_nsymb_per_slot(config.cp)),
  nof_samples_per_subframe(config.rate.to_kHz()),
  nof_symbols_per_subframe(nof_symbols_per_slot * get_nof_slots_per_subframe(config.scs)),
  temp_buffer_write_index(0),
  current_symbol_index(0),
  temp_buffer_pool(puxch_processor::max_nof_concurrent_slots * get_nsymb_per_slot(config.cp) + 1,
                   config.nof_rx_ports,
                   2 * config.rate.get_dft_size(config.scs)),
  prach_proc(std::move(prach_proc_)),
  puxch_proc(std::move(puxch_proc_)),
  cfo_processor(config.rate)
{
  ocudu_assert(prach_proc, "Invalid PRACH processor.");
  ocudu_assert(puxch_proc, "Invalid PUxCH processor.");

#if defined(OCUDU_METAL_STATS)
  static const bool checks_registered = []() {
    register_ul_host_contract_checks();
    return true;
  }();
  (void)checks_registered;
#endif

  unsigned symbol_size_no_cp = config.rate.get_dft_size(config.scs);

  // Setup symbol sizes.
  symbol_sizes.reserve(nof_symbols_per_subframe);
  unsigned sf_sample_count = 0;
  for (unsigned i_symbol = 0; i_symbol != nof_symbols_per_subframe; ++i_symbol) {
    unsigned cp_size     = config.cp.get_length(i_symbol, config.scs).to_samples(config.rate.to_Hz());
    unsigned symbol_size = cp_size + symbol_size_no_cp;
    symbol_sizes.emplace_back(symbol_size);
    sf_sample_count += symbol_size;
  }

  // Make sure the number of samples per subframe match the total number.
  report_fatal_error_if_not(sf_sample_count == nof_samples_per_subframe,
                            "The number of samples per subframe does not match the sampling rate.");
}

void lower_phy_uplink_processor_impl::connect(uplink_processor_notifier& notifier_,
                                              prach_processor_notifier&  prach_notifier,
                                              puxch_processor_notifier&  puxch_notifier)
{
  notifier = &notifier_;
  prach_proc->connect(prach_notifier);
  puxch_proc->connect(puxch_notifier);
}

prach_processor_request_handler& lower_phy_uplink_processor_impl::get_prach_request_handler()
{
  return prach_proc->get_request_handler();
}

puxch_processor_request_handler& lower_phy_uplink_processor_impl::get_puxch_request_handler()
{
  return puxch_proc->get_request_handler();
}

uplink_processor_baseband& lower_phy_uplink_processor_impl::get_baseband()
{
  return *this;
}

void lower_phy_uplink_processor_impl::process(baseband_gateway_buffer_ptr samples, baseband_gateway_timestamp timestamp)
{
  // Wrap the whole buffer in a view that shares its ownership.
  unsigned                         nof_samples = samples->get_nof_samples();
  baseband_gateway_buffer_ptr_view samples_view(std::move(samples), 0, nof_samples);

  switch (state) {
    case fsm_states::alignment:
      process_alignment(samples_view, timestamp);
      break;
    case fsm_states::collecting:
      process_collecting(samples_view, timestamp);
      break;
  }
}

void lower_phy_uplink_processor_impl::process_alignment(const baseband_gateway_buffer_ptr_view& samples,
                                                        baseband_gateway_timestamp              timestamp)
{
  // Discard the partially filled symbol, if any, as the alignment is lost.
  filling_buffer.reset();

  // Calculate the sample index within a subframe.
  unsigned i_sample_sf = timestamp % nof_samples_per_subframe;
  unsigned nof_samples = samples.get_nof_samples();

  // Calculate the number of samples from the beginning of the buffer to the next subframe.
  unsigned nof_samples_next_sf = 0;
  if (i_sample_sf != 0) {
    nof_samples_next_sf = nof_samples_per_subframe - i_sample_sf;
  }

  // If the next subframe boundary is within the buffer, then process.
  if (nof_samples_next_sf < nof_samples) {
    baseband_gateway_buffer_ptr_view samples2 = samples.slice(nof_samples_next_sf, nof_samples - nof_samples_next_sf);
    process_symbol_boundary(samples2, timestamp + nof_samples_next_sf);
    return;
  }

  // Otherwise, keep in state alignment.
  state = fsm_states::alignment;
}

void lower_phy_uplink_processor_impl::process_symbol_boundary(const baseband_gateway_buffer_ptr_view& samples,
                                                              baseband_gateway_timestamp              timestamp)
{
  // Calculate the subframe index.
  unsigned i_sf = static_cast<uint64_t>((timestamp / nof_samples_per_subframe) % (NOF_SFNS * NOF_SUBFRAMES_PER_FRAME));

  // Calculate the sample index within the subframe.
  unsigned i_sample_sf = timestamp % nof_samples_per_subframe;

  // Calculate symbol index within the subframe and the sample index within the OFDM symbol.
  unsigned i_sample_symbol = i_sample_sf;
  unsigned i_symbol_sf     = 0;
  while (i_sample_symbol >= symbol_sizes[i_symbol_sf]) {
    i_sample_symbol -= symbol_sizes[i_symbol_sf];
    ++i_symbol_sf;
  }

  // If the sample is not aligned with the beginning of the OFDM symbol, align to next subframe.
  if (i_sample_symbol != 0) {
    process_alignment(samples, timestamp);
    return;
  }

  // Calculate system slot index and the symbol index within the slot.
  unsigned i_slot   = i_sf * nof_slots_per_subframe + i_symbol_sf / nof_symbols_per_slot;
  unsigned i_symbol = i_symbol_sf % nof_symbols_per_slot;

  // Create slot point.
  slot_point slot(to_numerology_value(scs), i_slot % (NOF_SFNS * NOF_SUBFRAMES_PER_FRAME * nof_slots_per_subframe));

  // Prepare current symbol context before collect samples.
  current_slot             = slot;
  current_symbol_index     = i_symbol;
  current_symbol_size      = symbol_sizes[i_symbol_sf];
  temp_buffer_write_index  = 0;
  current_symbol_timestamp = timestamp;

  // Advance the compensation phase to the symbol start before the CFO is updated.
  cfo_processor.advance_to(timestamp);
  if (i_symbol == 0) {
    cfo_processor.next_cfo_command();
  }

  // If the input ended at symbol boundary, the next symbol comes with the next received buffer.
  if (samples.get_nof_samples() == 0) {
    state = fsm_states::collecting;
    return;
  }

  // Process baseband.
  process_collecting(samples, timestamp);
}

void lower_phy_uplink_processor_impl::process_collecting(const baseband_gateway_buffer_ptr_view& samples,
                                                         baseband_gateway_timestamp              timestamp)
{
  ocudu_assert(notifier != nullptr, "Notifier has not been connected.");
  ocudu_assert(nof_rx_ports == samples.get_nof_channels(), "Invalid number of channels.");

  // Check that the timestamp matches with the current sample timestamp.
  if ((current_symbol_timestamp + temp_buffer_write_index) != timestamp) {
    // If the timestamp does not match, the alignment has been lost.
    process_alignment(samples, timestamp);
    return;
  }

  // Get the number of input samples.
  unsigned nof_input_samples = samples.get_nof_samples();

  // Select the minimum among the remainder of samples to process and the number of samples to complete the buffer.
  unsigned nof_samples = std::min(nof_input_samples, current_symbol_size - temp_buffer_write_index);

  // Samples of the current OFDM symbol. If the symbol is entirely contained in the input buffer and it does not require
  // CFO compensation, the view shares the input buffer. Otherwise, the symbol is assembled in a buffer from the pool.
  baseband_gateway_buffer_ptr_view samples_view     = samples.slice(0, nof_samples);
  bool                             symbol_assembled = (filling_buffer != nullptr);
  if ((nof_samples != current_symbol_size) || cfo_processor.has_cfo()) {
    symbol_assembled = true;
    // Get a new buffer from the pool for the first samples of the symbol. The buffer is kept between calls until the
    // symbol is complete, as the symbol samples might be split across several input buffers.
    if (!filling_buffer) {
      filling_buffer = temp_buffer_pool.get();
      if (!filling_buffer) {
        report_fatal_error("Pool of temporary buffers is exhausted.");
      }

      // Resize the temporary buffer.
      filling_buffer->resize(current_symbol_size);

      // The first block of a symbol that needs assembly: count the host copy once.
      ul_host_counters().count_assembled();
    }

    // For each port, concatenate samples.
    for (unsigned i_port = 0; i_port != nof_rx_ports; ++i_port) {
      // Select view of the temporary buffer.
      span<ci16_t> temp_buffer_dst = (*filling_buffer)[i_port].subspan(temp_buffer_write_index, nof_samples);

      // Select view of the input samples.
      span<const ci16_t> temp_buffer_src = samples.get_channel_buffer(i_port).first(nof_samples);

      // Append input samples into the temporary buffer.
      ocuduvec::copy(temp_buffer_dst, temp_buffer_src);
    }

    // Increment the count of samples stored in the temporal buffer.
    temp_buffer_write_index += nof_samples;

    // If the temporal buffer is not full, keep state in-sync and return.
    if (temp_buffer_write_index < current_symbol_size) {
      state = fsm_states::collecting;
      return;
    }

    // Perform carrier frequency offset compensation.
    if (cfo_processor.has_cfo()) {
      ul_host_counters().count_round_trip();
    }
    cfo_processor.process(filling_buffer->get_writer());

    // The symbol is complete. Pass the buffer ownership to the processing chain, so the next symbol is assembled in
    // another buffer while the processing of this one is still ongoing.
    samples_view = baseband_gateway_buffer_ptr_view(std::move(filling_buffer), 0, current_symbol_size);
  }

  // Count the host passes of this completed symbol and record the compensation state for the checks.
  ul_host_counters().count_symbol();
  if (!symbol_assembled) {
    ul_host_counters().count_in_place();
  }
  ul_host_counters().observe(cfo_processor.get_cfo_hz(), cfo_processor.get_nof_scheduled_commands());

  // Process symbol by PRACH processor.
  prach_processor_baseband::symbol_context prach_context = {
      .slot = current_slot, .symbol = current_symbol_index, .sector = sector_id};
  prach_proc->get_baseband().process_symbol(samples_view, prach_context);

  // Process symbol by PUxCH processor.
  lower_phy_rx_symbol_context puxch_context = {
      .slot = current_slot, .sector = sector_id, .nof_symbols = current_symbol_index};
  puxch_proc->get_baseband().process_symbol(samples_view, puxch_context);

  // Detect half-slot boundary.
  if (current_symbol_index == (nof_symbols_per_slot / 2) - 1) {
    // Notify half slot boundary.
    notifier->on_half_slot(lower_phy_timing_context{.slot = slot_point_extended(current_slot), .time_point = {}});
  }

  // Detect full slot boundary.
  if (current_symbol_index == nof_symbols_per_slot - 1) {
    // Notify full slot boundary.
    notifier->on_full_slot(lower_phy_timing_context{.slot = slot_point_extended(current_slot), .time_point = {}});
  }

  // Process next symbol with the remainder samples.
  baseband_gateway_buffer_ptr_view samples2 = samples.slice(nof_samples, nof_input_samples - nof_samples);
  process_symbol_boundary(samples2, timestamp + nof_samples);
}

baseband_cfo_processor& lower_phy_uplink_processor_impl::get_cfo_control()
{
  return cfo_processor;
}

lower_phy_center_freq_controller& lower_phy_uplink_processor_impl::get_carrier_center_frequency_control()
{
  return puxch_proc->get_center_freq_control();
}
