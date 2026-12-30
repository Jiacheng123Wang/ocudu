// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief ocudu-side Metal engine for the layered NMS LDPC GPU decoder.
///
/// Thin Objective-C++ implementation (see ocudu_metal_decoder_engine.mm) that loads the
/// pre-compiled .metallib shader libraries (offline xcrun metal/metallib) via
/// newLibraryWithURL and executes the layered normalized min-sum schedule: per-layer CN/VN
/// kernels chained inside one command buffer, a per-round final syndrome refresh, and a
/// GPU-internal early-termination gate. The flooding and asynchronous delta-BP variants
/// load their own pre-compiled libraries.

#pragma once

#include <cstdint>

namespace ocudu {
namespace metal {

/// Synchronous single-instance layered-NMS LDPC decoder engine, pinned to one (N, M) code size.
class decoder_engine
{
public:
  /// Decoder algorithm selection.
  enum class algo {
    /// Layered normalized min-sum (fused CN+VN kernel, ~46 dispatches/round).
    layered,
    /// Flooding normalized min-sum (2 dispatches/round, more iterations).
    flooding,
    /// Layered NMS as ONE persistent dispatch (metal_persistent): a single resident
    /// threadgroup of 1024 threads runs the (iteration, layer) loops inside the kernel,
    /// serialized by threadgroup_barrier. The earlier multi-threadgroup variant with a
    /// software grid barrier was falsified on this platform (only relaxed atomics exist
    /// on this MSL target, see PLAN.md 4.12) and is NOT implemented.
    layered_persistent,
    /// Asynchronous residual (delta) belief propagation: a BARRIER-FREE
    /// persistent grid (one threadgroup per check row plus a syndrome
    /// poller) injects per-edge residual deltas into a fixed-point atomic
    /// posterior pool (metal_async).
    async_delta,
    /// LLS (likelihood-erosion bit-flipping) decoder, restored from the git
    /// history (SynchroPlus 4-kernel shader, see PLAN.md 4.6/4.12): 2
    /// dispatches per round, extreme parallelism, ~5-8 dB weaker than the
    /// layered NMS on BLER.
    lls,
  };

  /// LLS tuning parameters (see PLAN.md 4.15). The layout matches the LLSParams
  /// constant struct in ocudu_lls_decoder.metal exactly: the engine passes it to
  /// the shader with one setBytes per dispatch. The defaults are the Phase 1
  /// champion (PLAN.md 4.15): gamma 0 = the post-flip magnitude resets to the
  /// evidence (the legacy overshoot delta - |old| oscillates on erasure/trap
  /// structures), with the alpha carried by the adapter default (1.5).
  struct lls_params {
    float    alpha = 1.5F; ///< erosion step size.
    float    beta  = 0.0F; ///< self-prior damping: delta -= beta * |LLR| (0 = off).
    float    p     = 2.0F; ///< unsatisfied-ratio exponent (1 or 2).
    float    gamma = 0.0F; ///< post-flip magnitude: 0 = reset to the evidence (Phase 1 champion), 1 = legacy overshoot.
    float    eps   = 0.0F; ///< post-update magnitude floor (0 = off; 1 fixes the round-level sign(0) trap).
    uint32_t k_suspects    = 2; ///< suspects per unsatisfied row (2 = legacy; 3/4 = PLAN.md 4.15 Phase 2).
    uint32_t norm_mode     = 0; ///< evidence normalization: 0 = /s_cnt (legacy), 1 = /e_cnt, 2 = /tc ("total erosion").
    uint32_t evidence_mode = 0; ///< suspect evidence: 0 = E-self (legacy k=2 {m2,m1}), 1 = E-peel ({m_{j+1}}), 2 =
                                ///< E-uniform ({m_{k+1}}), 3 = rank-damped E-peel.
    uint32_t cooldown     = 0;  ///< 1 = 1-round flip-immunity oscillation guard (Phase 2).
    uint32_t stall_escape = 0;  ///< 1 = the stall-escape hard multi-flip (Phase 3 C4).
    float    theta        = 0.75F; ///< hard-flip threshold: VNs with e_cnt >= theta * column weight flip.
    uint32_t stall_rounds = 3;     ///< consecutive stall rounds before the escape fires.
  };

  /// CSR edge layout for the layered schedule (built by the adapter). The fused
  /// CN+VN kernel needs no per-layer column tables: within one layer no two
  /// lifted rows share a variable node (3GPP base-graph property).
  struct layered_info {
    /// Offsets into edge_vn / c2v, M_aligned + 1 entries (4KB-aligned, engine lifetime).
    const uint32_t* row_start = nullptr;
    /// VN index of each edge, no_edges entries (4KB-aligned, engine lifetime).
    const uint32_t* edge_vn = nullptr;
    /// Total number of H set bits.
    uint32_t no_edges = 0;
    /// Number of layers (base-graph check rows): 46 (BG1) / 42 (BG2).
    uint32_t n_layers = 0;
    /// Lifting size (rows per layer).
    uint32_t z = 0;
  };

  decoder_engine() = default;
  ~decoder_engine();

  decoder_engine(const decoder_engine&)            = delete;
  decoder_engine& operator=(const decoder_engine&) = delete;

  /// \brief One-shot setup: device/queue/pipeline states, zero-copy wrap of the host matrices.
  ///
  /// \param[in] n_logical      Codeblock length N (BG1: 68Z, BG2: 52Z).
  /// \param[in] m_logical      Number of parity checks M (BG1: 46Z, BG2: 42Z).
  /// \param[in] factor         NMS normalization factor (alpha) / LLS step size, per \c mode.
  /// \param[in] beta           Offset min-sum parameter (0 = plain NMS).
  /// \param[in] h              Packed parity-check matrix, M_aligned rows x ceil(N/32) words,
  ///                           little-endian bit order; must be 4KB-aligned and outlive this object.
  /// \param[in] ht             Packed transpose, N_aligned rows x ceil(M/32) words (flooding
  ///                           and LLS modes; may be null in layered mode).
  /// \param[in] layered        CSR edge layout and layer tables (layered mode only).
  /// \param[in] mode           Decoder algorithm.
  /// \param[in] et_enabled     Dispatch the per-round ET gate (layered mode only; the flooding
  ///                           kernels always run their fused convergence check).
  /// \param[in] lls            LLS tuning parameters (LLS mode only; null = the defaults with
  ///                           \c factor as alpha, the legacy behavior).
  /// \return True on success.
  bool init(uint32_t            n_logical,
            uint32_t            m_logical,
            float               factor,
            float               beta,
            const uint32_t*     h,
            const uint32_t*     ht,
            const layered_info& layered,
            algo                mode       = algo::layered,
            bool                et_enabled = true,
            const lls_params*   lls        = nullptr);

  /// \brief Synchronous decode of one codeblock.
  ///
  /// \param[in]  in_fp16  Codeblock LLRs, 4KB-aligned: N_aligned fp16 LLRs in LLS mode (updated in
  ///                      place; the final values hold the hard decisions in their sign bits) or
  ///                      N_aligned int8 LLRs for the NMS modes (converted to fp16 on the GPU).
  /// \param[out] out_bits n_info bytes (0/1 hard decisions of the information bits).
  /// \param[in]  max_iter Maximum number of iterations (the GPU-internal ET gate applies).
  /// \param[out] error_count_out Final number of unsatisfied check equations (0 = clean syndrome).
  /// \return The number of iterations actually executed (ET enabled), max_iter when ET is
  ///         disabled, or a negative value on failure.
  int decode(const void* in_fp16, uint8_t* out_bits, int max_iter, uint32_t* error_count_out);

  /// Returns the number of information bits of the code (N - M).
  uint32_t get_n_info() const;

  /// GPU-side duration of the last decode in microseconds (0 when unavailable).
  /// Wall time minus this is the CPU-side fixed overhead (LLR pack, zero-copy
  /// wrap, command recording, readback).
  double last_gpu_wait_us() const;

private:
  void* impl = nullptr;
};

} // namespace metal
} // namespace ocudu
