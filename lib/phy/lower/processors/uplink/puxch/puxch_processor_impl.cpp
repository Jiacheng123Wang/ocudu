// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "puxch_processor_impl.h"
#include "ocudu/gateways/baseband/buffer/baseband_gateway_buffer_reader.h"
#include "ocudu/phy/lower/lower_phy_rx_symbol_context.h"
#include "ocudu/phy/support/resource_grid_context.h"
#include "ocudu/phy/support/resource_grid_writer.h"
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>

using namespace ocudu;

namespace {

/// \brief Debug capture of the time-domain samples handed to the DFT (OCUDU_UL_DUMP_TD=<prefix>).
///
/// Writes <prefix>_td.txt (one line per submitted transform: slot, symbol, port, size) and
/// <prefix>_td.bin (the ci16 samples back to back, in the same order), for the first
/// OCUDU_UL_DUMP_TD_SLOTS (default 4) slots that carry a transmission. A resource grid capture
/// (OCUDU_UL_DUMP) is taken after the DFT, so only this one can replay the transform itself - which
/// is what separates the pipelined front end from the serial one.
class td_capture
{
public:
  static bool enabled()
  {
    static const bool on = (std::getenv("OCUDU_UL_DUMP_TD") != nullptr);
    return on;
  }

  static void capture(slot_point slot, unsigned symbol_index, unsigned port, span<const ci16_t> samples)
  {
    if (!enabled()) {
      return;
    }
    static const unsigned max_slots = []() {
      const char* env = std::getenv("OCUDU_UL_DUMP_TD_SLOTS");
      return (env != nullptr) ? static_cast<unsigned>(std::strtoul(env, nullptr, 10)) : 4U;
    }();
    static std::set<unsigned> captured_slots;
    static std::mutex         mutex;

    std::lock_guard lock(mutex);
    if (captured_slots.count(slot.count()) == 0) {
      if (captured_slots.size() >= max_slots) {
        return;
      }
      captured_slots.insert(slot.count());
    }

    const std::string prefix = std::getenv("OCUDU_UL_DUMP_TD");
    if (FILE* f = std::fopen((prefix + "_td.txt").c_str(), "a")) {
      std::fprintf(f, "slot=%u symbol=%u port=%u size=%zu\n", slot.count(), symbol_index, port, samples.size());
      std::fclose(f);
    }
    if (FILE* f = std::fopen((prefix + "_td.bin").c_str(), "ab")) {
      std::fwrite(samples.data(), sizeof(ci16_t), samples.size(), f);
      std::fclose(f);
    }
  }
};

} // namespace

bool puxch_processor_impl::process_symbol(const baseband_gateway_buffer_ptr_view& samples,
                                          const lower_phy_rx_symbol_context&      context)
{
  ocudu_assert(notifier != nullptr, "Notifier has not been connected.");

  // Prevent the processor from stopping while processing the symbol. Skip the symbol if stop was requested.
  auto token = stop_control.get_token();
  if (token.is_stop_requested()) {
    return false;
  }

  // Check if the slot has changed.
  if (context.slot != current_slot) {
    // Update slot.
    current_slot = context.slot;

    // Close the previous slot before opening a new one.
    current_demodulator.release();

    // Exchange an empty request with the current slot with a stored request.
    auto request = requests.exchange({context.slot, shared_resource_grid()});

    // Prepare resource grid context.
    resource_grid_context rg_context = {.slot = request.slot, .sector = context.sector};

    // Select a PUxCH demodulator using the slot index.
    puxch_baseband_demodulator& demodulator = get_demodulator(current_slot);

    // Skip processing if there is no receive request associated with this slot.
    if (!request.resource) {
      return false;
    }

    // If the slot of the request does not match the current slot, then notify a late event.
    if (request.slot != current_slot) {
      notifier->on_puxch_request_late(rg_context);
      return false;
    }

    // Configure the demodulator with a new slot.
    current_demodulator = demodulator.start(request.resource, rg_context);

    if (!current_demodulator) {
      notifier->on_puxch_request_discarded(rg_context, puxch_request_discard_reason::demodulator_busy);
      return false;
    }
  }

  // Skip symbol processing if the current slot is not demodulated.
  if (!current_demodulator) {
    return false;
  }

  // Debug-capture the time-domain samples handed to the DFT, for offline replay.
  if (td_capture::enabled()) {
    const unsigned symbol_index_subframe =
        context.nof_symbols + context.slot.subframe_slot_index() * nof_symbols_per_slot;
    for (unsigned i_port = 0; i_port != samples.get_nof_channels(); ++i_port) {
      td_capture::capture(context.slot, symbol_index_subframe, i_port, samples.get_channel_buffer(i_port));
    }
  }

  // Demodulate the OFDM symbol asynchronously.
  current_demodulator.demodulate_symbol(samples, context);

  // Close the slot after its last OFDM symbol.
  if (context.nof_symbols == nof_symbols_per_slot - 1) {
    current_demodulator.release();
  }

  return true;
}

void puxch_processor_impl::handle_request(const shared_resource_grid& grid, const resource_grid_context& context)
{
  ocudu_assert(notifier != nullptr, "Notifier has not been connected.");

  // Prevent the processor from stopping while handling the request. Ignore the request if stop was requested.
  auto token = stop_control.get_token();
  if (token.is_stop_requested()) {
    return;
  }

  // Swap the new request by the current request in the circular array.
  auto request = requests.exchange({context.slot, grid.copy()});

  // If there was a request at the same request index, notify a late event with the context of the discarded request.
  if (request.resource) {
    resource_grid_context late_context = {.slot = request.slot, .sector = context.sector};
    notifier->on_puxch_request_late(late_context);
  }
}

void puxch_processor_impl::on_demodulation_completion(const shared_resource_grid&        grid,
                                                      const lower_phy_rx_symbol_context& context)
{
  notifier->on_rx_symbol(grid, context, context.is_valid);
}

lower_phy_center_freq_controller& puxch_processor_impl::get_center_freq_control()
{
  return *this;
}

bool puxch_processor_impl::set_carrier_center_frequency(double carrier_center_frequency_Hz)
{
  common_ofdm_demodulator->set_center_frequency(carrier_center_frequency_Hz);
  return true;
}
