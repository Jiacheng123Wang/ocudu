// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief Assembles the depth-3 receiver's input plane at the seam.
///
/// The contract (`model_network_design.md` section 0.2) freezes the tensor as [612, 14, 12] fp16 with
/// the symbol axis SPATIAL, so the network's 3x3 kernels mix time as well as frequency. Everything the
/// tensor carries is reachable from the seam's own arguments -- the grid, the demodulator's
/// configuration, and the part of the DM-RS that only the estimator's configuration holds -- and
/// nothing comes from the estimator's RESULTS, so the arm's input does not depend on how the channel
/// was estimated.
///
/// A refusal is a RETURN VALUE rather than an exception or an assertion: a reception outside the
/// contract's envelope must degrade to the classical chain and be counted (I7), never be run through
/// a network that was not trained for it. The plane's layout has exactly one implementation on this
/// side of the seam; its twin is `depth3.pack_input_spatial` in the training tree, and
/// `pusch_depth3_input_plane_check` compares the two point by point.
#pragma once

#include "ocudu/adt/complex.h"
#include "ocudu/adt/span.h"
#include "ocudu/phy/support/resource_grid_reader.h"
#include "ocudu/phy/upper/channel_processors/pusch/pusch_demodulator.h"
#include "ocudu/phy/upper/sequence_generators/pseudo_random_generator.h"
#include "ocudu/phy/upper/signal_processors/pusch/dmrs_pusch_estimator.h"
#include "ocudu/ran/phy_time_unit.h"
#include "ocudu/ran/slot_point.h"
#include <memory>
#include <vector>

namespace ocudu {

/// \brief The part of the DM-RS the demodulator's configuration does not carry.
///
/// The pilot reference symbols are a deterministic function of the slot, the symbol and the scrambling
/// identity, and `pusch_demodulator::configuration` is silent about all three: the classical
/// demodulator never needs them because it reads the estimator's interpolated result. The AI arm does,
/// because the contract's pilot LS is measured at the pilot resource elements — which is the whole
/// point of handing the network a grid instead of an estimate.
///
/// The estimator's configuration is the only source, and it arrives through `estimate()`, so this is
/// why the two entry points have to be two methods of one object rather than two units.
struct pusch_depth3_dmrs_context {
  /// Slot the transmission was received in.
  slot_point slot;
  /// Scrambling identity, `n_ID` in TS38.211 section 6.3.1.1.
  unsigned n_id = 0;
  /// Scrambling identity selection, `n_scid`.
  bool n_scid = false;
  /// True when the estimator was configured with a low-PAPR sequence, which the contract does not
  /// describe: the arm must refuse rather than generate a Gold sequence that was never transmitted.
  bool low_papr = false;
  /// Number of transmit layers the estimator was configured for, checked against the demodulator's.
  unsigned nof_tx_layers = 1;
};

/// \brief Extracts the sequence context from the estimator's configuration.
/// \return The context, with \c low_papr set when the sequence is not the pseudo-random one.
pusch_depth3_dmrs_context make_pusch_depth3_dmrs_context(const dmrs_pusch_estimator::configuration& config);

/// \brief The contract's spatial input plane, assembled from a received grid and a configuration.
class pusch_depth3_input_plane
{
public:
  /// Contract shape, `model_network_design.md` section 0.2(a): the symbol axis is the second one.
  static constexpr unsigned NOF_SYMBOLS          = 14;
  static constexpr unsigned NOF_CHANNELS         = 12;
  static constexpr unsigned NOF_SUBCARRIERS      = 612;
  /// The pilot LS channels carry one complex value per DM-RS symbol, so the contract describes at
  /// most this many.
  static constexpr unsigned NOF_DMRS_SYMBOLS_MAX = 4;
  /// \brief Narrowest allocation the trained model describes, in resource blocks.
  ///
  /// The first model was trained on 43 PRB and wider only, and the difference was measured rather than
  /// assumed: on 35 decodable narrow captures the classical chain decoded 31 and that network 7, so
  /// narrow receptions were refused and counted (I7) instead of being handed to a network that would
  /// lose them.
  ///
  /// The model has since been fine-tuned on allocations down to four PRB, and the offline validation
  /// says the repair worked: the narrow set went from 0.5245 to 0.4200 coded BLER against genie's
  /// 0.4051, a relative gap of 30 percent down to 3.7, while the wide set did not regress. The chain
  /// level agrees on the same 35 captures: the fine-tuned network decodes 32 and the classical chain
  /// 31. So the constant moves to the new model's own lower bound, and the CHAIN-level measurement on
  /// the narrow captures -- the one that could not run while this refused them -- is what confirms or
  /// corrects it.
  // TWO, NOT FOUR (changed 2026-10-23 on the user's instruction). Four was this bundle family's training floor, and it
  // cost a whole flight: the three-PRB Msg3 that every attach begins with was refused, and under a pure-network leg the
  // refusal erased the reception instead of handing it over, so the handset could not attach at all (design section
  // 19.296.6). The floor is a property of what the model was TRAINED on, not of what it can compute, so the honest
  // default is the narrowest allocation the scheduler actually issues rather than the widest the corpus happened to
  // contain. The narrow-band crop already covers two PRB with four PRB of context on each side.
  //
  // The history worth keeping: this constant was four because the model was fine-tuned down to four and the offline
  // validation said the repair worked (narrow set 0.5245 to 0.4200 coded BLER against genie's 0.4051, and 32 of 35
  // captures at chain level against the classical arm's 31). None of that stopped the attach from failing in the field.
  //
  // ONE, NOT TWO (changed 2026-11-03 on the user's instruction). Two still refused the one-PRB allocations a scheduler
  // can issue, and every refusal is a reception the network never looks at -- measured on the delivered-bits comparison
  // as five units of five thousand, three of which the classical chain decoded. A floor has to be justified by what the
  // network is worse at, and outside the envelope it is simply untested rather than known-bad, so the default is now to
  // compute every allocation the contract describes and let the measurements say where the envelope really is. A leg
  // that wants a floor back sets OCUDU_DEPTH3_MIN_PRB.
  static constexpr unsigned MIN_PRB = 1;

  /// Channel indices, `model_network_design.md` section 0.2(b). Named because a plane written with
  /// the wrong one is a plane that trains and receives nothing.
  enum channel_index : unsigned {
    CH_GRID_RE          = 0,
    CH_GRID_IM          = 1,
    CH_DMRS_MASK        = 2,
    CH_ALLOCATION       = 3,
    CH_DC               = 4,
    CH_LS_RE            = 5,
    CH_LS_IM            = 6,
    CH_NOF_TX_LAYERS    = 7,
    CH_NOF_CDM_GROUPS   = 8,
    CH_DMRS_TYPE        = 9,
    CH_NOF_DMRS_SYMBOLS = 10,
    CH_SCALING          = 11
  };

  /// Why an assembly was refused. Every value other than \c ok is a degradation the caller must
  /// count, which is what makes the refusal queryable rather than silent.
  enum class status {
    ok,
    /// The destination is not the contract's size.
    wrong_plane_size,
    /// A configuration the contract does not describe: transform precoding, a partial slot, a DM-RS
    /// type or CDM group count outside the table, more DM-RS symbols than the LS channels hold, or a
    /// sequence context that disagrees with the demodulator.
    unsupported_configuration,
    /// A grid narrower than the contract's 51 PRB window.
    unsupported_bandwidth,
    /// An allocation that reaches outside the contract's window, which means the bandwidth part does not
    /// start where the window does.
    allocation_outside_window,
    /// An allocation narrower than the trained model describes (\ref MIN_PRB).
    allocation_too_narrow,
    /// No receive port to read.
    no_rx_port,
    /// The contract describes one layer.
    unsupported_layers,
    /// No DM-RS symbol, so no pilot LS and no reference amplitude.
    no_dmrs_symbol,
    /// The reference amplitude came out non-finite or non-positive, which is what an all-zero grid
    /// produces; the arm must not run.
    bad_reference_amplitude
  };

  /// \param[in] plane_channels Channels every (subcarrier, symbol) block occupies in the plane the caller passes
  ///            to \ref assemble. Defaults to the contract's \ref NOF_CHANNELS; a MODULATION-CONDITIONED bundle
  ///            takes the same plane plus its conditioning channels, and the block stride has to follow the
  ///            PLANE rather than the contract, or a wider plane would be filled at the wrong offsets.
  explicit pusch_depth3_input_plane(unsigned plane_channels = NOF_CHANNELS);

  /// Channels per (subcarrier, symbol) block in the plane this assembler writes.
  unsigned get_plane_channels() const { return plane_channels; }

  /// \brief Sets the block stride, for a caller that learns the model's plane width after construction.
  ///
  /// The arm binds its model inside its own constructor body, so the width is not available to an initialiser
  /// list; a setter keeps the assembler a plain member. Must be called before the first \ref assemble.
  void set_plane_channels(unsigned channels) { plane_channels = channels; }

  /// \brief Fills \c plane with the contract's tensor and reports the reference amplitude.
  /// \param[out] plane                 `[612, 14, 12]` fp16, subcarrier major, channel contiguous.
  /// \param[out] reference_amplitude   RMS of the pilot LS, the divisor the field channels carry.
  /// \param[in]  grid                  The received resource grid.
  /// \param[in]  config                The demodulator's configuration.
  /// \param[in]  dmrs                  The sequence context the estimator's configuration carried.
  /// \return \c status::ok, or the first reason the reception is outside the contract.
  /// \param[in] dmrs_only Write only the DM-RS symbols. The early measurement reads pilot resource elements, which
  ///                       live on those symbols, and nothing else -- yet it was assembling all fourteen on the
  ///                       receive thread, paying for twelve it would never look at. The plane is then usable for
  ///                       MEASUREMENT only: every other symbol is left as it was, so a forward pass must not be run
  ///                       on it (design section 19.275).
  status assemble(span<__fp16>                           plane,
                  float&                                 reference_amplitude,
                  const resource_grid_reader&            grid,
                  const pusch_demodulator::configuration& config,
                  const pusch_depth3_dmrs_context&       dmrs,
                  bool                                   dmrs_only = false);

  /// Human-readable reason, for the log line that accompanies a degradation count.
  static const char* to_string(status value);

private:
  /// Block stride in the destination plane: \ref NOF_CHANNELS, or more when a conditioned bundle's plane carries
  /// its conditioning channels after the contract's own. Written by the constructor and read by the one write site.
  /// Declared FIRST among the state so the initialiser list reads in declaration order (the build treats a
  /// mismatch as an error, which is how this ordering was noticed).
  unsigned plane_channels;

  /// The DM-RS reference symbols are rebuilt here rather than taken from the estimator, because the
  /// contract's pilot LS is measured at the pilot resource elements.
  std::unique_ptr<pseudo_random_generator> prg;
  /// One symbol's resource elements, reused for every read so that assembly allocates nothing.
  std::vector<cf_t>                        row;
};

} // namespace ocudu
