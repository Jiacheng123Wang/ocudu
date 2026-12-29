// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief Channel equalizer interface.

#pragma once

#include "ocudu/adt/complex.h"
#include "ocudu/adt/span.h"
#include "ocudu/phy/support/re_buffer.h"
#include "ocudu/phy/upper/equalization/channel_equalizer_device_grid.h"
#include "ocudu/phy/upper/log_likelihood_ratio.h"
#include "ocudu/ran/sch/modulation_scheme.h"

#include <cstddef>
#include <optional>

namespace ocudu {

/// \brief Channel equalizer interface.
///
/// The channel equalizer mitigates the radio propagation channel effects. Also, it reverts the layer mapping described
/// by TS38.211 Section 6.3.1.3.
class channel_equalizer
{
public:
  /// \brief Interface for the list of channel estimates.
  class ch_est_list
  {
  public:
    /// Default destructor.
    virtual ~ch_est_list() = default;

    /// Gets a read-only channel given a receive port and layer indices.
    virtual span<const cbf16_t> get_channel(unsigned i_rx_port, unsigned i_layer) const = 0;

    /// Gets the number of resource elements.
    virtual unsigned get_nof_re() const = 0;

    /// Gets the number of receive ports.
    virtual unsigned get_nof_rx_ports() const = 0;

    /// Gets the number of transmit layers.
    virtual unsigned get_nof_tx_layers() const = 0;

    /// \brief Device-resident storage of the estimates of one receive port.
    ///
    /// The coefficients of every transmission layer of one OFDM symbol live in a single backend
    /// buffer - typically the one the channel estimator produced them in - starting at \c offset
    /// elements from \c base, \c layer_stride elements apart. A GPU backend binds that buffer
    /// instead of gathering the coefficients into its own staging, so the estimates are read where
    /// they were produced and never travel through host memory.
    struct device_slice {
      /// Buffer base, as wrapped by the stage that owns it.
      const void* base = nullptr;
      /// First coefficient of the first layer, in \c cbf16_t elements from \c base.
      std::size_t offset = 0;
      /// Number of coefficients between two consecutive layers.
      unsigned layer_stride = 0;
      /// Number of layers the slice holds.
      unsigned nof_layers = 0;
      /// \brief Device address of this port's noise variance, or nullptr when the host owns it.
      ///
      /// The value the producer publishes to the host may lag behind the device one - keeping it in
      /// sync costs a synchronization the receiving chain does not want - so a backend that reads
      /// the estimates off the device reads this instead.
      const float* noise_var = nullptr;
    };

    /// \brief Gets the device-resident storage of one receive port, if there is one.
    ///
    /// \note The default implementation reports "not available": a list that gathers the
    /// coefficients into host memory, or a backend that reads them from there, is unaffected.
    virtual std::optional<device_slice> get_device_slice(unsigned /*i_rx_port*/) const
    {
      return std::nullopt;
    }
  };

  /// Default destructor.
  virtual ~channel_equalizer() = default;

  /// Determines if the dimensions and algorithm are valid.
  virtual bool is_supported(unsigned nof_ports, unsigned nof_layers) = 0;

  /// \brief True when this backend reads the channel estimates and their noise variances from the
  /// device buffers that produced them, for the given topology.
  ///
  /// The producer of device-resident estimates is not required to keep host copies up to date, so a
  /// caller offers them - and skips the host copies it would otherwise pass - only to a backend that
  /// reports this. The default implementation reports "no": a backend that reads the estimates from
  /// host memory keeps working unchanged.
  virtual bool consumes_device_estimates(unsigned /*nof_ports*/, unsigned /*nof_layers*/) const { return false; }

  /// \brief Equalizes the MIMO channel and combines Tx&ndash;Rx paths.
  ///
  /// For each transmit layer, the contributions of all receive ports are combined with weights obtained from the
  /// estimated channel coefficients. The variance of the point-to-point equivalent noise perturbing each modulated
  /// symbol is also estimated.
  ///
  /// Also, it reverts the layer mapping described by TS38.211 Section 6.3.1.3.
  ///
  /// \param[out] eq_symbols          Equalized modulation symbols.
  /// \param[out] eq_noise_vars       Post-equalization noise variances.
  /// \param[in]  ch_symbols          Channel symbols, i.e., complex samples organized by receive port.
  /// \param[in]  ch_estimates        Channel estimation coefficients, indexed by receive port and transmission layer.
  /// \param[in]  noise_var_estimates Noise variance estimation for each receive port.
  /// \param[in]  tx_scaling          Transmission gain scaling factor.
  /// \note The sizes of \c eq_symbols, \c eq_noise_vars, \c ch_symbols and \c noise_var_estimates must be consistent
  /// with the \c ch_estimates channel dimensions.
  /// \warning If, for a given transmitted RE, the combined channel across all paths results in a non-normal value
  /// (zero, infinity or NaN), the corresponding equalized modulation RE and equalized noise variance will be set to
  /// zero and infinity, respectively.
  /// \warning If the \c noise_var_estimates noise variances have ill-formed values (zero, negative, infinity or NaN),
  /// the corresponding equalized modulation REs and equalized noise variances will be set to zero and infinity,
  /// respectively.
  virtual void equalize(span<cf_t>                       eq_symbols,
                        span<float>                      eq_noise_vars,
                        const re_buffer_reader<cbf16_t>& ch_symbols,
                        const ch_est_list&               ch_estimates,
                        span<const float>                noise_var_estimates,
                        float                            tx_scaling) = 0;

  /// \name Deferred (fused) chain hooks.
  ///
  /// A GPU backend can keep the equalization of one symbol and the demodulation that consumes its
  /// output in a single command buffer, which removes the per-stage synchronization wait (each
  /// wait costs ~0.1 ms, and the PUSCH chain performs ~22 of them per slot). These hooks let the
  /// caller use that path. Every default implementation keeps the classic synchronous behaviour,
  /// so existing (CPU) backends are unaffected.
  ///@{

  /// \brief Submits the equalization of one symbol without waiting for the result.
  ///
  /// \param[in,out] eq_symbols      Equalized symbols, layout [RE][layer], written by the call.
  /// \param[out]    eq_noise_vars   Post-equalization noise variances, layout [RE][layer].
  /// \param[in]     ch_symbols      Received symbols per port.
  /// \param[in]     ch_estimates    Channel estimates per port and layer.
  /// \param[in]     noise_var_estimates Noise variance estimates per receive port.
  /// \param[in]     tx_scaling      Transmission gain scaling factor.
  /// \note The outputs are only valid after wait(). Backends whose supports_deferred_chain()
  ///       returns false execute synchronously, i.e. exactly like equalize().
  virtual void submit(span<cf_t>                       eq_symbols,
                      span<float>                      eq_noise_vars,
                      const re_buffer_reader<cbf16_t>& ch_symbols,
                      const ch_est_list&               ch_estimates,
                      span<const float>                noise_var_estimates,
                      float                            tx_scaling)
  {
    equalize(eq_symbols, eq_noise_vars, ch_symbols, ch_estimates, noise_var_estimates, tx_scaling);
  }

  /// \brief One symbol of a group submitted through submit_group() (same arguments as submit()).
  struct group_symbol {
    span<cf_t>                       eq_symbols;
    span<float>                      eq_noise_vars;
    const re_buffer_reader<cbf16_t>* ch_symbols;
    const ch_est_list*               ch_estimates;
    span<const float>                noise_var_estimates;
    float                            tx_scaling;
  };

  /// \name Fused equalization and demapping (one dispatch, the intermediates never reach memory).
  ///
  /// The consumer of the equalization is the demapper, and the two stages are one dispatch apart: a
  /// backend that already keeps both on the device can compute the LLRs where the equalized symbol is
  /// produced, which removes the intermediate buffers, the second dispatch AND the second stage's
  /// read of them. The pair below is that route: a caller asks supports_fused_demapping() and, when
  /// the answer is yes, submits the symbol through submit_fused() instead of equalizing it and
  /// demapping it separately.
  ///
  /// \note The two are an ALL-OR-NOTHING pair. A caller that took the fused route must not demap that
  ///       symbol again - the LLRs are already in its destination - so the predicate is the contract,
  ///       and it must be a property of the backend and of the shape, never of the values.
  ///@{

  /// \brief True when submit_fused() produces the LLRs of \p mod for a topology of \p nof_ports
  /// receive ports and \p nof_layers transmission layers.
  ///
  /// The topology is part of the question because a backend may route different shapes to different
  /// engines (the Metal equalizer is a composite over the CPU one): the fused route needs the engine
  /// that owns the fused kernel to be the one this shape is served by.
  ///
  /// The default reports "no", so every existing backend keeps the two-stage route and a caller that
  /// asks is never handed a fused route it cannot serve.
  virtual bool supports_fused_demapping(modulation_scheme mod, unsigned nof_ports, unsigned nof_layers) const
  {
    (void)mod;
    (void)nof_ports;
    (void)nof_layers;
    return false;
  }

  /// \brief Submits the equalization of one symbol AND the soft bits of \p mod, in one dispatch.
  ///
  /// \param[out] llrs               Soft bits of the symbol: \c nof_re * Qm of them, laid out
  ///                                RE-major (the \c Qm bits of resource element \c re at
  ///                                <tt>llrs[re * Qm + b]</tt>), exactly as the demapper would write
  ///                                them there. The backend reaches the later symbols of the same
  ///                                group through the distance between two consecutive destinations,
  ///                                so the caller's per-symbol slots must be uniformly strided.
  /// \param[out] eq_noise_vars      Post-equalization noise variances, the layout equalize()
  ///                                documents. A fused backend writes them: they are the input of the
  ///                                caller's post-equalization SINR reduction, which is a reported
  ///                                statistic of the receiving chain and not something a fused route
  ///                                may silently stop producing.
  /// \param[in]  eq_symbols         Equalized symbols, the layout equalize() documents. A backend that
  ///                                fuses the demapping does NOT write them (it produces the soft bits
  ///                                where the equalized symbol is computed), so the caller must not
  ///                                read them after a fused submit.
  /// \note Everything else matches submit().
  virtual void submit_fused(span<log_likelihood_ratio>       llrs,
                            span<cf_t>                       eq_symbols,
                            span<float>                      eq_noise_vars,
                            const re_buffer_reader<cbf16_t>& ch_symbols,
                            const ch_est_list&               ch_estimates,
                            span<const float>                noise_var_estimates,
                            float                            tx_scaling,
                            modulation_scheme                mod)
  {
    // Benign default: the two-stage shape. A backend that reports false is never asked, and this
    // keeps the classic route's behaviour (the equalization) rather than leaving the outputs blank.
    (void)llrs;
    (void)mod;
    submit(eq_symbols, eq_noise_vars, ch_symbols, ch_estimates, noise_var_estimates, tx_scaling);
  }
  ///@}

  /// \brief Submits the equalization of a whole group of symbols without waiting.
  ///
  /// A GPU backend uses one call to encode the group as a few dispatches instead of one per symbol
  /// (the symbols of a group do not all share a geometry: a symbol carrying DM-RS has fewer active
  /// RE than a data-only one, so a backend may split the group accordingly). The default
  /// implementation is exactly the sequence of submit() calls that it replaces, so a backend that
  /// does not override it keeps its per-symbol behaviour.
  ///
  /// \note As for submit(), the outputs are only valid after wait().
  virtual void submit_group(span<const group_symbol> group)
  {
    for (const group_symbol& symbol : group) {
      submit(symbol.eq_symbols,
             symbol.eq_noise_vars,
             *symbol.ch_symbols,
             *symbol.ch_estimates,
             symbol.noise_var_estimates,
             symbol.tx_scaling);
    }
  }

  /// \brief Waits for the work submitted by submit().
  virtual void wait() {}

  /// \brief Announces where the received symbols of the next submit() come from, when the resource
  /// grid itself is readable by the backend.
  ///
  /// The received symbols (the \c ch_symbols argument of submit()) are the one input of the
  /// equalization that comes straight out of the resource grid, and on the host they reach the
  /// backend as a staging copy: one memcpy per receive port and OFDM symbol. A backend that can read
  /// the grid on the device takes them from there instead, and this hook hands it the plan that
  /// describes which resource elements of which symbol the caller is about to submit.
  ///
  /// Calling it is an offer, not a requirement: the default implementation does nothing, so every
  /// existing backend keeps gathering on the host, and a backend that accepts one still falls back to
  /// the staged \c ch_symbols when it cannot use the plan.
  ///
  /// \param[in] grid   Device plan of the hop the symbol belongs to. It must stay valid until wait()
  ///                   returns - the lifetime the staged inputs of a deferred submit already have.
  /// \param[in] symbol OFDM symbol the next submit() covers, in the grid's own coordinates.
  /// \note A backend that uses the plan does not read the \c ch_symbols of that submit() on the host:
  ///       the caller may hand over a reader whose slices are not backed by host memory.
  virtual void set_device_grid(const ch_gather_desc& grid, unsigned symbol)
  {
    (void)grid;
    (void)symbol;
  }

  /// \brief True when the backend takes the received symbols of every deferred submit from a device
  /// gather plan, i.e. when it consumes what set_device_grid() announces.
  ///
  /// The caller uses it to decide whether it has to gather the received symbols on the host at all:
  /// a backend that returns true is handed the plan for every symbol (see set_device_grid()) and
  /// reads them off the grid, so the caller skips the copy it would otherwise make for the
  /// \c ch_symbols argument. The default is false, which keeps the host gather - and therefore the
  /// argument - authoritative for every existing backend.
  ///
  /// \note The predicate must be a property of the backend and of the shape, never of the values:
  ///       when it returns true, the backend takes the plan it is offered. A plan the caller cannot
  ///       offer (an unavailable device view of the grid) leaves the host gather in place.
  virtual bool consumes_gathered_symbols(unsigned nof_ports, unsigned nof_layers) const { return false; }

  /// \brief Post-equalization SINR reduction of the symbol submitted by the last submit().
  ///
  /// Computes over the equalized noise variances of that symbol: \c out[0] receives the sum of
  /// the finite values (infinities and NaN are skipped) and \c out[1] their count, matching the
  /// CPU reduction performed by the PUSCH demodulator.
  ///
  /// \return True when the reduction is available, false when the caller must compute it from the
  ///         equalized noise variances itself (default).
  virtual bool get_post_eq_sinr(span<float> out)
  {
    (void)out;
    return false;
  }

  /// \brief True when submit() defers the work, wait() synchronizes it and get_post_eq_sinr()
  /// provides the SINR reduction without a CPU pass over the equalized noise variances.
  virtual bool supports_deferred_chain() const { return false; }
  ///@}
};

} // namespace ocudu
