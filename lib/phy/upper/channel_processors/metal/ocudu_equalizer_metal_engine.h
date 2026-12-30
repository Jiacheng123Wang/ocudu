// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief C++ front end of the Metal channel equalizer engine (Objective-C++
/// implementation in ocudu_equalizer_metal_engine.mm). One engine instance per equalizer
/// object; device/queue/pipeline shared process-wide, following the DFT/LDPC engine
/// conventions: zero-copy wraps of page-aligned staging buffers with a length-checked
/// pointer cache, one command buffer per call, and the compile-time [metal_stats] probe.

#pragma once

#include "ocudu/adt/span.h"
#include "ocudu/phy/upper/equalization/channel_equalizer_device_grid.h"
#include <cstdint>

namespace ocudu {
namespace metal {

class equalizer_metal_engine
{
public:
  /// Maximum dimensions supported by the kernel.
  static constexpr unsigned max_ports  = 8;
  static constexpr unsigned max_layers = 4;

  /// \brief Where one dispatch reads its channel estimates from.
  ///
  /// The engine wraps \c buffer in the process-wide zero-copy cache and the kernel starts reading
  /// \c offset elements into it, stepping \c layer_stride elements per transmission layer (a zero
  /// \c layer_stride means "packed", i.e. nof_re). A caller that staged the estimates itself passes
  /// its own pointer at offset zero; a caller consuming estimates another stage produced - the
  /// channel estimator's device output - passes the very pointer that stage wrapped, so the two
  /// bind the same Metal resource for the same memory instead of copying it through the host.
  struct ch_est_binding {
    /// Buffer base: the pointer the producing stage wrapped.
    const void* buffer = nullptr;
    /// First element of the packed layout, in cbf16_t elements from \c buffer.
    unsigned offset = 0;
    /// Elements between two consecutive transmission layers (0 = packed, i.e. nof_re).
    unsigned layer_stride = 0;

    ch_est_binding() = default;
    /// Packed layout starting at \c ptr (the staging path).
    ch_est_binding(const void* ptr) : buffer(ptr) {} // NOLINT(google-explicit-constructor)
    /// Layout of a slice produced elsewhere: \c first_element from \c ptr, \c stride elements apart.
    ch_est_binding(const void* ptr, unsigned first_element, unsigned stride) :
      buffer(ptr), offset(first_element), layer_stride(stride)
    {
    }
  };

  /// \brief Where the received symbols (the y input) of one dispatch come from.
  ///
  /// The caller that owns the resource grid hands over the device plan of its hop
  /// (ch_gather_desc) and the OFDM symbol of the dispatch within that plan, and the dispatch reads
  /// its y input off the grid instead of the caller staging it on the host - one memcpy per port
  /// per symbol, which is what the PUSCH chain spent most of its staging time on. The gather is a
  /// cbf16 transport, so the kernel reads the same bytes the host gather would have produced.
  ///
  /// The plan is the caller's and must outlive the dispatch: like every other staged input of a
  /// deferred submit, it is read until the burst is waited for.
  struct gather_binding {
    /// The hop's plan, or nullptr to keep gathering on the host.
    const ch_gather_desc* desc;
    /// OFDM symbol of the dispatch, in the grid's own coordinates.
    unsigned symbol;

    /// No plan: the caller staged the received symbols on the host.
    gather_binding() : desc(nullptr), symbol(0) {}
    gather_binding(const ch_gather_desc* desc, unsigned symbol) : desc(desc), symbol(symbol) {}

    /// Whether the dispatch reads its y input off the device grid.
    bool is_valid() const { return desc != nullptr; }
  };

  equalizer_metal_engine() = default;
  ~equalizer_metal_engine();

  equalizer_metal_engine(const equalizer_metal_engine&)            = delete;
  equalizer_metal_engine& operator=(const equalizer_metal_engine&) = delete;

  /// \brief One-shot setup (shared device/queue/pipeline + warm-up dispatch).
  /// \return True on success.
  bool init();

  /// \brief Synchronous equalization of one symbol batch.
  /// \param[in]  h          Channel estimates, layout [port][layer][re], cbf16. tx_scaling is
  ///                        applied by the caller on the multi-layer path and left out on the
  ///                        single-layer path. A staged buffer is page-aligned; estimates another
  ///                        stage produced are passed as the slice that stage wrapped, see
  ///                        ch_est_binding.
  /// \param[in]  y          Staged received symbols, layout [port][re], cbf16, page-aligned.
  /// \param[in]  sigma2     Staged per-port noise variances, float, page-aligned (used by
  ///                        the single-layer path only).
  /// \param[out] eq         Equalized symbols, layout [re][layer] interleaved, float2,
  ///                        page-aligned.
  /// \param[out] nv         Post-equalization noise variances, layout [re][layer], float,
  ///                        page-aligned.
  /// \param[in]  nof_re     Number of resource elements.
  /// \param[in]  nof_ports  Receive ports (1..8; 2/4/8 on the multi-layer path).
  /// \param[in]  nof_layers Transmit layers (1..4, <= nof_ports).
  /// \param[in]  mmse       True for the MMSE algorithm (false = ZF).
  /// \param[in]  noise_var  Noise variance estimate (max across ports, multi-layer path).
  /// \param[in]  tx_scaling Transmission gain scaling factor (single-layer path).
  /// \param[in]  h_scaling  Channel estimate scaling applied in-kernel (multi-layer path;
  ///                        use 1 on the single-layer path).
  /// \return True on success.
  bool equalize(const ch_est_binding& h,
                const void*           y,
                const void*           sigma2,
                void*                 eq,
                void*                 nv,
                unsigned              nof_re,
                unsigned              nof_ports,
                unsigned              nof_layers,
                bool                  mmse,
                float                 noise_var,
                float                 tx_scaling,
                float                 h_scaling);

  /// \brief Batched enqueue API (S2 groundwork): every dispatch enqueued between begin_batch()
  /// and flush_batch() shares a single command buffer, so a symbol batch pays one commit/wait
  /// round trip instead of one per dispatch. The caller owns the buffers: they must stay alive
  /// and untouched until flush_batch() returns.
  /// \return True on success.
  bool begin_batch();
  bool enqueue(const ch_est_binding& h,
               const void*           y,
               const void*           sigma2,
               void*                 eq,
               void*                 nv,
               unsigned              nof_re,
               unsigned              nof_ports,
               unsigned              nof_layers,
               bool                  mmse,
               float                 noise_var,
               float                 tx_scaling,
               float                 h_scaling);
  bool flush_batch();

  /// True when a batch opened by begin_batch() is still open (dispatches enqueued but not
  /// committed yet).
  bool batch_open() const;

  /// \name Shared burst: the dispatch is appended to the command buffer that the following stages
  /// of the same demodulation share, so a whole burst costs one command buffer and one commit.
  ///@{
  /// \param[in] h_on_device True when \p h points into the buffer the channel estimator produced
  ///            the estimates in. The batched encoding then reads them where they are, with the
  ///            dispatch, instead of copying them to the host: their producer may still be running,
  ///            and only a GPU read ordered through the queue sees its writes.
  bool enqueue_burst(const ch_est_binding& h,
                     bool                  h_on_device,
                     const void*           y,
                     const void*           sigma2,
                     void*                 eq,
                     void*                 nv,
                     unsigned              nof_re,
                     unsigned              nof_ports,
                     unsigned              nof_layers,
                     bool                  mmse,
                     float                 noise_var,
                     float                 tx_scaling,
                     float                 h_scaling,
                     const gather_binding& gather = {});

  /// True when the thread-local burst has dispatches encoded but not committed yet.
  /// \brief Encodes ONE dispatch that equalizes \c nof_symbols symbols of a group whose buffers
  /// are uniformly strided (the layout the deferred chain allocates). The arithmetic is identical
  /// to enqueue_burst(), which is dispatched once per symbol.
  /// \param[in] strides Per-symbol element strides: h and y in cbf16 elements, eq in float2
  ///            elements, nv in floats.
  /// \note The channel estimates do NOT have to be evenly spaced: the estimator publishes each
  ///       symbol's slice at its own offset (a DM-RS symbol holds fewer data REs), so use
  ///       enqueue_burst_batch_at() whenever the starts are not h.offset + k * h_symbol_stride.
  bool enqueue_burst_batch(const ch_est_binding& h,
                           const void*           y,
                           const void*           sigma2,
                           void*                 eq,
                           void*                 nv,
                           unsigned              nof_re,
                           unsigned              nof_symbols,
                           unsigned              h_symbol_stride,
                           unsigned              y_symbol_stride,
                           unsigned              eq_symbol_stride,
                           unsigned              nv_symbol_stride,
                           unsigned              nof_ports,
                           unsigned              nof_layers,
                           bool                  mmse,
                           float                 noise_var,
                           float                 tx_scaling,
                           float                 h_scaling);

  /// \brief Accumulates one symbol whose equalization and LLRs are ONE dispatch (M1).
  ///
  /// The fused kernel (see ocudu_lane_fused.metal) is the single-layer 1 x P combiner and the 16QAM
  /// soft demapper in one dispatch, with the equalized symbol and its post-equalization noise kept in
  /// REGISTERS: neither \c eq nor \c nv is written, and the LLRs are the only output. The deferred
  /// accumulator is the same one enqueue_burst() feeds, so the run predicate, the per-symbol estimate
  /// starts, the device gather and the direct-grid route all behave exactly as they do on the
  /// two-stage route; the encoder is what differs, and the flush encodes a whole run of these symbols
  /// as one fused dispatch.
  ///
  /// \param[in] h     Channel estimates; the binding of enqueue_burst().
  /// \param[in] llrs  LLR destination of this symbol: 4 soft bits per resource element (16QAM),
  ///                  addressed as \c llrs[4*re + b]. The run reaches the later symbols of the same
  ///                  group through the byte step between two consecutive destinations, exactly like
  ///                  the demapper's \c llr_stride - which is why the caller's per-symbol slots must
  ///                  be uniformly strided and page-aligned (the PUSCH demodulator's are).
  /// \param[out] nv   Post-equalization noise variances of the symbol, the layout the two-stage
  ///                  route writes ([re] for one layer), page-aligned and uniformly strided for the
  ///                  same reason. \c eq has no counterpart here: the equalized symbol lives in
  ///                  registers and is never written (see ocudu_lane_fused.metal for why the noise
  ///                  variance, unlike it, is kept as an output).
  /// \param[in]  mod  Modulation of the symbol, in the DEMAPPER ENGINE's numbering (0 = QPSK,
  ///                  1 = 16QAM, 2 = 64QAM): the kernel branches on it and one resource element fills
  ///                  2, 4 or 6 soft bits accordingly, so the whole run has to share it. Other
  ///                  modulations are refused here and by the caller's predicate (see
  ///                  channel_equalizer::supports_fused_demapping()).
  /// \note The route is only for one transmission layer: the caller selects it and the engine
  ///       asserts the shape rather than falling back, because the demapper is not being called for
  ///       these symbols.
  /// \return True when the dispatch was accumulated.
  bool enqueue_fused(const ch_est_binding& h,
                     bool                  h_on_device,
                     const void*           y,
                     const void*           sigma2,
                     void*                 llrs,
                     void*                 nv,
                     unsigned              mod,
                     unsigned              nof_re,
                     unsigned              nof_ports,
                     unsigned              nof_layers,
                     float                 tx_scaling,
                     const gather_binding& gather = {});

  /// True when the fused kernel is available in the loaded shader library. A caller must ask this
  /// BEFORE it commits a group to the fused route (it has no second chance: the demapper will not be
  /// called for symbols the equalizer was asked to demap).
  static bool supports_fused();

  /// \brief Same as enqueue_burst_batch(), with the channel estimates of each symbol at an
  /// explicit start and, optionally, the received symbols gathered off the device grid.
  /// \p h_starts holds \c nof_symbols entries *inside* \p h's buffer (the same space \c h.offset
  /// lives in), which is what the estimator's per-symbol slices are.
  ///
  /// \p gather, when it names a plan, replaces the caller's staged y input for that symbol: the
  /// kernel reads the received symbols off the grid instead. The caller must then still pass a valid
  /// \p y buffer large enough for the dispatch (the gather writes it), which keeps one layout for
  /// both routes.
  bool enqueue_burst_batch_at(const ch_est_binding&       h,
                              ocudu::span<const unsigned> h_starts,
                              const void*                 y,
                              const void*                 sigma2,
                              void*                       eq,
                              void*                       nv,
                              unsigned                    nof_re,
                              unsigned                    y_symbol_stride,
                              unsigned                    eq_symbol_stride,
                              unsigned                    nv_symbol_stride,
                              unsigned                    nof_ports,
                              unsigned                    nof_layers,
                              bool                        mmse,
                              float                       noise_var,
                              float                       tx_scaling,
                              float                       h_scaling,
                              const gather_binding&       gather = {});

  static bool burst_open();

  /// Commits the thread-local burst without waiting.
  static bool burst_commit();

  /// Waits for the command buffers committed through the thread-local burst.
  static bool burst_wait_committed();
  ///@}

  /// \brief Commits the batch without waiting (pairs with wait_committed()).
  ///
  /// Command buffers of one queue complete in submission order, so a single
  /// wait_committed() at the end of a burst covers every commit_batch() issued before it.
  bool commit_batch();

  /// \brief Waits for the command buffers committed so far (no-op when none are pending).
  bool wait_committed();

  /// Number of dispatches enqueued in the batch in progress (diagnostics).
  unsigned batch_size() const;

  /// True when every buffer of the last dispatch was wrapped without a copy. False means the
  /// platform refused the no-copy wrap and the engine staged through an owned MTLBuffer.
  bool last_call_used_no_copy() const;

  /// GPU-side duration of the last call in microseconds (0 when unavailable).
  double last_gpu_wait_us() const;

  /// Number of batched group dispatches encoded so far (diagnostics).
  unsigned batch_dispatch_count() const;

  /// \brief Why the accumulated burst did not become one dispatch per group (diagnostics).
  ///
  /// The deferred burst encodes its groups in the engine (see enqueue_burst()), so a group that
  /// stays one dispatch per symbol is invisible from the outside: the dispatch counters of the
  /// burst look the same as the ones of the caller-side group submit. These counters say whether
  /// the flush ran at all and, when a run stopped extending, which predicate stopped it.
  struct batch_diag {
    /// Flush hooks that found accumulated symbols and encoded them (i.e. reached the run loop).
    uint64_t flushes = 0;
    /// Symbols handed to those flushes.
    uint64_t symbols = 0;
    /// Runs encoded by them (one pipeline dispatch each, batched or per symbol).
    uint64_t runs = 0;
    /// Runs encoded with the batched kernel (more than one symbol).
    uint64_t batched_runs = 0;
    /// Longest run seen since the counters were reset.
    unsigned max_run = 0;
    /// First predicate that ever stopped a run from extending: "" (never), "geometry",
    /// "estimates" (a different estimate buffer), "strides" or "sigma2".
    const char* first_break = "";
  };

  /// Diagnostics of the deferred burst encoding (see batch_diag). Cheap enough for every build:
  /// a handful of relaxed increments per flush.
  batch_diag batch_diagnostics() const;

  /// Clears batch_diagnostics() counters (start of a measurement).
  void reset_batch_diagnostics();

private:
  void* impl = nullptr;
};

} // namespace metal
} // namespace ocudu
