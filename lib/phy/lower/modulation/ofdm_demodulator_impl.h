// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#pragma once

#include "phase_compensation_lut.h"
#include "ocudu/phy/generic_functions/dft_processor.h"
#include "ocudu/phy/generic_functions/dft_processor_grid_write.h"
#include "ocudu/phy/lower/modulation/ofdm_demodulator.h"
#include <array>
#include <memory>
#include <vector>

namespace ocudu {

/// OFDM demodulator dependencies. Provides the necessary dependency instances.
struct ofdm_demodulator_dependencies {
  /// DFT instance. The ownership is transferred to the demodulator.
  std::unique_ptr<dft_processor> dft;
};

/// Describes a generic OFDM symbol demodulator.
class ofdm_symbol_demodulator_impl : public ofdm_symbol_demodulator
{
  /// Indicates the DFT size.
  unsigned dft_size;
  /// Resource grid bandwidth in resource elements.
  unsigned rg_size;
  /// Half resource grid bandwidth in resource elements.
  unsigned half_rg_size;

  /// Transform output after the scaling and phase compensation of process_dft_output(). Held across calls
  /// so the compensation and the grid mapping do not allocate on the packet path.
  std::vector<cf_t> compensated_output;
  /// Cyclic prefix type.
  cyclic_prefix cp;
  /// DFT window offset.
  unsigned nof_samples_window_offset;
  /// Numerology.
  subcarrier_spacing scs;
  /// Sampling rate in Hz.
  unsigned sampling_rate_Hz;
  /// Scaling factor at the DFT output.
  float scale;
  /// DFT processor.
  std::unique_ptr<dft_processor> dft;
  /// Phase compensation table.
  phase_compensation_lut phase_compensation_table;
  /// Next center frequency in Hertz.
  std::atomic<double> next_center_freq_Hz;
  /// Current center frequency in Hertz.
  double current_center_freq_Hz;
  /// DFT window offset phase compensation.
  std::vector<cf_t> window_phase_compensation;
  /// Device grid write of the DFT engine, if it has one (nullptr otherwise: the grid is then written from the host).
  dft_processor_grid_write* grid_write = nullptr;
  /// Configuration: write the demodulated symbols into the resource grid from the device.
  /// Symbols per slot of this numerology (14 normal CP, 12 extended): the wait policy waits for the
  /// slot's LAST symbol only, since the grid is consumed once per slot.
  unsigned nof_symbols_per_slot = 0;

  /// Whether the transforms of the current slot are being encoded into one command buffer (S-7g-18).
  bool block_open = false;

  bool device_grid_write = false;

  /// Whether the resource grid is consumed on the device (see ofdm_demodulator_configuration::
  /// grid_consumed_on_device). Only then may the front-end fence replace the per-symbol host wait.
  bool grid_consumed_on_device = false;
  /// Set once the device grid write was requested but could not be used, so the warning is not spammed per symbol.
  bool device_grid_write_failed = false;
  /// Set once the transform input could not be taken from the radio buffer (see submit_symbol()), so
  /// the warning is not spammed per symbol; the input is then staged on the host for the whole run.
  bool time_input_failed = false;

  /// \brief Refreshes the phase compensation table when the center frequency changed.
  ///
  /// fill_dft_input() does this before converting the samples, and its caller takes the per-symbol
  /// coefficient after it (see submit_grid_write()). The path that reads the samples straight from
  /// the radio buffer never calls fill_dft_input(), so it refreshes the table here instead.
  void refresh_phase_compensation();

  /// \brief Submits the transform of \c slot together with the write of one symbol into the grid, from the device.
  ///
  /// The transform input of the slot must already be filled, unless \c time_input carries the
  /// samples: then the engine reads the transform input from there instead of the engine's float2
  /// ring (see dft_grid_write_params::time_samples) and the caller does not fill anything. The
  /// engine refuses that request - and this returns false - when the samples are not in a registered
  /// page-aligned allocation or the symbol does not fit in it.
  /// Called only when the engine and the grid allow it; the caller falls back to the plain
  /// asynchronous submission otherwise.
  /// \return True when the transform and the grid write were submitted.
  bool submit_grid_write(resource_grid_writer& grid,
                         unsigned              port_index,
                         unsigned              symbol_index,
                         unsigned              slot,
                         span<const ci16_t>    time_input = {});

  /// Maximum number of symbols kept in flight by the pipelined path.
  static constexpr unsigned max_pipeline_depth = 8;

  /// Symbol carried by each in-flight DFT slot.
  struct pipeline_entry {
    unsigned port_index   = 0;
    unsigned symbol_index = 0;
    bool     valid        = false;
    /// The symbol was written into the grid by the device: finish_symbol() only waits for it then (the host path
    /// instead post-processes the transform output it reads back).
    bool device_write = false;
  };
  std::array<pipeline_entry, max_pipeline_depth> pipeline_slots = {};

public:
  /// \brief Constructs an OFDM symbol demodulator.
  /// \param[in] ofdm_config  Provides generic OFDM configuration parameters.
  /// \param[in] dependencies Provides specific dependencies.
  ofdm_symbol_demodulator_impl(const ofdm_demodulator_configuration& ofdm_config,
                               ofdm_demodulator_dependencies         dependencies);

  /// \brief Gets the resource grid bandwidth in resource elements.
  /// \return The number of resource elements in the grid.
  unsigned get_rg_size() const { return rg_size; }

  /// \brief Gets the offset in samples to the start of (the cyclic prefix of) a given symbol.
  /// \param[in] symbol_index Indicates the symbol index within the subframe.
  /// \param[in] slot_index Slot index within the subframe containing the symbol to demodulate.
  /// \return The number of samples preceding the given symbol.
  unsigned get_cp_offset(unsigned symbol_index, unsigned slot_index) const;

  // See interface for documentation.
  /// \brief Whether the transforms of one block of samples may share a command buffer (S-7g-18).
  ///
  /// ONLY when the receive block holds a whole slot: the whole-slot policy (the default) hands the
  /// demodulator every symbol of the slot in one call, so batching cannot make a transform wait for
  /// samples. The symbol-grained policy (OCUDU_UL_RX_SYMBOLS=N>0) exists precisely to transform a symbol
  /// as soon as it arrives, and keeps one command buffer per symbol - the rule is "batch only what has
  /// already arrived", and that policy's arrivals are one symbol at a time. Verified as a counter-example
  /// gate: with both knobs set, the command-buffer count is the per-symbol one (48.191(f)).
  ///
  /// DEFAULT ON since its leg confirmed the saving (48.191(g)); OCUDU_DFT_OPEN_BLOCK=0 is the escape hatch.
  static bool block_batching_enabled()
  {
    const char* env = std::getenv("OCUDU_DFT_OPEN_BLOCK");
    if ((env != nullptr) && (std::strtoul(env, nullptr, 10) == 0)) {
      return false;
    }
    // S-B, C1 (dev doc 7.7): the receive GRANULARITY no longer decides whether the front end may batch.
    // It used to: OCUDU_UL_RX_SYMBOLS > 0 returned false here, and that single `return` is what made a
    // symbol-grained leg report `batched=0/0` and `released=0` (p41) - the batching and the whole-hop
    // hand-over were switched off at once, and the leg's latency regression came from THAT, not from the
    // smaller receive blocks. The two are independent questions: HOW MANY samples a receive call asks
    // for (the policy) and HOW MANY arrived symbols a transform batch covers (this). Batches are
    // therefore always allowed now; the batch boundary follows the arrived symbol groups (C2) and the
    // sample placement keeps its slot-phase anchoring (C3), which is what keeps a partial-slot receive
    // from rotating the grid (the p41 mechanism, dev doc 7.7).
    return true;
  }

  void set_lane_slot(uint64_t slot_index) override
  {
    // A new receiving slot ends the previous slot's block: its samples are all in and its transforms are
    // already encoded, so the command buffer can go. Then the new slot's block is opened.
    if (block_open) {
      (void)dft->end_block();
      block_open = false;
    }
    if (dft != nullptr) {
      dft->set_lane_slot(slot_index);
      // ... and how many OFDM symbols that slot carries (14 normal CP, 12 extended): the batched front end
      // puts ONE SLOT's transforms into one dispatch, so that number is what it batches by (dev doc 6.33).
      // Told here because this is the one call site that knows both, and it is told BEFORE the block opens.
      dft->set_slot_symbols(nof_symbols_per_slot);
      if (block_batching_enabled() && dft->begin_block()) {
        block_open = true;
      }
    }
  }

  unsigned get_symbol_size(unsigned symbol_index) const override
  {
    return cp.get_length(symbol_index, scs).to_samples(sampling_rate_Hz) + dft_size;
  }

  // See interface for documentation.
  bool defers_transform_execution() const override
  {
    // A block that is open is a block whose transforms have been encoded but not committed, and the release
    // path is what makes them run later than finish_symbol(). Both have to hold: the block alone (the
    // factory path) still commits and is waited for at the slot's last symbol.
    return block_open && (dft != nullptr) && dft->defers_transform_execution();
  }

  // See interface for documentation.
  bool retain_input(void (*release)(void* context), void* context) override
  {
    return (dft != nullptr) && dft->retain_input(release, context);
  }

  // See interface for documentation.
  void set_center_frequency(double center_frequency_Hz) override
  {
    next_center_freq_Hz.store(center_frequency_Hz, std::memory_order_relaxed);
  }

  // See interface for documentation.
  void
  demodulate(resource_grid_writer& grid, span<const ci16_t> input, unsigned port_index, unsigned symbol_index) override;

  /// \brief Pipeline depth: how many symbols can be in flight (1 = synchronous per-symbol path).
  ///
  /// The per-symbol DFT of the RX chain costs a command buffer round trip, so the puxch now submits
  /// the transforms without waiting and post-processes them with a lag: the FFTs of the in-flight
  /// symbols overlap with the radio while the grid content of a symbol is still written before that
  /// symbol is reported to the upper PHY. The depth is bounded by the DFT ring capacity and by
  /// \c max_pipeline_depth (a deeper ring delays the symbol reports further).
  unsigned get_pipeline_depth() const override;

  /// \brief Fills DFT slot \c slot with one symbol and submits it without waiting.
  void submit_symbol(resource_grid_writer& grid,
                     span<const ci16_t>    input,
                     unsigned              port_index,
                     unsigned              symbol_index,
                     unsigned              slot) override;

  /// \brief Waits for DFT slot \c slot and writes the symbol it carries into the grid.
  void finish_symbol(resource_grid_writer& grid, unsigned slot) override;

  /// \brief Demodulates the symbols of a batch with a single DFT dispatch when the DFT processor
  /// supports batching, otherwise symbol by symbol (see the interface documentation).
  void demodulate_batch(resource_grid_writer& grid,
                        span<const ci16_t>    input,
                        unsigned              port_index,
                        unsigned              first_symbol_index,
                        unsigned              nof_symbols) override;

private:
  /// \brief Converts one symbol of time-domain samples into the DFT input buffer \c dft_input.
  void fill_dft_input(span<cf_t> dft_input, span<const ci16_t> input, unsigned symbol_index);

  /// \brief Applies phase and window compensation to one DFT output and writes it into the grid.
  void process_dft_output(resource_grid_writer& grid,
                          span<const cf_t>      dft_output,
                          unsigned              port_index,
                          unsigned              symbol_index);
};

/// Describes a generic OFDM slot demodulator.
class ofdm_slot_demodulator_impl : public ofdm_slot_demodulator
{
  /// Cyclic prefix type.
  cyclic_prefix cp;
  /// Instance of symbol demodulator.
  std::unique_ptr<ofdm_symbol_demodulator> symbol_demodulator;

public:
  /// \brief Constructs an OFDM slot demodulator.
  /// \param[in] ofdm_config       OFDM factory parameters.
  /// \param[in] symbol_modulator_ OFDM symbol demodulator instance.
  ofdm_slot_demodulator_impl(const ofdm_demodulator_configuration&    ofdm_config,
                             std::unique_ptr<ofdm_symbol_demodulator> symbol_demodulator_) :
    cp(ofdm_config.cp), symbol_demodulator(std::move(symbol_demodulator_))
  {
    ocudu_assert(symbol_demodulator, "Invalid OFDM symbol demodulator.");
  }

  // See interface for documentation;
  unsigned get_slot_size(unsigned slot_index) const override;

  // See interface for documentation;
  void
  demodulate(resource_grid_writer& grid, span<const ci16_t> input, unsigned port_index, unsigned slot_index) override;
};

} // namespace ocudu
