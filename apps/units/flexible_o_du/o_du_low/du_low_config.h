// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#pragma once

#include "apps/helpers/metrics/metrics_config.h"
#include "ocudu/ocudulog/logger.h"
#include <array>
#include <optional>
#include <string>

namespace ocudu {

/// Expert upper physical layer configuration.
struct du_low_unit_expert_upper_phy_config {
  /// \brief Uplink PHY pipeline mode: how the uplink receive chain is orchestrated.
  ///
  /// Use one of these options:
  /// - \c auto: derive the mode from the module backend knobs below (default). A command line without
  ///   \c --phy_pipeline therefore keeps behaving exactly as it did before the mode existed: the module knobs are
  ///   honored, and any offload module selects the module-level offload mode, or
  /// - \c cpu: the whole uplink receive chain runs on the CPU. A module knob that asks for an offload backend is
  ///   rejected as a configuration conflict (never silently ignored), or
  /// - \c cpu_gpu: module-level offload, each module follows its own backend knob (every module boundary keeps its own
  ///   host <-> device crossing), or
  /// - \c gpu: fused IQ -> LLR GPU pipeline: the chain runs inside a single device-side lane with only two host <->
  ///   device *data* crossings (the IQ upload and the LLR download). The lane takes over the channel estimator, the
  ///   equalizer and the demapper, whose knobs must be left at \c auto (the metal values are the lane's flavors).
  ///   The DFT and the LDPC decoder are NOT part of the lane: the DFT defaults to the CPU one in this mode (the grid
  ///   is written by the host unless `--pusch_dft_type metal` asks otherwise) and the decoder keeps its own knob,
  ///   defaulting to the CPU implementation.
  /// - \c npu: the whole PHY on the CPU/DSP (DFT, channel estimator, equalizer/demapper, LDPC) with only the learned
  ///   depth-3 unit on the ANE. It implies the AI receiver and the PURE fallback (no classical estimator, no
  ///   hand-over); an explicit `classic` receiver or `OCUDU_DEPTH3_FALLBACK` still wins over the implication.
  std::string phy_pipeline = "auto";
  /// \brief Keep the uplink resource grid on the device: the OFDM demodulation writes it from the GPU and the CPU reads
  /// the same memory (see lower_phy_configuration::device_resource_grid).
  ///
  /// Use one of these options:
  /// - \c auto: follow the uplink PHY pipeline mode (default: on for the fused lane, off otherwise), or
  /// - \c on: the DFT engine writes the grid (needs a device-addressable grid and a DFT engine able to write it; the
  ///   demodulator warns and falls back to the host write when either is missing), or
  /// - \c off: the host post-processes the transform output and writes the grid, as it always did.
  ///
  /// \note This is the A/B control of the device grid: with \c auto the module-level offload path keeps writing the
  /// grid from the host, so its measurements stay comparable with the runs recorded before the capability existed.
  std::string device_resource_grid = "auto";
  /// \brief Which receiver computes the PUSCH depth-3 unit (channel estimation + equalization + demapping).
  ///
  /// Use one of these options:
  /// - \c auto: bit-for-bit the classic receiver of the effective pipeline mode (default), or
  /// - \c classic: the same, said explicitly, or
  /// - \c ai: the learned depth-3 receiver of the LLR AI detection workflow.
  ///
  /// WHY IT IS ONE KNOB AND NOT THREE. Depth 3 is one unit, not three modules: a knob that replaced only the
  /// estimator would leave the classical equalizer consuming an estimated channel (that is depth 2, the workflow's
  /// ablation arm), and it would have to edit mode=gpu's rule that refuses a CPU estimator backend outright. The
  /// three backends therefore move together, and the grid's writer stays a separate knob (\c --pusch_dft_type), so
  /// an A/B against the fused lane changes exactly one thing.
  ///
  /// \note Only meaningful with \c --phy_pipeline gpu (the fused lane): the AI receiver runs on the device, so
  ///       \c cpu rejects it and \c cpu_gpu cannot express "three modules at once". Both are REFUSED by the
  ///       resolver with an error rather than silently overridden.
  /// \note BOUND SINCE 2026-10-16. Stage 1 (2026-10-08) accepted and reported the value while resolving it to the
  ///       classic receiver, so that selecting it changed nothing measurable; the capability
  ///       (\c OCUDU_DEPTH3_AI_AVAILABLE - the Metal receive stack the network runs on) is now on, and a
  ///       \c gpu + \c ai run really binds the model. What the capability cannot promise is that a MODEL loaded:
  ///       an \c ai run with no model, or with one that failed to bind, prints that its output is the CLASSICAL
  ///       result, and such a run must never be read as an AI result.
  std::string pusch_receiver_backend = "auto";
  /// Compiled model (`.mlmodelc` directory) the `ai` receiver binds. Empty means the AI arm cannot run and the
  /// run says so; ignored for `classic`/`auto`.
  ///
  /// \note This is the FALLBACK: it serves the modulations no per-modulation slot claims and that its own bundle
  /// declares. Empty means the build's default model is used, which the startup log names.
  std::string pusch_receiver_model;
  /// Per-modulation model slots, in the order QPSK, 16QAM, 64QAM, 256QAM. A slot wins over the fallback for its
  /// own modulation; a slot whose bundle declares a different modulation is refused when the arm binds it.
  std::array<std::string, 4> pusch_receiver_model_slots;
  /// \brief Which measurements the chain reports: `classic` (the classical estimator's, the default) or `net`
  /// (the AI arm's reporting heads).
  ///
  /// R6 of the AI receiver workstream. The chain reports post-equalisation SINR, RSRP and EPRE to the scheduler,
  /// and the AI arm computes heads for all three: switching is what makes the estimator removable rather than
  /// merely bypassed for the soft bits. It is a SEPARATE knob from the receiver backend on purpose, because the
  /// two carry different risk: `net` publishes numbers the scheduler acts on, and a measurement source is only
  /// worth switching once it has been measured against known truth (`design` sections 17.2, 19.114, 19.115).
  ///
  /// \note \c net needs the `ai` receiver: with no arm computing, there are no heads to report, and the value
  ///       would be carried without being honoured. The validator refuses that combination.
  /// \note A model whose reporting heads were trained over a narrower SNR range than the cell operates in must
  ///       not have its measurements published there; the arm declines those receptions, counts them, and says so
  ///       (the domain guard, `design` section 19.115).
  std::string pusch_reporting_source = "classic";
  /// Seconds after bind during which the depth-3 arm does NOT compute: every reception degrades to the classical
  /// chain. It exists because attach is a tight request/response exchange over SRB1 and the arm's occupancy of the
  /// lane competes with it (measured 2026-10-18: the failing leg retransmitted the 15-byte SRB1 packet 2841 times
  /// with PUCCH format-1 detected in 15.7% of the attach window, against 45.9% in a classical leg). 0 disables it.
  unsigned depth3_startup_grace_s = 0;
  /// \brief Sets the maximum allowed downlink processing delay in slots.
  ///
  /// Higher values increase the downlink processing pipeline length, which improves performance and stability for
  /// demanding cell configurations, such as using large bandwidths or higher order MIMO. Higher values also increase
  /// the round trip latency of the radio link.
  unsigned max_processing_delay_slots = 5U;
  /// Uplink processing pipeline depth in radio frames. 6 frames is 60 ms at 30 kHz.
  unsigned ul_pipeline_depth_frames = 6U;
  /// Maximum permitted uplink pipeline depth in radio frames.
  static constexpr unsigned max_ul_pipeline_depth_frames = 32U;
  /// \brief Correction factor for the PRACH detection threshold.
  ///
  /// Scales the default PRACH detection threshold for the current configuration by the given value. For instance,
  /// setting prach_th_correction_factor to 0.8 implies that the detector will use a threshold value that is 80% of
  /// the default value for the given PRACH configuration: as a result, both the detection probability and the false
  /// alarm probability will increase.
  float prach_th_correction_factor = 1.0F;
  /// Number of PUSCH LDPC decoder iterations.
  unsigned pusch_decoder_max_iterations = 6;
  /// Set to true to enable the PUSCH LDPC decoder early stop.
  bool pusch_decoder_early_stop = true;
  /// Set to true for forcing the LDPC decoder to decode even if the number of soft bits is insufficient.
  bool pusch_decoder_force_decoding = false;
  /// \brief Selects a PUSCH SINR calculation method.
  ///
  /// Available methods:
  /// -\c channel_estimator: SINR is calculated by the channel estimator using the DM-RS.
  /// -\c post_equalization: SINR is calculated using the post-equalization noise variances of the equalized RE.
  /// -\c evm: SINR is obtained from the EVM of the PUSCH symbols.
  std::string pusch_sinr_calc_method = "post_equalization";
  /// \brief PUSCH LDPC decoder type.
  ///
  /// Use one of these options:
  /// - \c auto: selects the fastest available CPU implementation (default), or
  /// - \c generic: for using the unoptimized generic implementation, or
  /// - \c neon: for using the NEON implementation, or
  /// - \c metal: for using the Apple GPU implementation with the layered normalized min-sum
  ///   algorithm (only available on builds with ENABLE_METAL_LDPC).
  /// - \c metal_flooding: as \c metal, with the flooding schedule (2 dispatches per round).
  /// - \c metal_persistent: as \c metal, with the whole (iteration, layer) loop as one
  ///   resident GPU dispatch (persistent threadgroups + in-kernel grid barriers).
  /// - \c metal_async: asynchronous residual (delta) belief propagation - a barrier-free
  ///   persistent grid injecting per-edge deltas into a fixed-point atomic posterior pool.
  std::string ldpc_decoder_type = "auto";
  /// \brief Offset min-sum parameter (beta) override for the Metal NMS decoders
  /// (-1 = unset: the decoder's tuned default applies, currently 0.5).
  float ldpc_decoder_offset = -1.0F;
  /// \brief PUSCH channel estimator frequency-domain smoothing strategy.
  ///
  /// Use one of these options:
  /// - \c filter: applies a low pass filter to the channel estimates, or
  /// - \c mean: averages the channel estimates, or
  /// - \c none: it does not apply any smoothing strategy.
  std::string pusch_channel_estimator_fd_strategy = "filter";
  /// \brief PUSCH channel estimator time-domain interpolation strategy.
  ///
  /// Use one of these options:
  /// - \c average: averages the DM-RS in time domain, or
  /// - \c interpolate: performs linear interpolation between the OFDM symbols containing DM-RS.
  ///
  /// The \c average strategy is more robust against noise and interference while \c interpolate is more robust for
  /// fast fading channels.
  std::string pusch_channel_estimator_td_strategy = "interpolate";
  /// PUSCH channel estimator CFO compensation.
  bool pusch_channel_estimator_cfo_compensation = false;
  /// \brief PUSCH channel estimator algorithm.
  ///
  /// Use one of these options:
  /// - \c auto: follow the uplink PHY pipeline mode (default; the classical CPU estimator with the fd/td strategies
  ///   above, or the Metal MMSE estimator in the fused lane), or
  /// - \c cpu: classical LS + FD smoothing + TD strategy (all platforms), or
  /// - \c metal_mmse: 2D time-frequency block MMSE, Metal-accelerated (Apple Silicon only;
  ///   the MMSE estimator ignores the fd/td strategies above), or
  /// - \c metal_nn_mmse: same MMSE math on the GPU hardware matrix unit
  ///   (simdgroup_matrix 8x8; A/B twin of metal_mmse, Apple Silicon only), or
  /// - \c helena: Core ML model inference (Apple Silicon only).
  std::string pusch_channel_estimator_algo = "auto";
  /// \brief MMSE estimator: fixed RMS delay spread (in microseconds) - v1 constant.
  float pusch_channel_estimator_mmse_tau_rms_us = 0.37F;
  /// \brief MMSE estimator: fixed maximum Doppler shift (in hertz) - v1 constant.
  float pusch_channel_estimator_mmse_fd_hz = 0.0F;
  /// \brief MMSE estimator: time-frequency block size (in PRBs, 1..3).
  unsigned pusch_channel_estimator_mmse_block_prb = 3;
  /// Compiled Core ML model path for the HELENA channel estimator (empty = baked-in default).
  std::string pusch_channel_estimator_helena_model_path;
  /// 52-PRB HELENA model (empty = baked-in default).
  std::string pusch_channel_estimator_helena_model_path_52;
  /// 106-PRB HELENA model - the 20 MHz cell full-bandwidth allocation (empty = baked-in default).
  std::string pusch_channel_estimator_helena_model_path_106;
  /// \brief PUSCH channel equalizer algorithm.
  ///
  /// Use one of these options:
  /// - \c zf: use zero-forcing algorithm, or
  /// - \c mmse: use minimum mean square error algorithm.
  std::string pusch_channel_equalizer_algorithm = "mmse";
  /// \brief PUSCH channel equalizer implementation backend.
  ///
  /// Use one of these options:
  /// - \c auto: follow the uplink PHY pipeline mode (default; the CPU implementation outside the fused lane), or
  /// - \c cpu: the CPU generic implementation, or
  /// - \c metal: the Metal GPU implementation (Apple Silicon only; 2..4 Tx layers x 2/4/8 Rx
  ///   ports, with a transparent per-topology fallback to the CPU implementation, e.g. for
  ///   single-layer cells).
  std::string pusch_channel_equalizer_backend = "auto";
  /// \brief DFT (FFT) processor implementation of the lower PHY uplink receive path.
  ///
  /// Use one of these options:
  /// - \c auto: follow the uplink PHY pipeline mode (default; the CPU implementation outside the fused lane), or
  /// - \c cpu: the default CPU implementation (FFTZ when available, the generic DFT otherwise), or
  /// - \c metal: the Metal GPU implementation (Apple Silicon only; power-of-two and 2^k*3^m sizes up
  ///   to the kernel maximum, with a transparent per-configuration fallback for the rest, e.g. the
  ///   PRACH FFT sizes).
  ///
  /// \note As the name says, the knob is PUSCH (uplink) only: it routes the OFDM demodulator and the
  /// PRACH demodulator; the downlink transmit path (the OFDM modulator behind PDSCH/PDCCH/SSB)
  /// always keeps the CPU implementation.
  std::string pusch_dft_type = "auto";
  /// Enable DOA features.
  bool doa_enabled = false;
  /// Distance between antenna elements, normalized with respect to the wavelength. Only meaningful if \ref doa_enabled
  /// is set to true.
  float doa_antenna_distance_over_wavelength = 0.5F;
  /// Cross-polarization flag: set to true if the array elements consist of two collocated antennas with orthogonal
  /// polarizations. Only meaningful if \ref doa_enabled is set to true.
  bool doa_cross_polarized = false;
  /// \brief Request headroom size in slots.
  ///
  /// The request headroom size is the number of delayed slots that the upper physical layer will accept, ie, if the
  /// current slot is M, the upper phy will consider the slot M - nof_slots_request_headroom as valid and process it.
  unsigned nof_slots_request_headroom = 0U;
  /// \brief Allows resource grid requests on empty uplink slots.
  ///
  /// An uplink slot is considered empty when it does not contain PUCCH/PUSCH/SRS PDUs.
  bool allow_request_on_empty_uplink_slot = false;
  /// Enables the PHY tap plugin if present.
  bool enable_phy_tap = false;
  /// PHY tap plugin arguments.
  std::string phy_tap_arguments;
  /// \brief FFT implementation type used by the physical layer.
  ///
  /// Selects an FFT from a list of supported implementations. If set to auto, the physical layer selects the FFT type
  /// from the available options based on a predetermined order. It applies to the upper physical layer and to the
  /// lower physical layer of the SDR radio unit, if selected.
  ///
  /// Use one of these options:
  /// - \c auto: The fastest implementation, based on a pre-determined order.
  /// - \c hwy: Google Highway, with the best architecture that the CPU supports;
  /// - \c hwy:<arch>: Google Highway, with the given architecture;
  /// - \c fftw: FFTW, with a profile based on the build type and options;
  /// - \c fftw_fast: FFTW, with an optimal profile that takes longer to load;
  /// - \c fftw_slow: FFTW, with a suboptimal profile that loads faster;
  /// - \c fftz: AOCL-FFTZ; or
  /// - \c generic: generic DFT, it does not support all DFT sizes.
  /// \warning An error is thrown if the chosen FFT type does not exist, or if the implementation is not available.
  std::string dft_processor_type = "auto";
};

/// DU low receive symbols print trigger configuration.
struct du_low_unit_rx_symbol_trigger_config {
  /// \brief PRACH buffer print trigger: RSSI threshold in decibels.
  ///
  /// Saves the PRACH buffer in the file when the RSSI is above the selected threshold. Set to infinity for not saving
  /// any PRACH buffer.
  float prach_threshold_rssi_dB = std::numeric_limits<float>::infinity();
  /// \brief UL resource grid print trigger: save the uplink grid when PUSCH message is not decoded successfully.
  ///
  /// Set to true for saving the uplink resource grid when a CRC check fails.
  bool pusch_on_ko = false;
  /// \brief UL resource grid print trigger: save the uplink grid when the measured SINR in a PUSCH message is below
  /// the threshold.
  ///
  /// Saves the uplink resource grid in the file when a PUSCH SINR for a slot is below the given threshold. Set to
  /// minus infinity for disabling this trigger.
  float pusch_threshold_sinr_dB = -std::numeric_limits<float>::infinity();
  /// \brief UL resource grid print trigger: save the uplink grid when the number of decoder iterations is above the
  /// threshold.
  ///
  /// Saves the uplink resource grid in the file when a PUSCH transmission in a slot required more decoder iterations
  /// than the given threshold. Set to infinity for disabling this trigger.
  float pusch_threshold_iter = std::numeric_limits<float>::infinity();
  /// \brief UL resource grid print trigger: save the uplink grid when a PUCCH message is not received successfully.
  ///
  /// Set to true for saving the uplink resource grid when the UCI of a PUCCH transmission carrying HARQ-ACK or CSI
  /// bits is invalid, that is, when the CRC check fails (Formats 2, 3 and 4) or when no transmission is detected
  /// (Formats 0 and 1). Occasions carrying only SR are ignored.
  bool pucch_on_ko = false;
  /// \brief UL resource grid print trigger: save the uplink grid when the measured SINR in a PUCCH message is below
  /// the threshold.
  ///
  /// Saves the uplink resource grid in the file when a PUCCH transmission is received successfully and its SINR is
  /// below the given threshold. Set to minus infinity for disabling this trigger.
  float pucch_threshold_sinr_dB = -std::numeric_limits<float>::infinity();
  /// \brief UL resource grid print trigger: save the uplink grid when the measured RSRP in an SRS message is above the
  /// threshold.
  ///
  /// Saves the uplink resource grid in the file when the slot contains SRS and the measured SRS RSRP is above the given
  /// threshold. Set to infinity for disabling this trigger.
  float srs_threshold_rsrp_dB = std::numeric_limits<float>::infinity();
};

/// DU low receive symbols printer configuration.
struct du_low_unit_rx_symbols_printer_config {
  /// Set to a valid file path to print the received symbols.
  std::string filename;
  /// Set to a valid Rx port number or empty for all ports.
  std::optional<unsigned> port = 0;
  /// Print triggers.
  du_low_unit_rx_symbol_trigger_config triggers;
};

/// DU low logging functionalities.
struct du_low_unit_logger_config {
  /// Upper physical layer log level.
  ocudulog::basic_levels phy_level = ocudulog::basic_levels::warning;
  /// Hardware Abstraction Layer log level.
  ocudulog::basic_levels hal_level = ocudulog::basic_levels::warning;
  /// Set to true to log broadcasting messages and all PRACH opportunities.
  bool broadcast_enabled = false;
  /// Maximum number of bytes to write when dumping hex arrays.
  int hex_max_size = 0;
  /// Physical layer receive symbol printer configuration.
  du_low_unit_rx_symbols_printer_config phy_rx_symbol_printer;
};

/// DU low tracing functionalities.
struct du_low_unit_tracer_config {
  /// \brief Whether to enable tracing of the physical layer executors.
  bool executor_tracing_enable = false;
};

/// Expert threads configuration of the gNB app.
struct du_low_unit_expert_threads_config {
  /// Codeblock batch length for ensuring synchronous processing within the flexible PDSCH processor implementation.
  static constexpr unsigned synchronous_cb_batch_length = std::numeric_limits<unsigned>::max();
  /// Codeblock default batch length.
  static constexpr unsigned default_cb_batch_length = 4;
  /// Concurrency value that indicates no limitation on the number of threads.
  static constexpr unsigned concurrency_unlimited = 0;
  /// Concurrency value that indicates the number of threads must be automatically derived.
  static constexpr unsigned concurrency_auto = std::numeric_limits<unsigned>::max();

  /// \brief PDSCH processor type.
  ///
  /// Use of one of these options:
  /// - \c auto: selects \c flexible implementation, or
  /// - \c generic: for using unoptimized PDSCH processing, or
  /// - \c flexible: for using a memory optimized processor if the number of codeblocks is smaller than \c
  /// pdsch_cb_batch_length, or a performance-optimized implementation that processes code blocks in parallel otherwise.
  std::string pdsch_processor_type = "auto";
  /// \brief PDSCH codeblock-batch length per thread (flexible PDSCH processor only).
  ///
  /// Set it to \c pdsch_cb_batch_length_sync for guaranteeing synchronous processing with the most memory-optimized
  /// processor.
  unsigned pdsch_cb_batch_length = default_cb_batch_length;
  /// \brief Maximum concurrency level for PUCCH.
  ///
  /// Maximum number of threads that can concurrently process Physical Uplink Control Channel (PUCCH). Set to
  /// \c concurrency_unlimited for no limitation.
  unsigned max_pucch_concurrency = concurrency_unlimited;
  /// \brief Maximum joint concurrency level for PUSCH and SRS.
  ///
  /// Maximum number of threads that can concurrently process Physical Uplink Shared Channel (PUSCH) and Sounding
  /// Reference Signals (SRS). Set to \c concurrency_unlimited for no limitation, or to \c concurrency_auto to derive it
  /// from the cell bandwidth, number of cells and maximum number of layers.
  ///
  /// The \c concurrency_auto value does not depend on the number of main pool threads. If the resulting limit is lower
  /// than the number of main pool threads, PUSCH and SRS processing does not use all of them.
  unsigned max_pusch_and_srs_concurrency = concurrency_auto;
  /// \brief Maximum concurrency level for PDSCH processing.
  ///
  /// Maximum number of threads that can concurrently process Physical Downlink Shared Channel (PDSCH). Set to zero for
  /// no limitation.
  ///
  /// This parameter is necessary when hardware acceleration is used to limit the number of threads accessing the
  /// physical resources.
  unsigned max_pdsch_concurrency = concurrency_unlimited;
};

/// Expert configuration of the gNB app.
struct du_low_unit_expert_execution_config {
  /// Expert thread configuration of the gNB app.
  du_low_unit_expert_threads_config threads;
};

/// Hardware-accelerated PDSCH encoder configuration of the DU low.
struct hwacc_pdsch_appconfig {
  /// \brief Number of hardware-accelerated PDSCH encoding functions.
  unsigned nof_hwacc;
  /// \brief Operation mode of the PDSCH encoder (CB = true, TB = false [default]).
  bool cb_mode = false;
  /// \brief Maximum supported buffer size in bytes (CB mode will be forced for larger TBs). Only used in TB mode to
  /// size the mbufs.
  ///
  /// Set to the maximum supported size by default.
  std::optional<unsigned> max_buffer_size;
  /// \brief Type of hardware queue usage (dedicated = true [default], shared = false). In case of a shared usage, the
  /// accelerated function needs to reserve a hardware-queue for each operation.
  bool dedicated_queue = true;
};

/// Hardware-accelerated PUSCH decoder configuration of the DU low.
struct hwacc_pusch_appconfig {
  /// \brief Number of hardware-accelerated PUSCH decoding functions.
  unsigned nof_hwacc;
  /// \brief Size of the HARQ context repository.
  ///
  /// Set to the maximum number of CBs supported by the gNB config by default.
  std::optional<unsigned> harq_context_size;
  /// \brief Force using the host memory to implement the HARQ buffer (disabled by default).
  bool force_local_harq = false;
  /// \brief Type of hardware queue usage (dedicated = true [default], shared = false). In case of a shared usage, the
  /// accelerated function needs to reserve a hardware-queue for each operation.
  bool dedicated_queue = true;
};

/// BBDEV configuration of the DU low.
struct bbdev_appconfig {
  /// \brief Type of BBDEV hardware-accelerator.
  std::string hwacc_type;
  /// \brief ID of the BBDEV-based hardware-accelerator.
  unsigned id;
  /// \brief Structure providing the configuration of hardware-accelerated PDSCH encoding functions.
  std::optional<hwacc_pdsch_appconfig> pdsch_enc;
  /// \brief Structure providing the configuration of hardware-accelerated PUSCH decoding functions.
  std::optional<hwacc_pusch_appconfig> pusch_dec;
  /// \brief Size (in bytes) of each DPDK memory buffer (mbuf) used to exchange unencoded and unrate-matched messages
  /// with the accelerator.
  ///
  /// Set to the maximum supported size by default.
  std::optional<unsigned> msg_mbuf_size;
  /// \brief Size (in bytes) of each DPDK memory buffer (mbuf) used to exchange encoded and rate-matched messages with
  /// the accelerator.
  ///
  /// Set to the maximum supported size by default.
  std::optional<unsigned> rm_mbuf_size;
  /// \brief Number of DPDK memory buffers (mbufs) in each memory pool.
  ///
  /// Set to the maximum number of CBs supported by the gNB config by default.
  std::optional<unsigned> nof_mbuf;
};

/// HAL configuration of the DU low.
struct du_low_unit_hal_config {
  /// BBDEV-based hardware-accelerator arguments.
  std::optional<bbdev_appconfig> bbdev_hwacc;
};

/// CUDA configuration of the DU low.
struct du_low_unit_cuda_config {
  /// \brief PRACH detection acceleration mode.
  ///
  /// Use one of these options:
  /// - \c auto: offload the detection to an NVIDIA GPU when the build and the host provide one, or
  /// - \c enabled: offload the detection and refuse to start when no GPU is available, or
  /// - \c disabled: detect on the CPU side.
  std::string prach_acceleration_mode = "auto";
};

/// Metrics configuration of the DU low.
struct du_low_unit_metrics_config {
  app_helpers::metrics_config common_metrics_cfg;
  bool                        enable_du_low = false;
};

/// Power calibration factors.
struct power_calibration_factors {
  /// Value in dBm at the antenna connector equivalent to 0 dBFS for a configured \c rx_gain_dB of 0 dB. When using
  /// an SDR Radio Unit, the configured radio receive gain is subtracted automatically; for Open Fronthaul, the receive
  /// gain applied by the O-RU is not visible to this application unit and must be accounted for manually.
  float dbfs_to_dbm_conversion_factor = 0.0F;
  /// Value in dB relative to Full Scale (dBFS) equivalent to 0 dB in normalized units, i.e., as coming from the
  /// physical layer.
  float db_to_dbfs_conversion_factor = 0.0F;
};

/// DU low configuration.
struct du_low_unit_config {
  /// Loggers.
  du_low_unit_logger_config loggers;
  /// Tracers.
  du_low_unit_tracer_config tracer;
  /// Expert physical layer configuration.
  du_low_unit_expert_upper_phy_config expert_phy_cfg;
  /// Expert execution parameters for the DU low.
  du_low_unit_expert_execution_config expert_execution_cfg;
  /// HAL configuration.
  std::optional<du_low_unit_hal_config> hal_config;
  /// \brief CUDA configuration.
  ///
  /// Holds no value where the configuration carries no \c cuda section. The acceleration then
  /// runs on the default of \ref du_low_unit_cuda_config::prach_acceleration_mode, as it does for
  /// a \c cuda section that sets nothing.
  std::optional<du_low_unit_cuda_config> cuda_cfg;
  /// Metrics configuration.
  du_low_unit_metrics_config metrics_cfg;
  /// Power calibration factors.
  power_calibration_factors power_calibration;
};

} // namespace ocudu
