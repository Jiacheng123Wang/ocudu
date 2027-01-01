// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#pragma once

#include "ocudu/hal/phy/upper/channel_processors/pusch/hw_accelerator_pusch_dec_factory.h"
#include "ocudu/ocudulog/logger.h"
#include "ocudu/phy/generic_functions/transform_precoding/transform_precoding_factories.h"
#include "ocudu/phy/upper/channel_coding/channel_coding_factories.h"
#include "ocudu/phy/upper/channel_modulation/channel_modulation_factories.h"
#include "ocudu/phy/upper/channel_processors/pusch/pusch_decoder.h"
#include "ocudu/phy/upper/channel_processors/pusch/pusch_demodulator.h"
#include "ocudu/phy/upper/channel_processors/pusch/pusch_processor.h"
#include "ocudu/phy/upper/channel_processors/pusch/ulsch_demultiplex.h"
#include "ocudu/phy/upper/channel_processors/uci/factories.h"
#include "ocudu/phy/upper/equalization/equalization_factories.h"
#include "ocudu/phy/upper/signal_processors/pusch/factories.h"
#include <array>
#include <memory>
#include <string>
#include <utility>

namespace ocudu {

class ulsch_demultiplex_factory;
class task_executor;
/// Optional process-local stock of loaded depth-3 Core ML engines (defined in the PUSCH implementation).
class pusch_depth3_engine_cache;

class pusch_decoder_factory
{
public:
  virtual ~pusch_decoder_factory()                = default;
  virtual std::unique_ptr<pusch_decoder> create() = 0;
};

/// \brief Creates a factory for the empty PUSCH decoder.
///
/// See \ref pusch_decoder_empty_impl for more details on the implementation.
///
/// \param[in] nof_prb     Maximum number of PRB.
/// \param[in] nof_layers  Maximum number of layers.
/// \return An instance of PUSCH decoder factory.
std::shared_ptr<pusch_decoder_factory> create_pusch_decoder_empty_factory(unsigned nof_prb, unsigned nof_layers);

struct pusch_decoder_factory_sw_configuration {
  std::shared_ptr<crc_calculator_factory>      crc_factory;
  std::shared_ptr<ldpc_decoder_factory>        decoder_factory;
  std::shared_ptr<ldpc_rate_dematcher_factory> dematcher_factory;
  std::shared_ptr<ldpc_segmenter_rx_factory>   segmenter_factory;
  unsigned                                     nof_pusch_decoder_threads = 1;
  task_executor*                               executor                  = nullptr;
  unsigned                                     nof_prb;
  unsigned                                     nof_layers;
  /// \brief LDPC decoder implementation type, as configured (e.g. "auto", "neon", "metal").
  ///
  /// Reported by the PUSCH decoder statistics for observability of the selected decoder in the logs.
  std::string ldpc_decoder_type = "generic";
};

std::shared_ptr<pusch_decoder_factory> create_pusch_decoder_factory_sw(pusch_decoder_factory_sw_configuration config);

/// HW-accelerated PUSCH decoder factory configuration parameters.
struct pusch_decoder_factory_hw_configuration {
  std::shared_ptr<ldpc_segmenter_rx_factory>             segmenter_factory;
  std::shared_ptr<crc_calculator_factory>                crc_factory;
  std::shared_ptr<hal::hw_accelerator_pusch_dec_factory> hw_decoder_factory;
  unsigned                                               nof_pusch_decoder_threads = 1;
  task_executor*                                         executor                  = nullptr;
};

std::shared_ptr<pusch_decoder_factory>
create_pusch_decoder_factory_hw(const pusch_decoder_factory_hw_configuration& config);

class pusch_demodulator_factory
{
public:
  virtual ~pusch_demodulator_factory()                = default;
  virtual std::unique_ptr<pusch_demodulator> create() = 0;
};

std::shared_ptr<pusch_demodulator_factory>
create_pusch_demodulator_factory_sw(std::shared_ptr<channel_equalizer_factory>       equalizer_factory,
                                    std::shared_ptr<transform_precoder_factory>      precoder_factory,
                                    std::shared_ptr<demodulation_mapper_factory>     demodulation_factory,
                                    std::shared_ptr<evm_calculator_factory>          evm_calc_factory,
                                    std::shared_ptr<pseudo_random_generator_factory> prg_factory,
                                    unsigned                                         max_nof_prb,
                                    bool                                             enable_post_eq_sinr = false);

class pusch_processor_factory
{
public:
  virtual ~pusch_processor_factory()                              = default;
  virtual std::unique_ptr<pusch_processor>     create()           = 0;
  virtual std::unique_ptr<pusch_pdu_validator> create_validator() = 0;
  virtual std::unique_ptr<pusch_processor>     create(ocudulog::basic_logger& logger);
};

struct pusch_processor_factory_sw_configuration {
  std::shared_ptr<dmrs_pusch_estimator_factory> estimator_factory;
  std::shared_ptr<pusch_demodulator_factory>    demodulator_factory;
  std::shared_ptr<ulsch_demultiplex_factory>    demux_factory;
  std::shared_ptr<pusch_decoder_factory>        decoder_factory;
  std::shared_ptr<uci_decoder_factory>          uci_dec_factory;
  pusch_processor::channel_size                 ch_estimate_dimensions;
  unsigned                                      dec_nof_iterations    = 10;
  bool                                          dec_enable_early_stop = true;
  unsigned                                      max_nof_concurrent_threads;
  channel_state_information::sinr_type csi_sinr_calc_method = channel_state_information::sinr_type::channel_estimator;
  /// \brief Which DEPTH-3 receiver arm to build.
  ///
  /// "classic" (the default) builds the classical chain: the estimator, equalizer and demapper selected by the
  /// per-module backends. "ai" builds the AI arm's head -- STAGE S-1, an identity that forwards to those same
  /// classical units on its own call path, so a run with it is bit-identical to "classic" (see
  /// pusch_depth3_receiver.h). The upper PHY factory resolves this from the expert_phy knob and refuses any
  /// value it cannot honour, so a value reaching here is always one of these two.
  std::string pusch_receiver_backend = "classic";
  /// Compiled model the `ai` depth-3 arm binds (a `.mlmodelc` directory). Empty means the arm cannot compute.
  ///
  /// \note Since the per-modulation slots exist this is the FALLBACK: it serves the modulations no slot claims
  /// and that its own bundle declares. Which modulations a run computes is therefore read from the startup
  /// coverage line, not from the command line -- the fallback is filled by the build's default when the knob is
  /// not given, so a command line that never mentions a model can still compute one modulation.
  std::string pusch_receiver_model_path;
  /// Per-modulation model slots, in the order QPSK, 16QAM, 64QAM, 256QAM. Empty entries are modulations with no
  /// slot: they fall back, and degrade when the fallback does not declare them either.
  std::array<std::string, 4> pusch_receiver_model_slots;
  /// True when \c pusch_receiver_model_path came from the build's default rather than from the command line.
  bool pusch_receiver_model_is_build_default = false;
  /// Which measurements the chain reports: \c classic (the classical estimator's, the default) or \c net (the AI
  /// arm's reporting heads). R6 of the AI receiver workstream; see the expert-phy knob of the same name.
  ///
  /// It reaches the depth-3 arm and nothing else: the arm is the only place where both sources exist on the same
  /// reception, which is also what makes the two comparable. A value other than \c net leaves every published
  /// measurement exactly as it was.
  std::string pusch_reporting_source = "classic";
  /// Seconds after bind during which the depth-3 arm does not compute (see du_low_config.h). 0 disables it.
  unsigned depth3_startup_grace_s = 0;
  /// One engine cache shared by the regular and UCI PUSCH factories when the shared engine is enabled (default; OCUDU_DEPTH3_SHARED_ENGINE=0 opts out).
  /// Empty selects per-arm engines.
  std::shared_ptr<pusch_depth3_engine_cache> depth3_engine_cache;
};

std::shared_ptr<pusch_processor_factory>
create_pusch_processor_factory_sw(pusch_processor_factory_sw_configuration& config);

/// \brief Creates the regular and UCI-only PUSCH processor factories with one shared receiver dependency pool.
///
/// The regular factory owns the receiver dependencies. The UCI factory builds its processors with \p
/// uci_decoder_factory and reuses those dependencies instead of loading a second set of depth-3 arms and models.
///
/// \param[in] config              PUSCH processor configuration for the regular factory.
/// \param[in] uci_decoder_factory Empty PUSCH decoder factory for UCI-only processing.
/// \return The regular factory and the UCI-only factory, in that order.
std::pair<std::shared_ptr<pusch_processor_factory>, std::shared_ptr<pusch_processor_factory>>
create_pusch_processor_factories_sw(pusch_processor_factory_sw_configuration& config,
                                    std::shared_ptr<pusch_decoder_factory>    uci_decoder_factory);

/// \brief Collection of parameters necessary to build a PUSCH processor pool.
///
/// The PUSCH processor pool uses the regular factory for the asynchronous PUSCH decoding. When the regular PUSCH
/// processors are all reserved, it uses the processors created from the UCI only factory.
///
/// The UCI factory processors are executed synchronously and perform the exact same tasks as a regular PUSCH processor
/// except the shared channel decoding is skipped.
struct pusch_processor_pool_factory_config {
  /// PUSCH processor factory for regular processing.
  std::shared_ptr<pusch_processor_factory> factory;
  /// PUSCH processor factory for UCI only.
  std::shared_ptr<pusch_processor_factory> uci_factory;
  /// \brief Number of regular PUSCH processors.
  ///
  /// This is the maximum number of PUSCH processors that can be in the process of decoding shared channel. The number
  /// of regular processors is independent from the number of threads.
  unsigned nof_regular_processors;
  /// \brief Number of UCI PUSCH processors.
  ///
  /// This is the number of PUSCH processors that process only UCI in case all the regular PUSCH processors are
  /// reserved. The number of UCI processors must be equal to the number of threads that will use the PUSCH processor
  /// pool.
  unsigned nof_uci_processors;
};

/// Creates a PUSCH processor pool.
std::shared_ptr<pusch_processor_factory> create_pusch_processor_pool(pusch_processor_pool_factory_config& config);

class ulsch_demultiplex_factory
{
public:
  virtual ~ulsch_demultiplex_factory()                = default;
  virtual std::unique_ptr<ulsch_demultiplex> create() = 0;
};

std::shared_ptr<ulsch_demultiplex_factory> create_ulsch_demultiplex_factory_sw();

} // namespace ocudu
