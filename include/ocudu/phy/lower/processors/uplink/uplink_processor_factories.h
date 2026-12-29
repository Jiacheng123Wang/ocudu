// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#pragma once

#include "ocudu/phy/lower/modulation/modulation_factories.h"
#include "ocudu/phy/lower/processors/uplink/prach/prach_processor_factories.h"
#include "ocudu/phy/lower/processors/uplink/puxch/puxch_processor_factories.h"
#include "ocudu/phy/lower/processors/uplink/uplink_processor.h"
#include "ocudu/phy/lower/sampling_rate.h"
#include <memory>

namespace ocudu {

/// Describes a sector configuration.
struct uplink_processor_configuration {
  /// Sector identifier.
  unsigned sector_id;
  /// Subcarrier spacing.
  subcarrier_spacing scs;
  /// Cyclic prefix configuration.
  cyclic_prefix cp;
  /// Baseband sampling rate.
  sampling_rate rate;
  /// Bandwidth in PRB.
  unsigned bandwidth_prb;
  /// Center frequency in Hz.
  double center_frequency_Hz;
  /// Number of receive ports.
  unsigned nof_rx_ports;
  /// Write the demodulated symbols into the resource grid from the device (see
  /// ofdm_demodulator_configuration::device_grid_write).
  bool device_grid_write;
  /// The grid is consumed on the device (see ofdm_demodulator_configuration::grid_consumed_on_device).
  bool grid_consumed_on_device = false;
  /// Measure the baseband metrics (average power, peak power, clipping) of every symbol. False when
  /// nothing consumes them (see lower_phy_configuration::are_metrics_enabled). Defaults to true so a
  /// caller that does not set it keeps the historical behaviour.
  bool metrics_enabled = true;
};

/// Lower physical layer uplink processor - Factory interface.
class lower_phy_uplink_processor_factory
{
public:
  /// Default destructor.
  virtual ~lower_phy_uplink_processor_factory() = default;

  /// Creates a lower PHY uplink processor.
  virtual std::unique_ptr<lower_phy_uplink_processor> create(const uplink_processor_configuration& config,
                                                             task_executor& demodulation_executor) = 0;
};

/// Creates a software based uplink processor factory.
std::shared_ptr<lower_phy_uplink_processor_factory>
create_uplink_processor_factory_sw(std::shared_ptr<prach_processor_factory> prach_proc_factory,
                                   std::shared_ptr<puxch_processor_factory> puxch_proc_factory);

} // namespace ocudu
