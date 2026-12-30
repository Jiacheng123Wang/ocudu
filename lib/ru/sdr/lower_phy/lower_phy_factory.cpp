// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "lower_phy_factory.h"
#include "ocudu/ocudulog/ocudulog.h"

using namespace ocudu;

static std::shared_ptr<lower_phy_factory> create_lower_phy_factory(const lower_phy_configuration& config,
                                                                   task_executor&                 prach_async_executor)
{
  // Deduce frequency range from the subcarrier spacing.
  frequency_range fr = frequency_range::FR1;
  if (config.scs > subcarrier_spacing::kHz60) {
    fr = frequency_range::FR2;
  }

  // Deduce the number of transmit ports from the antenna topology.
  unsigned nof_tx_ports = get_total_nof_ports(config.tx_ant_topology);

  // Create the RX DFT factory. On Apple the Metal fused lane applies to the receive direction; the transmit
  // direction remains on the CPU implementation. This split is what lets the RX OFDM pipeline issue batched
  // device transforms while the TX modulator keeps its CPU DFT.
  report_fatal_error_if_not(!config.dft_processor_type.empty(), "Lower PHY DFT processor type is not set.");

  bool                                   metal_selected = false;
  std::shared_ptr<dft_processor_factory> rx_dft_factory;
  if ((config.dft_processor_type == "metal") || (config.dft_processor_type == "gpu")) {
#if defined(OCUDU_METAL_DFT)
    rx_dft_factory = create_dft_processor_factory_metal();
#endif // OCUDU_METAL_DFT
    if (rx_dft_factory == nullptr) {
      // A Metal request on a build without the Metal DFT falls back to the CPU implementation instead of
      // failing the whole lower PHY. The CLI accepts the backend name on every platform.
      ocudulog::fetch_basic_logger("PHY").warning(
          "Metal DFT requested but unavailable in this build; falling back to the CPU DFT implementation.");
      rx_dft_factory = create_dft_processor_factory();
    } else {
      metal_selected = true;
    }
  } else {
    rx_dft_factory = create_dft_processor_factory(config.dft_processor_type);
  }
  report_fatal_error_if_not(
      rx_dft_factory, "Failed to create lower PHY RX DFT factory of type '{}'.", config.dft_processor_type);

  // The TX (IFFT) side always uses the platform CPU implementation in this phase.
  std::shared_ptr<dft_processor_factory> tx_dft_factory = create_dft_processor_factory();
  report_fatal_error_if_not(tx_dft_factory, "Failed to create lower PHY TX DFT factory.");

  ocudulog::fetch_basic_logger("PHY").info(
      "[lower_phy] DFT backend: rx={} tx=cpu (expert_phy --pusch_dft_type {}; CPU implementation: {})",
      metal_selected ? "metal (GPU)" : "cpu",
      config.dft_processor_type,
      create_dft_processor_factory_backend_name());

  // Create OFDM modulator factory (TX path: CPU DFT).
  ofdm_factory_generic_configuration      tx_ofdm_common_config = {.dft_factory = tx_dft_factory};
  std::shared_ptr<ofdm_modulator_factory> modulator_factory =
      create_ofdm_modulator_factory_generic(tx_ofdm_common_config);
  report_fatal_error_if_not(modulator_factory, "Failed to create OFDM modulator factory.");

  // Wrap the OFDM modulator factory with a pool factory.
  modulator_factory =
      create_ofdm_modulator_pool_factory(std::move(modulator_factory), MAX_NSYMB_PER_SLOT * nof_tx_ports);
  report_fatal_error_if_not(modulator_factory, "Failed to create OFDM modulator pool factory.");

  // Create OFDM demodulator factory (RX path: Metal when selected).
  ofdm_factory_generic_configuration        rx_ofdm_common_config = {.dft_factory = rx_dft_factory};
  std::shared_ptr<ofdm_demodulator_factory> demodulator_factory =
      create_ofdm_demodulator_factory_generic(rx_ofdm_common_config);
  report_fatal_error_if_not(demodulator_factory, "Failed to create OFDM demodulator factory.");

  // The CPU receive path keeps the upstream asynchronous per-port demodulation, whose tasks share the
  // demodulator; wrap it in a concurrent pool. The Metal fused lane owns one pipeline state per concurrent slot
  // and therefore takes the base factory directly (the puxch factory creates one demodulator per slot).
  if (!metal_selected) {
    demodulator_factory =
        create_ofdm_demodulator_pool_factory(std::move(demodulator_factory), MAX_NSYMB_PER_SLOT * config.nof_rx_ports);
    report_fatal_error_if_not(demodulator_factory, "Failed to create OFDM demodulator pool factory.");
  }

  // Create OFDM PRACH demodulator factory.
  std::shared_ptr<ofdm_prach_demodulator_factory> prach_demodulator_factory =
      create_ofdm_prach_demodulator_factory_sw(rx_dft_factory, config.srate, fr);
  report_fatal_error_if_not(prach_demodulator_factory, "Failed to create PRACH demodulator factory.");

  // Create PDxCH processor factory.
  std::shared_ptr<pdxch_processor_factory> pdxch_proc_factory =
      create_pdxch_processor_factory_sw(modulator_factory, config.gain_backoff_dB);
  report_fatal_error_if_not(pdxch_proc_factory, "Failed to create PDxCH processor factory.");

  // Create PRACH processor factory.
  std::shared_ptr<prach_processor_factory> prach_proc_factory =
      create_prach_processor_factory_sw(prach_demodulator_factory,
                                        prach_async_executor,
                                        config.srate,
                                        config.nof_rx_ports,
                                        config.max_nof_prach_concurrent_requests);
  report_fatal_error_if_not(prach_proc_factory, "Failed to create PRACH processor factory.");

  // Create PUxCH processor factory.
  std::shared_ptr<puxch_processor_factory> puxch_proc_factory = create_puxch_processor_factory_sw(demodulator_factory);
  report_fatal_error_if_not(puxch_proc_factory, "Failed to create PUxCH processor factory.");

  // Create Downlink processor factory.
  std::shared_ptr<lower_phy_downlink_processor_factory> downlink_proc_factory =
      create_downlink_processor_factory_sw(pdxch_proc_factory);
  report_fatal_error_if_not(downlink_proc_factory, "Failed to create downlink processor factory.");

  // Create Uplink processor factory.
  std::shared_ptr<lower_phy_uplink_processor_factory> uplink_proc_factory =
      create_uplink_processor_factory_sw(prach_proc_factory, puxch_proc_factory);
  report_fatal_error_if_not(uplink_proc_factory, "Failed to create uplink processor factory.");

  return create_lower_phy_factory_sw(downlink_proc_factory, uplink_proc_factory);
}

std::unique_ptr<lower_phy_sector> ocudu::create_lower_phy_sector(const lower_phy_configuration&       lower_phy_config,
                                                                 const lower_phy_sector_dependencies& sector_deps)
{
  auto sector = std::make_unique<lower_phy_sector>(sector_deps.timing_notifier);

  lower_phy_dependencies dependencies = {.logger                 = sector_deps.logger,
                                         .bb_gateway             = sector_deps.bb_gateway,
                                         .rx_symbol_notifier     = sector_deps.rx_symbol_notifier,
                                         .timing_notifier        = sector->get_timing_notifier(),
                                         .error_notifier         = sector_deps.error_notifier,
                                         .rx_task_executor       = sector_deps.rx_task_executor,
                                         .tx_task_executor       = sector_deps.tx_task_executor,
                                         .dl_task_executor       = sector_deps.dl_task_executor,
                                         .ul_task_executor       = sector_deps.ul_task_executor,
                                         .ul_demod_task_executor = sector_deps.ul_demod_task_executor,
                                         .prach_async_executor   = sector_deps.prach_async_executor};

  // Create lower PHY factory.
  auto lphy_factory = create_lower_phy_factory(lower_phy_config, dependencies.prach_async_executor);
  report_error_if_not(lphy_factory, "Failed to create lower PHY factory.");

  // Create lower PHY.
  auto phy = lphy_factory->create(lower_phy_config, dependencies);
  report_error_if_not(phy, "Unable to create lower PHY.");

  // Move PHY to the sector.
  sector->set_lower_phy(std::move(phy));

  return sector;
}
