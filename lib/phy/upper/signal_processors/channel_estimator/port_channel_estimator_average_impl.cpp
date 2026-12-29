// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "port_channel_estimator_average_impl.h"
#include <chrono>
#include "port_channel_estimator_helpers.h"
#include "ocudu/adt/format.h"
#include "ocudu/ocuduvec/add.h"
#include "ocudu/ocuduvec/conversion.h"
#include "ocudu/ocuduvec/dot_prod.h"
#include "ocudu/ocuduvec/mean.h"
#include "ocudu/ocuduvec/prod.h"
#include "ocudu/ocuduvec/sc_prod.h"
#include "ocudu/ocuduvec/simd.h"
#include "ocudu/ocuduvec/subtract.h"
#include "ocudu/ocuduvec/zero.h"
#include "ocudu/phy/support/re_buffer.h"
#include "ocudu/phy/support/resource_grid_reader.h"
#include "ocudu/support/transform_optional.h"

using namespace ocudu;

static const unsigned& MAX_LAYERS   = port_channel_estimator_average_impl::MAX_LAYERS;
static const unsigned& MAX_V_PILOTS = port_channel_estimator_average_impl::MAX_V_PILOTS;

/// \brief Gets the time-domain characteristics of the DM-RS pattern for the current hop, common to all layers.
/// \param[in] cfg  The channel estimator configuration.
/// \param[in] hop  The current hop index (0 or 1).
/// \return A four-tuple with the following entries:
///   - a boolean mask of the OFDM symbols carrying DM-RS in the slot;
///   - the first OFDM symbol carrying DM-RS in the current hop;
///   - the last OFDM symbol carrying DM-RS in the current hop;
///   - the number of OFDM symbols carrying DM-RS in the current hop.
static std::tuple<const bounded_bitset<MAX_NSYMB_PER_SLOT>&, unsigned, unsigned, unsigned>
extract_common_pattern(const port_channel_estimator::configuration& cfg, unsigned hop);

/// \brief Replaces pairs of elements by their average in all slices.
///
/// Last step of the LSE estimation of the channel coefficients at the REs carrying DM-RS. It cancels the contribution
/// of the DM-RS of the other layer multiplexed in the same CDM group. (For the orthogonality of the two DM-RS to hold,
/// the channel is assumed constant over the two averaged REs.)
static void average_pairs(re_measurement<cf_t>& values);

/// \brief Prepares auxiliary buffers.
///
/// Resizes the static buffers and assigns slices to the modular buffers based on the smoothing strategy, the number of
/// transmission layers and the number of pilots in a DM-RS symbol.
static void setup_auxiliary_buffers(
    modular_re_measurement<cf_t, port_channel_estimator_average_impl::MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS>& pilots_lse,
    static_re_measurement<cf_t,
                          MAX_NOF_SUBCARRIERS + 2 * MAX_V_PILOTS,
                          port_channel_estimator_average_impl::MAX_NOF_DMRS_SYMBOLS,
                          MAX_LAYERS>& enlarged_pilots_lse,
    modular_re_measurement<cf_t, port_channel_estimator_average_impl::MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS>&
                                                       filtered_pilots_lse,
    static_re_measurement<cf_t,
                          MAX_NOF_SUBCARRIERS + 2 * MAX_V_PILOTS,
                          port_channel_estimator_average_impl::MAX_NOF_DMRS_SYMBOLS,
                          MAX_LAYERS>&                 enlarged_filtered_pilots_lse,
    static_re_buffer<MAX_LAYERS, MAX_NOF_SUBCARRIERS>& pilot_products,
    port_channel_estimator_fd_smoothing_strategy       fd_smoothing_strategy,
    port_channel_estimator_td_interpolation_strategy   td_interpolation_strategy,
    unsigned                                           nof_tx_layers,
    unsigned                                           nof_dmrs_symbols,
    unsigned                                           nof_symbol_pilots);

/// \brief Interpolates two vectors.
/// \param[out] out   Interpolation result.
/// \param[in] first  First vector.
/// \param[in] second Second vector.
/// \param[in] weight Interpolation weight.
static void simd_vector_interpolate(span<cbf16_t> out, span<const cf_t> first, span<const cf_t> second, float weight);

void port_channel_estimator_average_impl::get_symbol_ch_estimate(span<cbf16_t> symbol,
                                                                 unsigned      i_symbol,
                                                                 unsigned      tx_layer) const
{
  unsigned nof_symbols = cfg_local.first_symbol + cfg_local.nof_symbols;
  unsigned nof_layers  = cfg_local.dmrs_pattern.size();

  ocudu_assert(i_symbol >= cfg_local.first_symbol,
               "Symbol index {} is lower than the minimum supported index {}.",
               i_symbol,
               cfg_local.first_symbol);
  ocudu_assert(i_symbol < nof_symbols,
               "Symbol index {} is larger than the maximum supported index {}.",
               i_symbol,
               nof_symbols - 1);
  ocudu_assert(
      tx_layer < nof_layers, "Layer index {} is larger than the maximum supported index {}.", tx_layer, nof_layers - 1);

  // Get the time-domain characteristics of the DM-RS pattern, common to all layers.
  //  - pattern_symbols: mask of OFDM symbols carrying DM-RS in the slot
  //  - first_symbol: first OFDM symbol carrying DM-RS in the current hop
  //  - last_symbol: last OFDM symbol carrying DM-RS in the current hop
  //  - nof_dmrs_symbols: number of OFDM symbols carrying DM-RS in the current hop.
  auto [pattern_symbols_hop0, first_symbol_hop0, last_symbol_hop0, nof_dmrs_symbols_hop0] =
      extract_common_pattern(cfg_local, /*hop=*/0);
  auto [pattern_symbols_hop1, first_symbol_hop1, last_symbol_hop1, nof_dmrs_symbols_hop1] =
      extract_common_pattern(cfg_local, /*hop=*/1);

  // Check which hop the symbol belongs to and select the appropriate resources.
  unsigned hop = (i_symbol < last_symbol_hop0) ? 0 : 1;

  // Calculate hop time boundaries.
  unsigned first_symbol = (hop == 0) ? first_symbol_hop0 : first_symbol_hop1;
  unsigned last_symbol  = (hop == 0) ? last_symbol_hop0 : last_symbol_hop1;

  modular_re_measurement<const cf_t, MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS> freq_response =
      (hop == 0) ? static_cast<const re_measurement<cf_t>&>(freq_response_hop0)
                 : static_cast<const re_measurement<cf_t>&>(freq_response_hop1);

  const layer_dmrs_pattern& pattern = cfg_local.dmrs_pattern[tx_layer];

  // Select hop resource block mask.
  const auto& hop_rb_mask = (hop == 0) ? pattern.rb_mask : pattern.rb_mask2;

  // Extract RB mask lowest and highest RB. Also, determine if the allocation is contiguous.
  int      lowest_rb  = hop_rb_mask.find_lowest();
  int      highest_rb = hop_rb_mask.find_highest();
  unsigned rb_count   = hop_rb_mask.count();
  ocudu_assert(highest_rb >= lowest_rb, "Invalid hop RB mask.");
  bool is_contiguous = (static_cast<unsigned>(highest_rb + 1 - lowest_rb) == rb_count);

  // Total number of REs with an estimated channel coefficient in the requested OFDM symbol.
  unsigned nof_re = rb_count * NOF_SUBCARRIERS_PER_RB;

  // Check the output container has the proper size.
  ocudu_assert(
      symbol.size() == nof_re, "Symbol size mismatch: requested {} subcarriers, supported {}.", symbol.size(), nof_re);

  // Straight process if the allocation is contiguous.
  if (is_contiguous) {
    apply_td_domain_strategy(symbol, pattern.symbols, freq_response, first_symbol, last_symbol, i_symbol, tx_layer);
  } else {
    // TODO(david): This section needs to be double-checked. Most likely, the do_compute method also needs some changes
    // to correctly support the non-contiguous case.

    // Otherwise copy each PRB.
    unsigned i_prb_ce = 0;
    hop_rb_mask.for_each(
        0, hop_rb_mask.size(), [&, first_symbol_ = first_symbol, last_symbol_ = last_symbol](unsigned i_prb) {
          modular_re_measurement<const cf_t, MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS> prb_freq_response(
              freq_response, i_prb_ce * NOF_SUBCARRIERS_PER_RB, NOF_SUBCARRIERS_PER_RB);
          apply_td_domain_strategy(
              symbol, pattern.symbols, prb_freq_response, first_symbol_, last_symbol_, i_symbol, tx_layer);
          ++i_prb_ce;
        });
  }

  if (compensate_cfo && cfo_normalized.has_value()) {
    // Apply CFO to the estimated channel.
    float cfo = *cfo_normalized;
    ocuduvec::sc_prod(symbol, symbol, std::polar(1.0F, TWOPI * symbol_start_epochs[i_symbol] * cfo));
  }
}

void port_channel_estimator_average_impl::get_symbol_ch_estimate(
    span<cbf16_t>                              symbol,
    unsigned                                   i_symbol,
    unsigned                                   tx_layer,
    const bounded_bitset<MAX_NOF_SUBCARRIERS>& re_mask) const
{
  const layer_dmrs_pattern& pattern = cfg_local.dmrs_pattern[0];

  // Select hop resource block mask.
  const auto& hop_rb_mask = pattern.rb_mask;

  // Extract RB mask lowest and highest RB.
  int      lowest_rb  = hop_rb_mask.find_lowest();
  int      highest_rb = hop_rb_mask.find_highest();
  unsigned rb_count   = hop_rb_mask.count();
  ocudu_assert(highest_rb >= lowest_rb, "Invalid hop RB mask.");

  unsigned nof_subcarriers = rb_count * NOF_SUBCARRIERS_PER_RB;

  ocudu_assert(
      re_mask.size() == nof_subcarriers, "Wrong RE mask size {}, expected {}.", re_mask.size(), nof_subcarriers);

  unsigned nof_active = re_mask.count();
  ocudu_assert(symbol.size() == nof_active,
               "The output size {} does not match the number {} of active REs in the mask.",
               symbol.size(),
               nof_active);

  int begin = re_mask.find_lowest();
  int end   = re_mask.find_highest();
  ocudu_assert((begin >= 0) && (end >= 0), "Invalid mask.");

  // Check if the mask is contiguous.
  if (nof_active == static_cast<unsigned>(end - begin)) {
    get_symbol_ch_estimate(symbol, i_symbol, tx_layer);
  } else {
    std::array<cbf16_t, MAX_NOF_SUBCARRIERS> storage;
    span<cbf16_t>                            storage_view = span<cbf16_t>(storage).first(nof_subcarriers);

    get_symbol_ch_estimate(storage_view, i_symbol, tx_layer);

    span<cbf16_t> tmp = symbol;
    re_mask.for_each(0, re_mask.size(), [&storage_view, &tmp](unsigned i_re) {
      // Copy RE.
      tmp.front() = storage_view[i_re];

      // Advance buffer.
      tmp = tmp.last(tmp.size() - 1);
    });

    ocudu_assert(tmp.empty(), "Missing {} REs.", tmp.size());
  }
}

void port_channel_estimator_average_impl::do_compute(const resource_grid_reader& grid,
                                                     unsigned                    port,
                                                     const dmrs_symbol_list&     pilots)
{
  do_submit(grid, port, pilots, /*deferred=*/false);
  do_finish(pilots);
}

void port_channel_estimator_average_impl::do_submit(const resource_grid_reader& grid,
                                                    unsigned                    port,
                                                    const dmrs_symbol_list&     pilots,
                                                    bool                        deferred)
{
  re_measurement_dimensions symbols_size = pilots.size();
  unsigned                  nof_layers   = symbols_size.nof_slices;

  unsigned nof_cdm        = divide_ceil(nof_layers, 2);
  symbols_size.nof_slices = nof_cdm;

  // Prepare symbol destination.
  rx_pilots.resize(symbols_size);

  // Compute the cumulative duration of all CPs for the given subcarrier spacing.
  initialize_symbol_start_epochs(cfg_local.cp, cfg_local.scs);

  ocuduvec::zero(rsrp);
  epre             = 0;
  noise_var        = 0;
  time_alignment_s = 0;
  cfo_normalized   = std::nullopt;

  // The hops update rsrp, epre, noise_var, time_alignment_s and cfo_normalized. Only the last one is
  // left pending: completing it here would keep the host busy while the device is still working on
  // it (see port_channel_estimator::submit()).
  //
  // WHICH hop that is depends on the hopping: hop 0 of a hopping slot is completed right below
  // (the second hop overwrites the staging it was dispatched with), so it is NOT deferred even when
  // the caller asked for a deferred submission - the promise is about the hop that stays pending,
  // and a device backend acting on it would leave that hop's work in a command buffer nobody
  // commits before its completion reads the results back (see
  // fd_td_estimation_stage_args::deferred).
  const bool hopping = cfg_local.dmrs_pattern[0].hopping_symbol_index.has_value();
  compute_hop_submit(grid, port, pilots, /*hop=*/0, deferred && !hopping);
  if (hopping) {
    // The second hop overwrites the staging the first one was dispatched with, so the first hop must
    // be complete before the second is submitted.
    if (pending_hop.valid) {
      compute_hop_finish(pilots);
    }
    compute_hop_submit(grid, port, pilots, /*hop=*/1, deferred);
  }
}

bool port_channel_estimator_average_impl::do_finish(const dmrs_symbol_list& pilots)
{
  // Complete the pending hop, if any: this also folds in its statistics.
  bool ok = true;
  if (pending_hop.valid) {
    ok = compute_hop_finish(pilots);
  }

  unsigned nof_dmrs_pilots = pilots.size().nof_subc * pilots.size().nof_symbols;
  // Same source as before the split: the number of layers the pilots were built for.
  unsigned nof_cdm = divide_ceil(pilots.size().nof_slices, 2);

  if (cfg_local.dmrs_pattern[0].hopping_symbol_index.has_value()) {
    time_alignment_s /= 2.0F;
  }

  ocuduvec::sc_prod(rsrp, rsrp, 1.0F / static_cast<float>(nof_dmrs_pilots));
  epre /= static_cast<float>(nof_dmrs_pilots);

  // Compute the estimated data received power by scaling the RSRP.
  ocudu_assert(cfg_local.scaling > 0, "The DM-RS to data scaling factor should be a positive number.");
  unsigned nof_tx_layers = cfg_local.dmrs_pattern.size();
  float    rsrp_avg      = ocuduvec::mean(span<float>(rsrp).first(nof_tx_layers));
  float    datarp        = rsrp_avg * nof_tx_layers / cfg_local.scaling / cfg_local.scaling;

  // The hop's noise variance: the DEVICE's when a backend reduced one where the estimates already
  // live (the Metal MMSE estimator does, K4 - see get_device_noise_variance()), the host's
  // accumulation otherwise. For the estimator that produces it, the device value equals this host
  // accumulation exactly (Test 12: worst relative difference 0.00e+00 over six allocation shapes) -
  // the kernel is handed nof_dmrs_pilots, nof_cdm and min_snr_power for exactly that reason. What it
  // changes is where the value comes from: the host's accumulation reads the pilots of the estimated
  // grid, which a fused backend stops unpacking once every reporting value is produced on the device
  // (batch 5c).
  //
  // NOTE: this branch does NOT make the two ESTIMATORS agree. The Metal MMSE estimator and this
  // average one are different algorithms whose noise variances differ by about 0.8 to 1.0 dB by
  // construction - Test 9 measures 0.78 to 0.92 dB on the soft-bit scale and states that this is not
  // the invariant. So a published SINR must never be compared across the two estimators as though it
  // measured one receiver: a `--metal` replay against a `--cpu` one differ for that reason alone.
  const float host_noise_acc = noise_var; // the host's own accumulation, before either branch runs
  if (const float* device_noise_variance = get_device_noise_variance(); device_noise_variance != nullptr) {
    noise_var = *device_noise_variance;
  } else {
    // Normalize the noise variance and bound it from below (this is needed mostly in synthetic testing environments with
    // almost no noise).
    noise_var /= static_cast<float>(nof_dmrs_pilots * nof_cdm - 1);
  }
  float min_noise_variance = rsrp_avg / convert_dB_to_power(MAX_SINR_DB);
  noise_var                = std::max(min_noise_variance, noise_var);

  // TEMPORARY DIAGNOSTIC (OCUDU_CE_NV_ROUTE=<band>): WHICH branch produced the published noise
  // variance, and out of what. The unit test's landmine shows ONE realization per failing sweep with
  // an nv 20x to 800x above its neighbours, and the device's own scalar (K4, gpu_nv) has been measured
  // NORMAL on exactly those hops - so the question is no longer "what did the device compute" but
  // "which of the two branches was taken, and what did it divide". Printed when the published value
  // leaves the band around the device's, and unconditionally for band <= 0 (the reverse arm: an
  // instrument has to be shown able to speak before its silence means anything).
  if (const char* route_check = std::getenv("OCUDU_CE_NV_ROUTE"); route_check != nullptr) {
    const double band   = std::strtod(route_check, nullptr);
    const float* dev_nv = get_device_noise_variance();
    const bool abnormal = (band <= 0.0) || (dev_nv == nullptr) ||
                          ((*dev_nv > 0.0F) && (static_cast<double>(noise_var) / *dev_nv > band));
    if (abnormal) {
      // THE EXTRA FIELDS EXIST BECAUSE THE FIRST FORM COULD NOT SAY WHERE THE NaN CAME FROM (2026-11-01). It
      // reported a NaN average and a NaN published value, and stopped there: the average is taken over the
      // per-layer rsrp, so the question is which layer holds it and whether the layer count is what the caller
      // thinks. `max_layer` is reported alongside the values so an unset layer cannot be mistaken for a zero
      // one, and `epre` is printed because it is the one reporting value that stayed CORRECT on the failing
      // hops -- which is only useful if it appears next to the broken ones.
      std::fprintf(stderr,
                   "[nv_route] device=%d dev_nv=%.6e host_acc=%.6e published=%.6e rsrp_avg=%.6e "
                   "min_nv=%.3e nof_dmrs_pilots=%u nof_cdm=%u scaling=%.3f\n",
                   (dev_nv != nullptr) ? 1 : 0,
                   (dev_nv != nullptr) ? static_cast<double>(*dev_nv) : 0.0,
                   static_cast<double>(host_noise_acc),
                   static_cast<double>(noise_var),
                   static_cast<double>(rsrp_avg),
                   static_cast<double>(min_noise_variance),
                   nof_dmrs_pilots,
                   nof_cdm,
                   static_cast<double>(cfg_local.scaling));
      std::fprintf(stderr, "[nv_route+] layers=%u epre=%.6e rsrp=[", nof_tx_layers, static_cast<double>(epre));
      for (unsigned i_layer = 0; i_layer != rsrp.size(); ++i_layer) {
        std::fprintf(stderr, "%s%.6e", (i_layer == 0) ? "" : " ", static_cast<double>(rsrp[i_layer]));
      }
      std::fprintf(stderr,
                   "] datarp=%.6e snr_lin=%.6e dev_cover=%d finite(published)=%d finite(avg)=%d "
                   "finite(epre)=%d\n",
                   static_cast<double>(datarp),
                   static_cast<double>(snr_linear),
                   device_results_cover_last_estimate() ? 1 : 0,
                   std::isfinite(noise_var) ? 1 : 0,
                   std::isfinite(rsrp_avg) ? 1 : 0,
                   std::isfinite(epre) ? 1 : 0);
    }
  }

  // Determine the linear SNR measurement. The linear SNR is set to zero if the noise variance is zero, NaN or
  // infinity.
  snr_linear = 0;
  if (std::isnormal(noise_var)) {
    snr_linear = datarp / noise_var;
  }

  cfo_Hz = transform_optional(cfo_normalized, std::multiplies(), static_cast<float>(scs_to_khz(cfg_local.scs) * 1000));
  return ok;
}

void port_channel_estimator_average_impl::compute_hop(const ocudu::resource_grid_reader& grid,
                                                      unsigned                           port,
                                                      const dmrs_symbol_list&            pilots,
                                                      unsigned                           hop)
{
  compute_hop_submit(grid, port, pilots, hop, /*deferred=*/false);
  (void)compute_hop_finish(pilots);
}

void port_channel_estimator_average_impl::compute_hop_submit(const ocudu::resource_grid_reader& grid,
                                                             unsigned                           port,
                                                             const dmrs_symbol_list&            pilots,
                                                             unsigned                           hop,
                                                             bool                               deferred)
{
#if defined(OCUDU_CE_TIME)
  // The pre-stage window (pilot extraction from the resource grid, EPRE, LSE and CFO) is what a device-side pilot
  // extraction would take over, so it is measured even though it happens outside the estimation stage. Debug aid:
  // nothing is timed without the probe.
  const auto pre_stage_begin = std::chrono::steady_clock::now();
#endif
  unsigned nof_tx_layers = cfg_local.dmrs_pattern.size();
  ocudu_assert(
      nof_tx_layers <= MAX_LAYERS, "The number of Tx layers is {}, max {} supported.", nof_tx_layers, MAX_LAYERS);

  float beta_scaling = cfg_local.scaling;

  // Get the time-domain characteristics of the DM-RS pattern, common to all layers.
  //  - pattern_symbols: mask of OFDM symbols carrying DM-RS in the slot
  //  - first_symbol: first OFDM symbol carrying DM-RS in the current hop
  //  - last_symbol: last OFDM symbol carrying DM-RS in the current hop
  //  - nof_dmrs_symbols: number of OFDM symbols carrying DM-RS in the current hop.
  auto [pattern_symbols, first_symbol, last_symbol, nof_dmrs_symbols] = extract_common_pattern(cfg_local, hop);

  // Number of pilots in a single OFDM symbol (carrying DM-RS).
  unsigned nof_symbol_pilots = pilots.size().nof_subc;

  unsigned nof_lse_symbols = 1;
  if (td_interpolation_strategy != port_channel_estimator_td_interpolation_strategy::average) {
    nof_lse_symbols = nof_dmrs_symbols;
  }

  // Auxiliary buffers for pilot computations. Calling the setup_auxiliary_buffers function will resize
  // enlarged_pilots_lse, enlarged_filtered_pilots_lse and pilot_products, and will assign slices to the modular buffers
  // pilots_lse and filtered_pilots_lse.
  // The filtered pilots live in pending_hop: a device backend may complete the estimation stage after
  // this call returns, and the hop statistics read them (see pending_hop_state).
  static_re_measurement<cf_t, MAX_NOF_PILOTS_SYMBOL, MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS>& enlarged_filtered_pilots_lse =
      pending_hop.enlarged_filtered_pilots_lse;
  enlarged_filtered_pilots_lse.resize({.nof_subc = nof_symbol_pilots, .nof_symbols = nof_lse_symbols, .nof_slices = nof_tx_layers});
  pilots_lse.resize({.nof_subc = nof_symbol_pilots, .nof_symbols = nof_dmrs_symbols, .nof_slices = nof_tx_layers});

  setup_auxiliary_buffers(pilots_lse,
                          enlarged_pilots_lse,
                          filtered_pilots_lse,
                          enlarged_filtered_pilots_lse,
                          pilot_products,
                          fd_smoothing_strategy,
                          td_interpolation_strategy,
                          nof_tx_layers,
                          nof_dmrs_symbols,
                          nof_symbol_pilots);

  // We process layers in groups of two, since the DM-RS for layer 2n and layer 2n+1 are mapped onto the same REs.

  std::optional<float> cfo_hop = std::nullopt;

  // Select the storage for the estimated frequency-domain channel coefficients.
  re_measurement<cf_t>& freq_response = (hop == 0) ? dynamic_cast<re_measurement<cf_t>&>(freq_response_hop0)
                                                    : dynamic_cast<re_measurement<cf_t>&>(freq_response_hop1);

  // FD+TD estimation stage (default: FD smoothing + interpolation; the Metal 2D MMSE estimator overrides it).
  // The stage fills freq_response and filtered_pilots_lse.
  unsigned stage_hop_offset = 0;
  if (hop == 1) {
    stage_hop_offset = pilots.size().nof_symbols - nof_dmrs_symbols;
  }

  // Hop arguments, built BEFORE the extraction (batch S13-P2). Nothing in them depends on the received
  // pilots having been extracted: they carry hop geometry and references to buffers
  // setup_auxiliary_buffers() has already sized. Building them here is what lets the stage be asked -
  // before the extraction happens - whether it will build this hop's INPUTS on its own
  // (stage_produces_hop_inputs(), which reads the same geometry the stage does). \c cfo_hop is filled
  // below by whichever side estimates it.
  fd_td_estimation_stage_args stage_args{
      .grid                      = grid,
      .port                      = port,
      .slot                      = cfg_local.slot.count(),
      .pilots                    = pilots,
      .rx_pilots                 = rx_pilots,
      .dmrs_patterns             = cfg_local.dmrs_pattern,
      .pattern_symbols           = pattern_symbols,
      .first_symbol              = first_symbol,
      .last_symbol               = last_symbol,
      .nof_dmrs_symbols          = nof_dmrs_symbols,
      .nof_symbol_pilots         = nof_symbol_pilots,
      .hop                       = hop,
      .hop_offset                = stage_hop_offset,
      .beta_scaling              = beta_scaling,
      .cfo_hop                   = cfo_hop,
      .symbol_start_epochs       = symbol_start_epochs,
      .compensate_cfo_flag       = compensate_cfo,
      .scs                       = cfg_local.scs,
      .dc_position               = cfg_local.dc_position,
      .pilots_lse_view           = pilots_lse,
      .filtered_pilots_lse_view  = filtered_pilots_lse,
      .enlarged_filtered_pilots_lse = enlarged_filtered_pilots_lse,
      .freq_response             = freq_response,
      // Whether the caller collects this hop later, instead of completing it in the call that
      // submits it (see fd_td_estimation_stage_args::deferred).
      .deferred                  = deferred,
  };

  // The received DM-RS pilots of the hop: this pass extracts them - the device stages them, and the
  // statistics accumulate their power - UNLESS the stage builds them itself, where they already live
  // (a device lane: the extraction kernel reads the grid in place, and this extraction would be a read
  // of device-written memory whose host consumers the device has taken over - see
  // stage_produces_hop_inputs()). The read is reported through account_host_grid_read() only when it
  // happens, which is what makes the fallback routes visible rather than silent.
  //
  // It is extracted ONCE per hop, and the extraction is also what accumulates the hop's EPRE terms
  // (see extract_hop_rx_pilots()). Where it does not run, the statistic comes from the DEVICE's
  // reduction of the same sum instead - decided, exactly once per hop, in compute_hop_finish().
  pending_hop.host_inputs = false;
  if (!stage_produces_hop_inputs(stage_args)) {
    extract_hop_rx_pilots(grid, port, hop);
  }

  // The host pre-stage: the least-squares pilots, the pilot products and the CFO estimate that goes
  // with them. A stage that builds the pilots itself (a device backend, see
  // stage_produces_ls_pilots()) makes this a CPU step with no consumer - the buffer is overwritten
  // before any reader - so it is skipped and the CFO comes from the stage through account_hop_cfo().
  if (!stage_produces_ls_pilots(stage_args)) {
    cfo_hop = run_ls_pre_stage(stage_args);
    stage_args.cfo_hop = cfo_hop;
  }
  account_hop_cfo(cfo_hop);

  // Record what the hop statistics need before starting the stage: it may complete this hop much
  // later than it was submitted (see port_channel_estimator::submit()), and everything else they
  // read is either a member or is derived again from cfg_local. \c grid and \c port are kept for the
  // same reason: a hop whose inputs the stage was supposed to build and did not can still have its
  // pilots extracted, after the fact, from the same grid (see compute_hop_finish()).
  pending_hop.valid            = true;
  pending_hop.hop              = hop;
  pending_hop.nof_lse_symbols  = nof_lse_symbols;
  pending_hop.stage_hop_offset = stage_hop_offset;
  pending_hop.beta_scaling     = beta_scaling;
  pending_hop.grid             = &grid;
  pending_hop.port             = port;

#if defined(OCUDU_CE_TIME)
  stage_args.pre_stage_us =
      std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - pre_stage_begin).count();
#endif
  apply_fd_td_estimation_stage(stage_args);
}

void port_channel_estimator_average_impl::extract_hop_rx_pilots(const resource_grid_reader& grid,
                                                                unsigned                    port,
                                                                unsigned                    hop)
{
  // A hop's pilots are extracted once. The second caller is a fallback that found, after the fact,
  // that it needs them after all (see compute_hop_finish()), and the values it would read are the same
  // ones - the grid of this hop does not change while the hop is in flight.
  if (pending_hop.host_inputs) {
    return;
  }
  pending_hop.host_inputs = true;

  unsigned nof_tx_layers = cfg_local.dmrs_pattern.size();
  auto [pattern_symbols, first_symbol, last_symbol, nof_dmrs_symbols] = extract_common_pattern(cfg_local, hop);
  (void) pattern_symbols;

  // We process layers in groups of two, since the DM-RS for layer 2n and layer 2n+1 are mapped onto the same REs.
  unsigned grid_re_read = 0;
  for (unsigned i_layer = 0; i_layer < nof_tx_layers; i_layer += 2U) {
    ocudu_assert((hop == 0) || cfg_local.dmrs_pattern[i_layer].hopping_symbol_index.has_value(),
                 "Frequency hopping requested but not configured.");

    // Extract symbols from resource grid. The extraction reads the DM-RS PRB spans of every DM-RS
    // symbol out of the grid - which in a device lane is memory the DEVICE wrote - so the backend is
    // told how much was read (see account_host_grid_read()).
    const unsigned nof_hop_prb =
        ((hop == 0) ? cfg_local.dmrs_pattern[i_layer].rb_mask : cfg_local.dmrs_pattern[i_layer].rb_mask2).count();
    const unsigned nof_read_symb = extract_layer_hop_rx_pilots(rx_pilots, grid, port, cfg_local, hop, i_layer);
    grid_re_read += nof_read_symb * nof_hop_prb * NOF_SUBCARRIERS_PER_RB;

    unsigned i_cdm = i_layer / 2;
    for (unsigned i_dmrs = 0; i_dmrs != nof_dmrs_symbols; ++i_dmrs) {
      // Accumulated into the statistic TERM BY TERM, in the order the unconditional extraction used:
      // a local sum added once at the end would round differently, and the CPU lanes' EPRE has to stay
      // bit for bit what it was. The device route never runs this (the device reduces the same sum, in
      // its own order - see get_device_epre_sum()).
      epre += ocuduvec::average_power(rx_pilots.get_symbol(i_dmrs, i_cdm)) * rx_pilots.get_symbol(i_dmrs, i_cdm).size();
    }
  }
  account_host_grid_read(grid_re_read, grid.get_device_view().is_valid());
}

std::optional<float> port_channel_estimator_average_impl::run_ls_pre_stage(const fd_td_estimation_stage_args& args)
{
  unsigned nof_tx_layers = args.dmrs_patterns.size();
  unsigned hop_offset    = 0;
  if (args.hop == 1) {
    hop_offset = args.pilots.size().nof_symbols - args.nof_dmrs_symbols;
  }

  std::optional<float> cfo_hop = std::nullopt;
  for (unsigned i_layer = 0; i_layer < nof_tx_layers; i_layer += 2U) {
    unsigned stop_layer = (i_layer < nof_tx_layers - 1) ? i_layer + 2 : i_layer + 1;

    // Preprocess the pilots and compute the hop contribution to the CFO. Recall that this method updates pilot_products
    // and pilots_lse.
    std::optional<float> cfo_hop_cdm = preprocess_pilots_and_estimate_cfo(args.pilots,
                                                                         args.pattern_symbols,
                                                                         args.first_symbol,
                                                                         args.last_symbol,
                                                                         hop_offset,
                                                                         i_layer,
                                                                         stop_layer);
    if (cfo_hop_cdm.has_value()) {
      cfo_hop = evaluate_or(cfo_hop, cfo_hop_cdm.value(), std::plus(), cfo_hop_cdm.value());
    }
  }

  cfo_hop = transform_optional(cfo_hop, std::divides(), static_cast<float>(divide_ceil(nof_tx_layers, 2)));

  // Compensate the CFO. Recall that this method updates pilot_products and pilots_lse.
  compensate_cfo_and_accumulate(args.pilots, args.pattern_symbols, args.first_symbol, args.last_symbol, cfo_hop);
  return cfo_hop;
}

void port_channel_estimator_average_impl::account_hop_cfo(std::optional<float> cfo)
{
  pending_hop.cfo_hop = cfo;
  if (cfo.has_value()) {
    cfo_normalized = evaluate_or(cfo_normalized, *cfo, [](float a, float b) { return (a + b) / 2.0F; }, *cfo);
  }
}

bool port_channel_estimator_average_impl::compute_hop_finish(const dmrs_symbol_list& pilots)
{
  ocudu_assert(pending_hop.valid, "No hop is waiting to be completed.");
  pending_hop_state& st = pending_hop;

  // A stage that computes inline has already filled its outputs when it returned; one that
  // dispatched them to a device waits for them and unpacks them here. Everything below reads those
  // outputs, so a failed completion makes the statistics meaningless - the caller is told instead.
  const bool stage_ok = complete_fd_td_estimation_stage();

  auto [pattern_symbols, first_symbol, last_symbol, nof_dmrs_symbols] = extract_common_pattern(cfg_local, st.hop);
  (void) pattern_symbols; // the statistics read the pattern from cfg_local

  unsigned nof_tx_layers = cfg_local.dmrs_pattern.size();
  unsigned nof_lse_symbols = st.nof_lse_symbols;
  float    beta_scaling    = st.beta_scaling;
  std::optional<float>& cfo_hop = pending_hop.cfo_hop;

  // RSrp accumulation. The host walks the filtered pilot estimates it unpacked; a backend that
  // reduced the same sum where the estimates live hands it over instead (see
  // get_device_rsrp_sum()), which is what lets a fused lane stop reading the grid back for a
  // REPORTING value. Both routes accumulate the SAME quantity - the sum of |h|^2 over the hop's
  // DM-RS REs, times the same normalization - so the published rsrp does not depend on which one
  // ran, up to floating-point summation order.
  //
  // THE DIVISION IS GUARDED, because nof_lse_symbols is zero whenever the hop's LSE was built on the
  // device and the host unpacked nothing. The factor then came out as infinity, and a device-provided
  // sum of zero multiplied by it is NaN rather than zero -- which propagated into rsrp, then into the
  // rsrp average, then into min_noise_variance, and finally into the published noise variance as NaN.
  // The visible symptom was one reception in six failing to decode on one machine and none on another,
  // with an infinite SINR and a negative timing advance, while every device-side scalar probed normal.
  // Zero is the honest factor when the host has no symbols to normalize: the host loop it multiplies
  // is empty anyway, and the device route contributes nothing rather than infinity.
  const float power_normalization_factor = (nof_lse_symbols == 0)
                                               ? 0.0F
                                               : beta_scaling * beta_scaling * static_cast<float>(nof_dmrs_symbols) /
                                                     static_cast<float>(nof_lse_symbols);
  for (unsigned i_layer = 0; i_layer != nof_tx_layers; ++i_layer) {
    if (const std::optional<float> device_sum = get_device_rsrp_sum(i_layer); device_sum.has_value()) {
      rsrp[i_layer] += *device_sum * power_normalization_factor;
      if (std::getenv("OCUDU_CE_RSRP_ROUTE") != nullptr) {
        // WHERE THE RSRP TURNS INTO NaN (2026-11-01). The published rsrp is the only reporting value that
        // goes wrong on the failing receptions -- EPRE beside it stays correct -- so the question is which of
        // the two routes fed it and what the two multiplicands were. Printed per layer and per route rather
        // than once, because a single hop can take both.
        std::fprintf(stderr, "[rsrp_route] device layer=%u dev_sum=%.9e factor=%.9e product=%.9e\n", i_layer,
                     static_cast<double>(*device_sum), static_cast<double>(power_normalization_factor),
                     static_cast<double>(*device_sum) * static_cast<double>(power_normalization_factor));
      }
      continue;
    }
    for (unsigned i_symbol = 0; i_symbol != nof_lse_symbols; ++i_symbol) {
      float avg = ocuduvec::average_power(filtered_pilots_lse.get_symbol(i_symbol, i_layer)) *
                  filtered_pilots_lse.get_symbol(i_symbol, i_layer).size();
      rsrp[i_layer] += avg * power_normalization_factor;
      if (std::getenv("OCUDU_CE_RSRP_ROUTE") != nullptr) {
        std::fprintf(stderr, "[rsrp_route] host layer=%u symbol=%u avg=%.9e factor=%.9e product=%.9e\n", i_layer,
                     i_symbol, static_cast<double>(avg), static_cast<double>(power_normalization_factor),
                     static_cast<double>(avg) * static_cast<double>(power_normalization_factor));
      }
    }
  }
  if (std::getenv("OCUDU_CE_RSRP_ROUTE") != nullptr) {
    std::fprintf(stderr, "[rsrp_route] context layers=%u lse_symbols=%u dmrs_symbols=%u beta=%.9e factor=%.9e\n",
                 nof_tx_layers, nof_lse_symbols, nof_dmrs_symbols, static_cast<double>(beta_scaling),
                 static_cast<double>(power_normalization_factor));
  }

  // ---- The hop's EPRE contribution and the pilots the host may still need ------------------------
  // The received pilots are the input of two statistics: the EPRE sum, which the host accumulated
  // symbol by symbol as it extracted them (compute_hop_submit()), and the classical noise estimate
  // below. On a hop whose pilots the DEVICE built (stage_produces_hop_inputs()) the host holds neither
  // the pilots nor, usually, any need for them: the device reduces the EPRE sum from the array it
  // built (get_device_epre_sum()) and publishes the noise variance the receiver scales its soft bits
  // with. When either of those is missing - a device stage that did not run, a geometry it refused, an
  // older metallib, a knobs combination that keeps one of them on the host - this falls back to the
  // extraction the host would have made in the first place: same grid, same values, after the fact, and
  // REPORTED as the host read it is (see account_host_grid_read()), so the routes that still need it
  // stay visible instead of silently costing nothing.
  const bool need_host_noise = (get_device_noise_variance() == nullptr);
  if (!st.host_inputs) {
    // The host did not extract this hop's pilots: the statistic comes from the device's reduction of
    // the same sum - unless the classical noise estimate below needs the pilots anyway, in which case
    // the extraction runs here (after the fact, from the same grid) and contributes the terms itself.
    const std::optional<float> device_sum = get_device_epre_sum();
    if (device_sum.has_value() && !need_host_noise) {
      epre += *device_sum;
    } else if (st.grid != nullptr) {
      extract_hop_rx_pilots(*st.grid, st.port, st.hop);
    }
  }

  // Estimate the noise variance: only when no device backend reduced one for this hop (the device's
  // value replaces whatever is accumulated here - see do_finish() - so running this on those hops would
  // be host work whose result is discarded, over pilots the host may not even hold).
  if (need_host_noise) {
    for (unsigned i_layer = 0; i_layer < nof_tx_layers; i_layer += 2U) {
      const layer_dmrs_pattern& pattern = cfg_local.dmrs_pattern[i_layer];

      unsigned stop_layer = (i_layer < nof_tx_layers - 1) ? i_layer + 2 : i_layer + 1;

      noise_var += ocudu::estimate_noise(pilots,
                                         rx_pilots,
                                         filtered_pilots_lse,
                                         beta_scaling,
                                         pattern.symbols,
                                         cfo_hop,
                                         symbol_start_epochs,
                                         compensate_cfo,
                                         first_symbol,
                                         last_symbol,
                                         st.stage_hop_offset,
                                         i_layer,
                                         stop_layer);
    }
  }

  // The hop's time alignment: the device's when a backend produced it where the estimates already
  // live (see get_device_ta_seconds()), the host's own estimator otherwise. Both accumulate the SAME
  // quantity - the hop's alignment in seconds - so what is published does not depend on which one ran,
  // up to the resolution each side resolves, which the device stage derives with the host's formula.
  if (const std::optional<float> device_ta = get_device_ta_seconds(); device_ta.has_value()) {
    time_alignment_s += *device_ta;
  } else {
    time_alignment_s +=
        estimate_time_alignment(filtered_pilots_lse, cfg_local.dmrs_pattern.front(), st.hop, cfg_local.scs, *ta_estimator);
  }

  pending_hop.valid = false;
  return stage_ok;
}

std::optional<float> port_channel_estimator_average_impl::preprocess_pilots_and_estimate_cfo(
    const dmrs_symbol_list&                   pilots,
    const bounded_bitset<MAX_NSYMB_PER_SLOT>& dmrs_mask,
    unsigned                                  first_hop_symbol,
    unsigned                                  last_hop_symbol,
    unsigned                                  hop_offset,
    unsigned                                  start_layer,
    unsigned                                  stop_layer)
{
  ocudu_assert((stop_layer == start_layer + 1) || (stop_layer == start_layer + 2),
               "Layers must be processed either independently on in pairs, required {{{}, ..., {}}}.",
               start_layer,
               stop_layer - 1);
  bool need_average = (stop_layer - start_layer > 1);

  unsigned i_cdm = start_layer / 2;

  // Number of OFDM symbols carrying DM-RS in the current hop.
  unsigned nof_dmrs_symbols = dmrs_mask.slice(first_hop_symbol, last_hop_symbol).count();

  for (unsigned i_layer = start_layer; i_layer != stop_layer; ++i_layer) {
    // Match received and transmitted pilots in the first DM-RS symbol.
    ocuduvec::prod_conj(
        pilots_lse.get_symbol(0, i_layer), rx_pilots.get_symbol(0, i_cdm), pilots.get_symbol(hop_offset, i_layer));
  }

  if (nof_dmrs_symbols == 1) {
    if (need_average) {
      average_pairs(pilots_lse);
    }
    return std::nullopt;
  }

  // If we have more than one DM-RS symbol, we can estimate the CFO.
  unsigned i_dmrs_0 = dmrs_mask.find_lowest(first_hop_symbol, last_hop_symbol);
  unsigned i_dmrs_1 = dmrs_mask.find_lowest(i_dmrs_0 + 1, dmrs_mask.size());

  cf_t noisy_phase_acc = 0;

  for (unsigned i_layer = start_layer; i_layer != stop_layer; ++i_layer) {
    // Select destination of temporary pilots LSE.
    span<cf_t> temp_pilot_products = pilot_products.get_slice(i_layer);
    if (td_interpolation_strategy != port_channel_estimator_td_interpolation_strategy::average) {
      temp_pilot_products = pilots_lse.get_symbol(1, i_layer);
    }

    // Match received and transmitted pilots in the second DM-RS symbol.
    ocuduvec::prod_conj(
        temp_pilot_products, rx_pilots.get_symbol(1, i_cdm), pilots.get_symbol(hop_offset + 1, i_layer));

    noisy_phase_acc += ocuduvec::dot_prod(temp_pilot_products, pilots_lse.get_symbol(0, i_layer));
  }

  float noisy_phase = std::arg(noisy_phase_acc);
  float cfo         = noisy_phase / TWOPI / (symbol_start_epochs[i_dmrs_1] - symbol_start_epochs[i_dmrs_0]);

  return cfo;
}

void port_channel_estimator_average_impl::compensate_cfo_and_accumulate(
    const dmrs_symbol_list&                   pilots,
    const bounded_bitset<MAX_NSYMB_PER_SLOT>& dmrs_mask,
    unsigned                                  first_hop_symbol,
    unsigned                                  last_hop_symbol,
    std::optional<float>                      cfo)
{
  if (!cfo.has_value()) {
    // Nothing to do.
    return;
  }

  unsigned nof_layers = pilots.size().nof_slices;

  // If CFO has value, then there are at least 2 OFDM symbols carrying DM-RS.
  unsigned i_dmrs_0 = dmrs_mask.find_lowest(first_hop_symbol, last_hop_symbol);
  unsigned i_dmrs_1 = dmrs_mask.find_lowest(i_dmrs_0 + 1, dmrs_mask.size());

  for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
    // Select destination of temporary pilots LSE.
    span<cf_t> temp_pilot_products = pilot_products.get_slice(i_layer);
    if (td_interpolation_strategy != port_channel_estimator_td_interpolation_strategy::average) {
      temp_pilot_products = pilots_lse.get_symbol(1, i_layer);
    }

    if (compensate_cfo && cfo.has_value()) {
      ocuduvec::sc_prod(pilots_lse.get_symbol(0, i_layer),
                        pilots_lse.get_symbol(0, i_layer),
                        std::polar(1.0F, -TWOPI * symbol_start_epochs[i_dmrs_0] * cfo.value()));
      ocuduvec::sc_prod(temp_pilot_products,
                        temp_pilot_products,
                        std::polar(1.0F, -TWOPI * symbol_start_epochs[i_dmrs_1] * cfo.value()));
    }

    if (td_interpolation_strategy == port_channel_estimator_td_interpolation_strategy::average) {
      ocuduvec::add(pilots_lse.get_symbol(0, i_layer), temp_pilot_products, pilots_lse.get_symbol(0, i_layer));
    }
  }

  unsigned hop_offset = dmrs_mask.slice(0, first_hop_symbol).count();

  // For each DM-RS symbol in the hop, compensate the CFO and combine with the previous DM-RS symbols.
  auto combine_pilots = [&, i_dmrs = 2](size_t i_symbol) mutable {
    for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
      unsigned i_cdm = i_layer / 2;

      // Select destination of temporary pilots LSE.
      span<cf_t> temp_pilot_products = pilot_products.get_slice(i_layer);
      if (td_interpolation_strategy != port_channel_estimator_td_interpolation_strategy::average) {
        temp_pilot_products = pilots_lse.get_symbol(i_dmrs, i_layer);
      }

      ocuduvec::prod_conj(
          temp_pilot_products, rx_pilots.get_symbol(i_dmrs, i_cdm), pilots.get_symbol(hop_offset + i_dmrs, i_layer));
      if (compensate_cfo && cfo.has_value()) {
        ocuduvec::sc_prod(temp_pilot_products,
                          temp_pilot_products,
                          std::polar(1.0F, -TWOPI * symbol_start_epochs[i_symbol] * cfo.value()));
      }

      if (td_interpolation_strategy == port_channel_estimator_td_interpolation_strategy::average) {
        ocuduvec::add(pilots_lse.get_symbol(0, i_layer), temp_pilot_products, pilots_lse.get_symbol(0, i_layer));
      }
    }
    ++i_dmrs;
  };

  dmrs_mask.for_each(i_dmrs_1 + 1, last_hop_symbol, combine_pilots);

  if (nof_layers > 1) {
    average_pairs(pilots_lse);
  }
}

void port_channel_estimator_average_impl::initialize_symbol_start_epochs(cyclic_prefix cp, subcarrier_spacing scs)
{
  unsigned nof_symbols_slot = get_nsymb_per_slot(cp);
  symbol_start_epochs       = span<float>(aux_symbol_start_epochs).first(nof_symbols_slot);

  // Compute cumulative duration of CPs.
  symbol_start_epochs[0] = cp.get_length(0, scs).to_seconds() * scs_to_khz(scs) * 1000;
  for (unsigned i_cp = 1; i_cp != nof_symbols_slot; ++i_cp) {
    symbol_start_epochs[i_cp] =
        symbol_start_epochs[i_cp - 1] + cp.get_length(i_cp, scs).to_seconds() * scs_to_khz(scs) * 1000 + 1.0F;
  }
}

void port_channel_estimator_average_impl::apply_td_domain_strategy(span<cbf16_t>                     estimated_rg,
                                                                   const symbol_slot_mask&           dmrs_mask,
                                                                   const re_measurement<const cf_t>& freq_response_dmrs,
                                                                   unsigned                          hop_first_symbol,
                                                                   unsigned                          hop_last_symbol,
                                                                   unsigned                          i_symbol,
                                                                   unsigned                          i_layer) const
{
  // If the time-domain strategy is average, skip all interpolation.
  if (td_interpolation_strategy == port_channel_estimator_td_interpolation_strategy::average) {
    ocuduvec::convert(estimated_rg, freq_response_dmrs.get_symbol(0, i_layer));
    return;
  }

  // Deduce number of DM-RS symbols.
  unsigned nof_dmrs_symbols = freq_response_dmrs.size().nof_symbols;
  // Find nearest DM-RS symbol before this symbol within the hop.
  int dmrs_symbol_before = dmrs_mask.find_highest(hop_first_symbol, i_symbol);
  // Find nearest DM-RS symbol after this symbol.
  int dmrs_symbol_after = dmrs_mask.find_lowest(i_symbol, hop_last_symbol);

  // No DM-RS symbol is earlier, select the first DM-RS symbol.
  if (dmrs_symbol_before == -1) {
    // Search a second DM-RS symbol.
    int second_dmrs_symbol = dmrs_mask.find_lowest(dmrs_symbol_after + 1, hop_last_symbol);

    // If there is no other DM-RS symbol, then use the same estimated channel.
    if (second_dmrs_symbol == -1) {
      ocuduvec::convert(estimated_rg, freq_response_dmrs.get_symbol(0, i_layer));
      return;
    }

    // Otherwise, interpolate between the two first OFDM symbols containing DM-RS.
    dmrs_symbol_before = dmrs_symbol_after;
    dmrs_symbol_after  = second_dmrs_symbol;
  }

  // No DM-RS symbol is after, select the last DM-RS symbol.
  if (dmrs_symbol_after == -1) {
    // Search a second last DM-RS symbol.
    int second_last_dmrs_symbol = dmrs_mask.find_highest(hop_first_symbol, dmrs_symbol_before);

    // If there is no other DM-RS symbol, then use the same estimated channel.
    if (second_last_dmrs_symbol == -1) {
      ocuduvec::convert(estimated_rg, freq_response_dmrs.get_symbol(nof_dmrs_symbols - 1, i_layer));
      return;
    }

    // Otherwise, interpolate between the two last OFDM symbols containing DM-RS.
    dmrs_symbol_after  = dmrs_symbol_before;
    dmrs_symbol_before = second_last_dmrs_symbol;
  }

  // Interpolate between OFDM symbols that contain DM-RS.
  int      diff_dmrs_before = static_cast<int>(i_symbol) - dmrs_symbol_before;
  float    weight = static_cast<float>(diff_dmrs_before) / static_cast<float>(dmrs_symbol_after - dmrs_symbol_before);
  unsigned i_dmrs_symbol = dmrs_mask.slice(hop_first_symbol, dmrs_symbol_before).count();

  simd_vector_interpolate(estimated_rg,
                          freq_response_dmrs.get_symbol(i_dmrs_symbol, i_layer),
                          freq_response_dmrs.get_symbol(i_dmrs_symbol + 1, i_layer),
                          weight);
}

static std::tuple<const bounded_bitset<MAX_NSYMB_PER_SLOT>&, unsigned, unsigned, unsigned>
extract_common_pattern(const port_channel_estimator::configuration& cfg, unsigned hop)
{
  const port_channel_estimator::layer_dmrs_pattern& pattern = cfg.dmrs_pattern[0];

  unsigned first_symbol = ((hop == 1) && pattern.hopping_symbol_index.has_value())
                              ? pattern.hopping_symbol_index.value()
                              : cfg.first_symbol;
  unsigned last_symbol = ((hop == 0) && pattern.hopping_symbol_index.has_value()) ? pattern.hopping_symbol_index.value()
                                                                                  : cfg.first_symbol + cfg.nof_symbols;

  unsigned nof_dmrs_symbols = pattern.symbols.slice(first_symbol, last_symbol).count();
  ocudu_assert(nof_dmrs_symbols != 0, "No DM-RS symbols were found.");

  return {pattern.symbols, first_symbol, last_symbol, nof_dmrs_symbols};
}

static void setup_auxiliary_buffers(
    modular_re_measurement<cf_t, port_channel_estimator_average_impl::MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS>& pilots_lse,
    static_re_measurement<cf_t,
                          port_channel_estimator_average_impl::MAX_NOF_PILOTS_SYMBOL,
                          port_channel_estimator_average_impl::MAX_NOF_DMRS_SYMBOLS,
                          MAX_LAYERS>& enlarged_pilots_lse,
    modular_re_measurement<cf_t, port_channel_estimator_average_impl::MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS>&
                                                       filtered_pilots_lse,
    static_re_measurement<cf_t,
                          port_channel_estimator_average_impl::MAX_NOF_PILOTS_SYMBOL,
                          port_channel_estimator_average_impl::MAX_NOF_DMRS_SYMBOLS,
                          MAX_LAYERS>&                 enlarged_filtered_pilots_lse,
    static_re_buffer<MAX_LAYERS, MAX_NOF_SUBCARRIERS>& pilot_products,
    port_channel_estimator_fd_smoothing_strategy       fd_smoothing_strategy,
    port_channel_estimator_td_interpolation_strategy   td_interpolation_strategy,
    unsigned                                           nof_tx_layers,
    unsigned                                           nof_dmrs_symbols,
    unsigned                                           nof_symbol_pilots)
{
  unsigned nof_lse_symbols = 1;
  if (td_interpolation_strategy != port_channel_estimator_td_interpolation_strategy::average) {
    nof_lse_symbols = nof_dmrs_symbols;
  }

  pilots_lse.resize({.nof_subc = nof_symbol_pilots, .nof_symbols = nof_dmrs_symbols, .nof_slices = nof_tx_layers});
  pilot_products.resize(nof_tx_layers, nof_symbol_pilots);

  if (fd_smoothing_strategy == port_channel_estimator_fd_smoothing_strategy::filter) {
    enlarged_pilots_lse.resize({.nof_subc    = nof_symbol_pilots + 2 * MAX_V_PILOTS,
                                .nof_symbols = nof_lse_symbols,
                                .nof_slices  = nof_tx_layers});
    enlarged_filtered_pilots_lse.resize({.nof_subc    = nof_symbol_pilots + 2 * MAX_V_PILOTS,
                                         .nof_symbols = nof_lse_symbols,
                                         .nof_slices  = nof_tx_layers});

    pilots_lse.assign(enlarged_pilots_lse, MAX_V_PILOTS, nof_symbol_pilots);
    filtered_pilots_lse.assign(enlarged_filtered_pilots_lse, MAX_V_PILOTS, nof_symbol_pilots);
  } else {
    // Enlarging is only necessary with the filter smoothing strategy.
    enlarged_pilots_lse.resize(
        {.nof_subc = nof_symbol_pilots, .nof_symbols = nof_lse_symbols, .nof_slices = nof_tx_layers});
    enlarged_filtered_pilots_lse.resize(
        {.nof_subc = nof_symbol_pilots, .nof_symbols = nof_lse_symbols, .nof_slices = nof_tx_layers});
    pilots_lse.assign(enlarged_pilots_lse);
    filtered_pilots_lse.assign(enlarged_filtered_pilots_lse);
  }
}

static void average_pairs(re_measurement<cf_t>& values)
{
  unsigned nof_slices  = values.size().nof_slices;
  unsigned nof_values  = values.size().nof_subc;
  unsigned nof_symbols = values.size().nof_symbols;

  for (unsigned i_slice = 0; i_slice != nof_slices; ++i_slice) {
    for (unsigned i_symbol = 0; i_symbol != nof_symbols; ++i_symbol) {
      span<cf_t> values_local = values.get_symbol(i_symbol, i_slice);
      for (unsigned i_value = 0; i_value < nof_values; i_value += 2) {
        cf_t av = (values_local[i_value] + values_local[i_value + 1]) / 2.0F;

        values_local[i_value]     = av;
        values_local[i_value + 1] = av;
      }
      // If there are an odd number of values, the last one is left unchanged.
    }
  }
}


__attribute__((noinline))
static void
simd_vector_interpolate(span<cbf16_t> out, span<const cf_t> first, span<const cf_t> second, float weight)
{
  unsigned size = out.size();
  ocudu_assert(size == first.size(), "Invalid size.");
  ocudu_assert(size == second.size(), "Invalid size.");

  unsigned i = 0;
#if OCUDU_SIMD_CF_SIZE
  for (unsigned end = (size / OCUDU_SIMD_CF_SIZE) * OCUDU_SIMD_CF_SIZE; i != end; i += OCUDU_SIMD_CF_SIZE) {
    // Load inputs.
    simd_f_t first_0  = ocudu_simd_f_loadu(reinterpret_cast<const float*>(&first[i]));
    simd_f_t first_1  = ocudu_simd_f_loadu(reinterpret_cast<const float*>(&first[i + OCUDU_SIMD_CF_SIZE / 2]));
    simd_f_t second_0 = ocudu_simd_f_loadu(reinterpret_cast<const float*>(&second[i]));
    simd_f_t second_1 = ocudu_simd_f_loadu(reinterpret_cast<const float*>(&second[i + OCUDU_SIMD_CF_SIZE / 2]));

    // Calculate result.
    simd_f_t result_0 = ocudu_simd_f_fma(first_0, ocudu_simd_f_sub(second_0, first_0), ocudu_simd_f_set1(weight));
    simd_f_t result_1 = ocudu_simd_f_fma(first_1, ocudu_simd_f_sub(second_1, first_1), ocudu_simd_f_set1(weight));

    // Store result.
    ocudu_simd_bf16_storeu(reinterpret_cast<bf16_t*>(&out[i]), result_0, result_1);
  }
#endif // OCUDU_SIMD_CF_SIZE

  for (; i != size; ++i) {
    out[i] = to_cbf16(first[i] + (second[i] - first[i]) * weight);
  }
}


void port_channel_estimator_average_impl::apply_fd_td_estimation_stage_classical(fd_td_estimation_stage_args& args)
{
  unsigned nof_tx_layers = args.dmrs_patterns.size();
  unsigned nof_lse_symbols = 1;
  if (td_interpolation_strategy != port_channel_estimator_td_interpolation_strategy::average) {
    nof_lse_symbols = args.nof_dmrs_symbols;
  }

  args.freq_response.resize(
      {.nof_subc    = static_cast<unsigned>(args.dmrs_patterns.front().rb_mask.count() * NOF_SUBCARRIERS_PER_RB),
       .nof_symbols = nof_lse_symbols,
       .nof_slices  = nof_tx_layers});

  // Process pilot estimates in the frequency domain for each layer.
  for (unsigned i_layer = 0; i_layer != nof_tx_layers; ++i_layer) {
    const layer_dmrs_pattern& pattern = args.dmrs_patterns[i_layer];

    // Select hop resource block mask.
    const auto& hop_rb_mask = (args.hop == 0) ? pattern.rb_mask : pattern.rb_mask2;

    // Prepare frequency domain interpolation.
    interpolator::configuration interpolator_cfg = configure_interpolator(pattern.re_pattern);

    // Calculate total scaling accounting for the symbol accumulation and the DM-RS-to-data gain.
    float total_scaling = 1.0F / args.beta_scaling;
    if (td_interpolation_strategy == port_channel_estimator_td_interpolation_strategy::average) {
      total_scaling /= static_cast<float>(args.nof_dmrs_symbols);
    }

    // Apply frequency domain processing.
    for (unsigned i_symbol = 0; i_symbol != nof_lse_symbols; ++i_symbol) {
      ocuduvec::sc_prod(args.pilots_lse_view.get_symbol(i_symbol, i_layer),
                        args.pilots_lse_view.get_symbol(i_symbol, i_layer),
                        total_scaling);

      // Apply a smoothing strategy to remove some noise ("high-time" components). Note that pilots_lse and
      // filtered_pilots_lse have some empty space at both sides, which we include with the enlarged version.
      apply_fd_smoothing(args.enlarged_filtered_pilots_lse.get_symbol(i_symbol, i_layer),
                         enlarged_pilots_lse.get_symbol(i_symbol, i_layer),
                         hop_rb_mask.count(),
                         interpolator_cfg.stride,
                         fd_smoothing_strategy);

      // Interpolate frequency response for this symbol.
      freq_interpolator->interpolate(args.freq_response.get_symbol(i_symbol, i_layer),
                                     args.filtered_pilots_lse_view.get_symbol(i_symbol, i_layer),
                                     interpolator_cfg);
    }
  }
}

