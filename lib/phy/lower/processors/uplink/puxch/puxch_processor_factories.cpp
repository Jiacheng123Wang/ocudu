// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "ocudu/phy/lower/processors/uplink/puxch/puxch_processor_factories.h"
#include "puxch_processor_impl.h"

using namespace ocudu;

namespace {

class puxch_processor_factory_sw : public puxch_processor_factory
{
public:
  explicit puxch_processor_factory_sw(std::shared_ptr<ofdm_demodulator_factory> ofdm_factory_) :
    ofdm_factory(std::move(ofdm_factory_))
  {
    ocudu_assert(ofdm_factory, "Invalid demodulator factory.");
  }

  std::unique_ptr<puxch_processor> create(const puxch_processor_configuration& config,
                                          task_executor&                       demodulation_executor) override
  {
    // Calculate the DFT window offset in samples.
    unsigned nof_samples_window_offset =
        static_cast<unsigned>(static_cast<float>(config.cp.get_length(1, config.scs).to_samples(config.srate.to_Hz())) *
                              config.dft_window_offset);

    static constexpr unsigned nof_subcarriers_rb = 12;

    // Prepare OFDM demodulator configuration.
    ofdm_demodulator_configuration demodulator_config = {
        .numerology                = to_numerology_value(config.scs),
        .bw_rb                     = config.bandwidth_rb,
        .dft_size                  = config.srate.get_dft_size(config.scs),
        .cp                        = config.cp,
        .nof_samples_window_offset = nof_samples_window_offset,
        // Scale the DFT results to normalize the DFT output power.
        .scale          = 1.0F / static_cast<float>(std::sqrt(config.bandwidth_rb * nof_subcarriers_rb)),
        .center_freq_Hz = config.center_freq_Hz,
        .device_grid_write          = config.device_grid_write,
        .grid_consumed_on_device    = config.grid_consumed_on_device};

    // Prepare PUxCH processor configuration.
    puxch_processor_impl::configuration proc_config = {
        .cp = config.cp, .nof_rx_ports = config.nof_rx_ports, .dft_size = demodulator_config.dft_size};

    // A pipelined demodulator (the Metal fused lane) keeps per-slot pipeline state, so each concurrent slot
    // needs its own instance. A non-pipelined demodulator (the CPU path) is shared by all slots and drives the
    // upstream async demodulation tasks.
    std::vector<std::unique_ptr<ofdm_symbol_demodulator>> demodulators;
    demodulators.emplace_back(ofdm_factory->create_ofdm_symbol_demodulator(demodulator_config));
    ocudu_assert(demodulators.front(), "Failed to create the OFDM demodulator.");

    if (demodulators.front()->get_pipeline_depth() > 1) {
      for (unsigned i_demodulator = 1; i_demodulator != puxch_processor::max_nof_concurrent_slots; ++i_demodulator) {
        demodulators.emplace_back(ofdm_factory->create_ofdm_symbol_demodulator(demodulator_config));
        ocudu_assert(demodulators.back(), "Failed to create the OFDM demodulator.");
      }
    }

    return std::make_unique<puxch_processor_impl>(std::move(demodulators), demodulation_executor, proc_config);
  }

private:
  std::shared_ptr<ofdm_demodulator_factory> ofdm_factory;
};

} // namespace

std::shared_ptr<puxch_processor_factory>
ocudu::create_puxch_processor_factory_sw(std::shared_ptr<ofdm_demodulator_factory> ofdm_demod_factory)
{
  return std::make_shared<puxch_processor_factory_sw>(std::move(ofdm_demod_factory));
}
