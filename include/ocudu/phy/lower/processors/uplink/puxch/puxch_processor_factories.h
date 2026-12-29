// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#pragma once

#include "ocudu/phy/lower/modulation/modulation_factories.h"
#include "ocudu/phy/lower/processors/uplink/puxch/puxch_processor.h"
#include "ocudu/phy/lower/sampling_rate.h"
#include <memory>

namespace ocudu {

class task_executor;

/// Collects the necessary parameters to create a PUxCH processor.
struct puxch_processor_configuration {
  /// Cyclic prefix.
  cyclic_prefix cp;
  /// Subcarrier spacing.
  subcarrier_spacing scs;
  /// Sampling rate.
  sampling_rate srate;
  /// Sector bandwidth as a number of resource blocks.
  unsigned bandwidth_rb;
  /// Offset of the DFT window as a fraction of the cyclic prefix [0, 1).
  float dft_window_offset;
  /// Uplink center frequency in Hz.
  double center_freq_Hz;
  /// Number of receive ports.
  unsigned nof_rx_ports;
  /// Write the demodulated symbols into the resource grid from the device (see
  /// ofdm_demodulator_configuration::device_grid_write).
  bool device_grid_write = false;
  /// The grid is consumed on the device (see ofdm_demodulator_configuration::grid_consumed_on_device).
  bool grid_consumed_on_device = false;
};

/// Lower physical layer PUxCH processor - Factory interface.
class puxch_processor_factory
{
public:
  /// Default destructor.
  virtual ~puxch_processor_factory() = default;

  /// Creates a lower PHY PUxCH processor.
  virtual std::unique_ptr<puxch_processor> create(const puxch_processor_configuration& config,
                                                  task_executor&                       demodulation_executor) = 0;
};

/// \brief Creates a software based PUxCH processor factory.
///
/// \param ofdm_demod_factory OFDM demodulator factory.
/// \return A PUxCH processor factory.
std::shared_ptr<puxch_processor_factory>
create_puxch_processor_factory_sw(std::shared_ptr<ofdm_demodulator_factory> ofdm_demod_factory);

} // namespace ocudu
