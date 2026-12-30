// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief K0-a: the channel estimator's INPUT stage, built on the device.
///
/// The estimator's input is the set of least-squares channel estimates at the DM-RS pilots -
/// `pilots_lse_view` today. The host builds it in
/// port_channel_estimator_average_impl::compute_hop_submit(), whose own comment names the four
/// steps: "pilot extraction from the resource grid, EPRE, LSE and CFO". This file takes the first
/// and the last two over:
///
///   1. extraction: the DM-RS resource elements of each DM-RS symbol, read from the frequency-domain
///      grid. The grid is ALREADY device-resident (S-7b: the FFT writes into it and the host shares
///      the same memory), so nothing has to be brought over - the kernel reads it in place through
///      the descriptor in resource_grid_device_view.h.
///   2. LSE: multiply by the conjugate of the transmitted DM-RS (ocuduvec::prod_conj).
///   3. CFO: estimate it from the phase between the first two DM-RS symbols, then compensate both.
///
/// ---- Numerics: this kernel does NOT have to be bit-exact with the host ----
/// Unlike K0-d (ocudu_mmse_corr.metal), whose 1-ulp deviation was amplified by cond_2(A) ~ 2e4 into
/// ~1% of W and h, the pilots enter the output LINEARLY: h = W . y, so a relative error in y passes
/// to h unchanged, with no amplification factor (W is well conditioned). One ulp here is therefore
/// irrelevant, which is why this file needs neither exact expression ordering nor
/// IEEE_MATH_SOURCES. The acceptance is a tolerance comparison on the pilots plus the end-to-end
/// gates. (The general rule: estimate the amplification from the quantity to the output - near 1
/// means tolerance, a condition-number-sized factor means bit-exact reproduction.)
///
/// What IS reproduced exactly is the part that costs nothing to reproduce:
///   - the pilot mapping (PRB-major, re_pattern ascending), the same convention
///     ocudu_mmse_corr.metal already uses;
///   - cbf16 -> float, which is a pure bit operation (as_type<float>(u << 16), see adt/bf16.h), so
///     the extraction introduces no rounding of its own;
///   - the host's accumulation ORDER is followed where it is visible (see the CFO reduction).

/// ---- STATUS (S-7f-5h): dispatched by default, pilot-level probe green ----
/// These kernels produce the estimator's input: port_channel_estimator_metal_mmse_impl::apply_fd_
/// td_estimation_stage() builds a pilots_stage from the grid's device view and overwrites
/// pilots_lse_view with the result. OCUDU_CE_CPU_LS=1 forces the host pre-stage instead, and the
/// device path falls back to it automatically when the grid has no device view, the allocation is
/// not contiguous, or the pilot count disagrees with the caller's.
///
/// Measured: the pilots match the host to 1.4-2.2e-07 maximum relative difference with none outside
/// 1e-5 on the three reference captures, and the end-to-end result is unchanged. Gates with this as
/// the default: k0d 980/980 byte-identical, k1 980/980 decision-identical, combos PASS,
/// ctest -L phy 162/162.
///
/// Resolved since S-7f-5c, both worth remembering:
///   - the host compensates the CFO through TWO call sites (compensate_cfo_and_accumulate() for
///     symbols 0 and 1, combine_pilots() for the rest), each with the SLOT SYMBOL epoch of its own
///     DM-RS symbol. An earlier version stopped at the first two, which left a third of a
///     three-symbol hop rotated by ~6% while symbols 0 and 1 matched bit for bit;
///   - the time-domain strategy is not a variable here: the metal estimator FORCES
///     td_interpolation_strategy::interpolate in its constructor ("so the LSE pilots are kept per
///     DM-RS symbol"), so the per-symbol products this file produces are the right shape.
///
/// LAYER COUNT (S-7f-5k): the pilot positions come from dmrs_patterns.front().re_pattern for every
/// layer, and that is EXACT FOR ANY NUMBER OF LAYERS - not a gap. An earlier revision of this comment
/// claimed 4-layer allocations would need a per-layer pattern; checking the producer showed
/// otherwise: dmrs_pusch_estimator_impl assigns the same pattern to every layer
/// (`mask[i_layer].re_pattern = params.re_pattern`, dmrs_pusch_estimator_impl.cpp:172, inside
/// `for (i_layer = 0; i_layer != nof_tx_layers; ++i_layer)`) and separates the layers with the
/// orthogonal cover codes w_t (per symbol) and w_f (per subcarrier) applied to each layer's own
/// REFERENCE sequence - which is CDM, and which this file already stages per layer. All layers
/// therefore sit on the same REs.
///
/// Still the host's, deliberately (the CPU glue this step keeps): EPRE, sigma2 and the FD smoothing
/// of filtered_pilots_lse, plus the fact that the base class still runs its own pre-stage which
/// these kernels overwrite.
///
/// ---- STATUS (S-7f-5u): glue #2 - the device also writes the engine's pilot vectors ----
/// The least-squares pilots above are the estimator's INPUT. The engine's weights do not read them
/// where this file leaves them: they read a re-indexed block layout called y, which the host used
/// to build by copying gpu_ls_out back to pilots_lse_view and then copying that into the y slots
/// (two host memcpys per group per hop). mmse_pilots_scatter_y() below does the re-indexing on the
/// device, inside the weights' own command buffer, so neither copy happens.
///
/// It is a re-index and a multiply ONLY, and the multiply is the same single-precision product the
/// host applies (ocuduvec::sc_prod(pilots, inv_beta)): this file therefore still needs neither exact
/// expression ordering nor IEEE_MATH_SOURCES, and "device-written y" is byte-identical to
/// "host-staged y" - which is what makes OCUDU_CE_DEV_Y=0 an exact A/B (capture_gates.sh ydev).

#include <metal_stdlib>
using namespace metal;

// The slot's symbol start epochs (batch 5g): the three kernels below used to read them out of a
// host-uploaded array, and now derive the few they need from the numerology and the CP type.
#include "ocudu_mmse_epochs.h"

/// Threadgroup sizes of the reduction kernels. Compile-time constants on purpose: they stride the
/// walks, so a zero here would be an infinite loop.
constant uint mmse_smooth_tg_size = 128;
constant uint mmse_sigma2_tg_size = 256;
/// Threads of mmse_pilots_cfo's reduction, and therefore the size of its partial-sum array. The kernel
/// is memory-latency bound (one stride of ~600 device loads per thread instead of 600 serial ones), so
/// the count only has to be large enough to cover the hop's pilots - 25 PRB gives 150 per symbol pair,
/// and the guard is the loop's own `i < nof_pilots`.
constant uint mmse_cfo_tg_size    = 256;

/// Upper bounds, matching the host's buffers: MAX_V_PILOTS, MAX_FILTER_LENGTH (31), the DM-RS symbol
/// and layer counts, MAX_NSYMB_PER_SLOT and the per-(symbol, layer) capacity of the LSE buffers
/// (MAX_NOF_PILOTS_SYMBOL = MAX_NOF_SUBCARRIERS + 2 * MAX_V_PILOTS = 3300 + 24).
/// \note Declared here, above every kernel that clamps against them: mmse_pilots_lse() needs the
///       pilot and CDM bounds for the received-pilot store it makes (see there), and a `constant`
///       has to be declared before the kernel that reads it.
constant uint mmse_max_v_pilots    = 12;
constant uint mmse_max_filter_len  = 31;
constant uint mmse_max_dmrs_symb   = 4;
constant uint mmse_max_layers      = 4;
constant uint mmse_max_cdm         = 2;
constant uint mmse_max_slot_symb   = 14;
constant uint mmse_max_pilots_symb = 3324;

struct mmse_pilots_params {
    uint nof_dmrs_symb;     // DM-RS symbols of the hop (the second grid dimension is symb x layer)
    uint nof_layers;        // Tx layers
    uint nof_pilots;        // pilots per DM-RS symbol = nof_prb * ncomb
    uint ncomb;             // pilots per PRB of a DM-RS symbol (the DM-RS comb size)
    uint nof_prb;           // PRBs of the hop
    uint first_prb;         // first PRB of the hop within the grid
    uint port;              // receive port the grid view belongs to
    uint grid_subc_stride;  // elements between two consecutive subcarriers of the grid view
    uint grid_symb_stride;  // elements between two consecutive OFDM symbols of the grid view
    uint grid_port_stride;  // elements between two consecutive ports of the grid view
    // Slot symbol index of each hop DM-RS symbol, in hop order.
    uint dmrs_symb[4];
    // Pilot positions within a PRB, ascending (ncomb entries).
    uint pilot_re[12];
    // Symbol start epochs travel as (numerology, CP type) - see ocudu_mmse_epochs.h - instead of as a
    // 14-float array the host had to upload (batch 5g). Appended, so the host's offsets are unchanged.
    uint numerology;        // mu of the transmission (subcarrier_spacing enum value)
    uint cp_extended;       // 1 for extended cyclic prefix (12 symbols per slot), 0 for normal
    // The start-time SPAN between the hop's first two DM-RS symbols, in symbol durations - the one
    // epoch-derived number mmse_pilots_cfo needs (see there for why it arrives as a parameter while
    // the other three consumers derive the whole array themselves).
    float epoch_span;
};

/// Subcarrier of the \c i_pilot -th pilot of the hop: PRB-major, then re_pattern ascending - the
/// same mapping as extract_re_prb() and as mmse_corr_pilot_subcarrier() in ocudu_mmse_corr.metal.
static inline uint mmse_pilots_subcarrier(constant mmse_pilots_params& p, uint i_pilot)
{
    return (p.first_prb + i_pilot / p.ncomb) * 12u + p.pilot_re[i_pilot % p.ncomb];
}

/// bfloat16 -> float, bit for bit: the value is the top half of the float, so shifting it up and
/// reinterpreting it is exact (include/ocudu/adt/bf16.h: to_float()).
static inline float mmse_bf16_to_float(ushort u)
{
    return as_type<float>(static_cast<uint>(u) << 16);
}

/// \brief Reads one DM-RS resource element of the grid view: the received pilot, as a float2.
static inline float2 mmse_pilots_read_grid(device const ushort*          grid,
                                           constant mmse_pilots_params& p,
                                           uint                         i_symb,
                                           uint                         i_pilot)
{
    const ulong re = static_cast<ulong>(p.port) * p.grid_port_stride +
                     static_cast<ulong>(p.dmrs_symb[i_symb]) * p.grid_symb_stride +
                     static_cast<ulong>(mmse_pilots_subcarrier(p, i_pilot)) * p.grid_subc_stride;
    return float2(mmse_bf16_to_float(grid[2 * re]), mmse_bf16_to_float(grid[2 * re + 1]));
}

/// \brief Fills the LSE pilots of the whole hop: lse[symb][layer][pilot] = rx . conj(ref).
///
/// One thread per (pilot, symbol x layer). This is steps (1) and (2) above; the CFO is applied by
/// mmse_pilots_apply_cfo() after mmse_pilots_cfo() has estimated it, exactly as the host splits
/// preprocess_pilots_and_estimate_cfo() from compensate_cfo_and_accumulate().
///
/// It ALSO writes the received pilots it read - rx, on the way to the product - into the noise
/// stage's own layout, \c rx_out. That is what lets the estimator stop extracting them on the host:
/// the received pilots fed two device consumers all along (the classical noise variance in this same
/// command buffer, K4 later, and the EPRE reduction below), and the host extraction that produced
/// them was a read of device-written memory followed by a write of the same values back into a
/// device buffer - the per-hop round trip of the crossing contract. They are a LOAD this kernel
/// already makes, so no arithmetic is added to it (see the file header for why that matters here).
kernel void mmse_pilots_lse(device const ushort*         grid    [[buffer(0)]],
                            device const float*          ref     [[buffer(1)]], // [symb][layer][pilot], cf32
                            device float*                lse     [[buffer(2)]], // [symb][layer][pilot], cf32
                            constant mmse_pilots_params& p       [[buffer(3)]],
                            device float*                rx_out  [[buffer(4)]], // [symb][cdm][pilot], cf32
                            uint2                        gid     [[thread_position_in_grid]])
{
    if ((gid.x >= p.nof_pilots) || (gid.y >= p.nof_dmrs_symb * p.nof_layers)) {
        return;
    }
    const uint i_symb  = gid.y / p.nof_layers;
    const uint i_layer = gid.y % p.nof_layers;
    const uint i_pilot = gid.x;

    const float2 rx = mmse_pilots_read_grid(grid, p, i_symb, i_pilot);

    // The received pilots, for the consumers that need the OBSERVATION rather than the estimate. Only
    // the EVEN layer of each CDM group writes: the group's two layers share their resource elements,
    // so both threads of a pair hold the same value, and the layout is indexed by group.
    // The bounds are the buffers' own maxima (see mmse_max_* at the top of this file) - the caller
    // refuses a wider hop, and this keeps a caller that did not from writing past rx_out.
    const uint nof_cdm = (p.nof_layers + 1u) / 2u;
    if (((i_layer & 1u) == 0u) && (p.nof_pilots <= mmse_max_pilots_symb) && (p.nof_dmrs_symb <= mmse_max_dmrs_symb) &&
        (nof_cdm <= mmse_max_cdm)) {
        const ulong rx_i = (static_cast<ulong>(i_symb) * nof_cdm + (i_layer / 2u)) * p.nof_pilots + i_pilot;
        rx_out[2 * rx_i]     = rx.x;
        rx_out[2 * rx_i + 1] = rx.y;
    }

    const ulong  ref_i = (static_cast<ulong>(gid.y) * p.nof_pilots + i_pilot) * 2;
    const float2 r     = float2(ref[ref_i], ref[ref_i + 1]);

    // ocuduvec::prod_conj(): rx . conj(r).
    lse[ref_i]     = rx.x * r.x + rx.y * r.y;
    lse[ref_i + 1] = rx.y * r.x - rx.x * r.y;
}

/// \brief Estimates the CFO from the phase between the first two DM-RS symbols.
///
/// Reproduces preprocess_pilots_and_estimate_cfo() exactly, including its STRUCTURE: the host calls
/// it once per CDM group (a pair of consecutive layers), and each call
///     acc = SUM over the group's layers of dot_prod(lse[1], lse[0])
///         = SUM_l SUM_i lse[1][l][i] . conj(lse[0][l][i])
///     cfo_group = arg(acc) / 2pi / (epoch[dmrs_1] - epoch[dmrs_0])
/// returns one CFO per group, and the caller AVERAGES those group CFOs
/// (preprocess...: returns `cfo`; compute_hop_submit(): `cfo_hop = transform_optional(cfo_hop,
/// divides, divide_ceil(nof_tx_layers, 2))`). Taking arg() once over a sum of all layers would be a
/// different number, so the groups are kept separate here.
///
/// One threadgroup: the reduction is a few hundred complex MACs.
///
/// PARALLELISED 2026-09-20 (the user's ruling that took the line off the byte-exact gate, design
/// document 5.8.19). It used to run on thread 0 alone - `if (tid != 0) return;` - and that is 72.8us per
/// hop, the single most expensive dispatch of the whole pilot extraction (42% of it, 11.6% of ch_wt).
/// The cost was never the arithmetic: for a 25 PRB hop there are nof_pilots = 150 complex MACs per
/// symbol pair, but the operands live in a DEVICE buffer, so one thread issues ~600 scalar loads whose
/// latencies it cannot overlap - roughly 600 x 120 cycles, which is the measured 72.8us.
///
/// Now each thread accumulates a stride of the pilots and the threadgroup combines the partials in a
/// tree before thread 0 (only) takes the atan2 and the per-group average. The SUM'S ORDER CHANGES, so
/// the published CFO can move in its last bits and the pilots are rotated by a very slightly different
/// phasor - which is exactly what the new gate allows and what the value net (wip/value_net.py) judges:
/// the phase is a well-conditioned function of a sum whose terms are ~1e-6 relative, so the CFO moves by
/// ~1e-3 Hz against a 1 Hz tolerance, and the LLR decisions are untouched.
kernel void mmse_pilots_cfo(device const float*          lse    [[buffer(0)]],
                            device float*                cfo    [[buffer(1)]], // [1]: the CFO
                            constant mmse_pilots_params& p      [[buffer(2)]],
                            device const float*          prev   [[buffer(3)]], // previous hop's slot
                            uint                         tid    [[thread_position_in_threadgroup]])
{
    // Partial sums of one CDM group, combined in a tree (see the header note).
    threadgroup float2 red[mmse_cfo_tg_size];

    // A hop the estimator cannot fit - fewer than two DM-RS symbols, so there is no phase ramp to
    // measure - still has to leave a value behind: its slot is what a later consumer reads, and that
    // consumer must find the last value that WAS estimated. The host used to guarantee this by
    // copying the previous slot into this one before every submission: a read and a write per hop
    // through a host mapping, paid on every hop because it had to happen before this command buffer
    // was even encoded. Doing the copy here keeps the same invariant on the side that owns the data.
    //
    // \note The carry is written UNCONDITIONALLY in this branch, including when there is no previous
    //       slot to read. "Write what I have, which may be nothing" is the invariant; leaving the
    //       destination untouched would silently depend on what the slot held before, and the slots
    //       rotate. One thread writes it now that the rest of the threadgroup is here.
    if (p.nof_dmrs_symb < 2) {
        if (tid == 0) {
            cfo[0] = (prev != nullptr) ? prev[0] : 0.0F;
        }
        return;
    }
    const uint  nof_groups = (p.nof_layers + 1u) / 2u;
    const ulong sym0_base  = 0;
    const ulong sym1_base  = static_cast<ulong>(p.nof_layers) * p.nof_pilots * 2;

    // The phase ramp between the hop's first two DM-RS symbols. It arrives as a PARAMETER: this
    // kernel's answer is a phase obtained from an accumulation through atan2, and batch 5g measured
    // that changing how that accumulation COMPILES moves the CFO by 1 ulp (0x3BFB5F2E -> 0x3BFB5F2F),
    // which rotated the LSE of two of the three DM-RS symbols and flipped published bf16 values. Under
    // the old byte-exact gate that made the epoch's provenance untouchable; it is still a parameter,
    // because the host already derives the span for its own estimator
    // (port_channel_estimator_average_impl.cpp) and moving it here would be a second change on top of
    // this one with no benefit.
    const float dt = p.epoch_span;

    float cfo_sum = 0.0F;
    for (uint g = 0; g != nof_groups; ++g) {
        const uint l0 = 2 * g;
        const uint l1 = min(2 * g + 2u, p.nof_layers);

        float2 acc = float2(0.0F, 0.0F);
        for (uint l = l0; l != l1; ++l) {
            const ulong lb = static_cast<ulong>(l) * p.nof_pilots * 2;
            for (uint i = tid; i < p.nof_pilots; i += mmse_cfo_tg_size) {
                const float2 a = float2(lse[sym1_base + lb + 2 * i], lse[sym1_base + lb + 2 * i + 1]);
                const float2 b = float2(lse[sym0_base + lb + 2 * i], lse[sym0_base + lb + 2 * i + 1]);
                // dot_prod(a, b) = SUM a . conj(b) (ocuduvec/dot_prod.h).
                acc += float2(a.x * b.x + a.y * b.y, a.y * b.x - a.x * b.y);
            }
        }

        red[tid] = acc;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint s = mmse_cfo_tg_size / 2; s != 0u; s >>= 1) {
            if (tid < s) {
                red[tid] += red[tid + s];
            }
            threadgroup_barrier(mem_flags::mem_threadgroup);
        }
        if (tid == 0) {
            const float phase = atan2(red[0].y, red[0].x);
            cfo_sum += (dt != 0.0F) ? (phase / 6.283185307179586F / dt) : 0.0F;
        }
        // Before the next group overwrites red[].
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (tid == 0) {
        cfo[0] = cfo_sum / static_cast<float>(nof_groups);
    }
}

/// \brief Compensates the CFO on EVERY DM-RS symbol's LSE pilots, each at ITS OWN epoch.
///
/// The host reaches the same result through two call sites, which is why this is easy to get wrong:
///   - compensate_cfo_and_accumulate() compensates symbols 0 and 1 with
///     polar(1, -2pi . epoch[dmrs_0] . cfo) and polar(1, -2pi . epoch[dmrs_1] . cfo);
///   - combine_pilots() then does symbols 2.. with polar(1, -2pi . epoch[i_symbol] . cfo), i.e. the
///     phasor of the SLOT SYMBOL that symbol occupies.
/// Compensating only the first two (which an earlier version of this kernel did) leaves a third of a
/// three-symbol hop rotated: measured on a capture, symbols 0 and 1 matched the host to the last bit
/// while symbol 2 was off by ~6% of its magnitude.
kernel void mmse_pilots_apply_cfo(device float*                lse    [[buffer(0)]],
                                  device const float*          cfo    [[buffer(1)]], // [1]
                                  constant mmse_pilots_params& p      [[buffer(2)]],
                                  uint2                        gid    [[thread_position_in_grid]])
{
    if ((gid.y >= p.nof_dmrs_symb) || (gid.x >= p.nof_layers * p.nof_pilots)) {
        return;
    }
    // The symbol's start epoch is derived from (numerology, CP) here (batch 5g); it used to be a load
    // from the host-uploaded array. gid.y is below nof_dmrs_symb <= 4, so the index is a real entry of
    // dmrs_symb, and the helper clamps it anyway.
    const float  epoch = ocudu_mmse_symbol_start_epoch(p.numerology, p.cp_extended, p.dmrs_symb[gid.y]);
    const float  theta = -6.283185307179586F * epoch * cfo[0];
    const float2 ph    = float2(cos(theta), sin(theta));

    const ulong base = (static_cast<ulong>(gid.y) * p.nof_layers * p.nof_pilots) * 2 + static_cast<ulong>(gid.x) * 2;
    const float2 v   = float2(lse[base], lse[base + 1]);
    lse[base]     = v.x * ph.x - v.y * ph.y;
    lse[base + 1] = v.x * ph.y + v.y * ph.x;
}

/// \brief \c mmse_pilots_cfo AND \c mmse_pilots_apply_cfo in ONE dispatch (CE fusion, 2026-10-07).
///
/// WHY THIS PAIR, AND WHY IT IS SAFE. They are adjacent in the extraction encoder and the second one
/// needs exactly one scalar the first one produces, so the intervening dispatch boundary costs a full
/// dispatch to order a single float. The dependency analysis ranked this the best NEW fusion in the
/// estimator: both kernels live in this file (so the per-file math mode is shared and unchanged), the
/// consumer is element-local with a fixed expression per element, and - the part that decides it - the
/// reduction is reproduced VERBATIM:
///
///   * \c red[mmse_cfo_tg_size], the same \c i += mmse_cfo_tg_size stride, the same group/layer loops,
///     the same 8-stage tree and the same thread-0 atan2/average. The accumulation ORDER does not move,
///     which is the property the pair is otherwise famous for breaking (see the note above
///     mmse_pilots_cfo: changing how that sum COMPILES moved the CFO by 1 ulp and flipped published bf16
///     values, which is why the epoch span is a parameter and why this file is strict).
///   * the apply phase is the old 2-D grid turned into a flat loop over the same (layer*pilot, symbol)
///     pairs, each thread doing the same cos/sin and the same complex multiply on the same element.
///
/// WHY THE THREADGROUP IS 256 AND WHY IT MUST STAY 256. \c mmse_pilots_cfo's tree is sized
/// \c mmse_cfo_tg_size and every thread publishes one partial, so the thread count is part of the
/// arithmetic, not a performance choice. The apply loop strides by the same constant.
///
/// THE BARRIER IS THE FUSION'S WHOLE POINT, and it is a stronger primitive than what it replaces: an
/// inter-dispatch \c MTLBarrierScopeBuffers only orders memory, while this platform records that such a
/// barrier "does not deliver that write" between two dispatches of one encoder (see
/// port_channel_estimator_metal_mmse_impl.cpp:2211-2215). A threadgroup barrier inside ONE dispatch
/// orders both the memory and the threads that must observe it.
///
/// \note \c cfo[0] is still WRITTEN, not merely kept in a register: mmse_pilots_sigma2 (pilots.metal),
///       mmse_noise (reformat.metal, via cfo_dev) and the host all read this slot.
kernel void mmse_pilots_cfo_apply(device float*                lse    [[buffer(0)]],
                                  device float*                cfo    [[buffer(1)]], // [1]: the CFO
                                  constant mmse_pilots_params& p      [[buffer(2)]],
                                  device const float*          prev   [[buffer(3)]], // previous hop's slot
                                  uint                         tid    [[thread_position_in_threadgroup]])
{
    threadgroup float2 red[mmse_cfo_tg_size];

    // The carry branch is mmse_pilots_cfo's, verbatim - including the unconditional write - and it
    // RETURNS: a hop with fewer than two DM-RS symbols has no phase ramp to measure, and the host's
    // apply pass on such a hop rotates by whatever the slot holds, so there is nothing to fuse here.
    if (p.nof_dmrs_symb < 2) {
        if (tid == 0) {
            cfo[0] = (prev != nullptr) ? prev[0] : 0.0F;
        }
        return;
    }

    const uint  nof_groups = (p.nof_layers + 1u) / 2u;
    const ulong sym0_base  = 0;
    const ulong sym1_base  = static_cast<ulong>(p.nof_layers) * p.nof_pilots * 2;
    const float dt         = p.epoch_span;

    float cfo_sum = 0.0F;
    for (uint g = 0; g != nof_groups; ++g) {
        const uint l0 = 2 * g;
        const uint l1 = min(2 * g + 2u, p.nof_layers);

        float2 acc = float2(0.0F, 0.0F);
        for (uint l = l0; l != l1; ++l) {
            const ulong lb = static_cast<ulong>(l) * p.nof_pilots * 2;
            for (uint i = tid; i < p.nof_pilots; i += mmse_cfo_tg_size) {
                const float2 a = float2(lse[sym1_base + lb + 2 * i], lse[sym1_base + lb + 2 * i + 1]);
                const float2 b = float2(lse[sym0_base + lb + 2 * i], lse[sym0_base + lb + 2 * i + 1]);
                acc += float2(a.x * b.x + a.y * b.y, a.y * b.x - a.x * b.y);
            }
        }

        red[tid] = acc;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint s = mmse_cfo_tg_size / 2; s != 0u; s >>= 1) {
            if (tid < s) {
                red[tid] += red[tid + s];
            }
            threadgroup_barrier(mem_flags::mem_threadgroup);
        }
        if (tid == 0) {
            const float phase = atan2(red[0].y, red[0].x);
            cfo_sum += (dt != 0.0F) ? (phase / 6.283185307179586F / dt) : 0.0F;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (tid == 0) {
        cfo[0] = cfo_sum / static_cast<float>(nof_groups);
    }

    // mem_device, not mem_threadgroup: cfo[0] is DEVICE memory, and every thread of the apply phase
    // below reads it. This one barrier carries both halves of what the removed dispatch boundary used
    // to provide - visibility of the store, and the ordering that says it has happened.
    threadgroup_barrier(mem_flags::mem_device);

    const float cfo_now = cfo[0];
    const uint  nof_pairs = p.nof_layers * p.nof_pilots;
    for (uint y = 0; y != p.nof_dmrs_symb; ++y) {
        const float  epoch = ocudu_mmse_symbol_start_epoch(p.numerology, p.cp_extended, p.dmrs_symb[y]);
        const float  theta = -6.283185307179586F * epoch * cfo_now;
        const float2 ph    = float2(cos(theta), sin(theta));
        for (uint x = tid; x < nof_pairs; x += mmse_cfo_tg_size) {
            const ulong base = (static_cast<ulong>(y) * p.nof_layers * p.nof_pilots) * 2 + static_cast<ulong>(x) * 2;
            const float2 v   = float2(lse[base], lse[base + 1]);
            lse[base]     = v.x * ph.x - v.y * ph.y;
            lse[base + 1] = v.x * ph.y + v.y * ph.x;
        }
        // The next symbol's phasor differs, so no thread may still be reading for the previous y.
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
}

/// ---- Glue #2 (S-7f-5u): the device writes the engine's pilot vectors ---------------------------
///
/// The engine's weights are applied to a BLOCK layout (y) that groups the hop's pilots by block,
/// while this file produces the HOP layout ([symbol][layer][pilot]). The host used to convert
/// between them - twice over: the device result was copied back into pilots_lse_view, and
/// stage_engine_group() then copied pilots_lse_view into the y slots. This kernel does the same
/// conversion where both ends already live: it reads the device's own output and writes the slots
/// the weights kernel reads.
///
/// The host's staging (stage_engine_group(), legacy branch) is the specification:
///     yp = gpu_y + (sys_offset + i_layer) * n_blk * 2 * Ls + b * 2 * Ls
///     yp[2 * (i_symbol * npf + j)] = pilots_lse_view[i_symbol][i_layer][(gb_start + b * b_prb) * comb + j]
///                                     * inv_beta                     (the DM-RS to data scaling)
/// and every field below is one of its terms. The pilot index is expanded rather than kept as a
/// subspan, which is the only re-indexing: (gb_start + b * b_prb) * comb + j == pilot_base + b * npf + j.
///
/// Three regions the host writes and this kernel must reproduce EXACTLY, because the apply kernel
/// reads whatever is there (a non-finite leftover reaches h through 0 * inf = NaN):
///   - the rows past the group's own pilot count (row >= nof_symb * npf) - the pad of a merged
///     batch's narrower tail group, which the host memsets per block;
///   - the block slots a merged tail group does not fill (b >= n_blk_real) - the host memsets the
///     tail group's whole y region before staging it;
///   - everything else is the pilot value times inv_beta.
///
/// One thread per (row, block, layer): the row is the contiguous axis so consecutive threads write
/// consecutive pairs.
struct mmse_scatter_params {
    uint  nof_layers;   // Tx layers = systems of this group
    uint  nof_symb;     // DM-RS symbols of the hop (the first dimension of the LSE layout)
    uint  nof_pilots;   // pilots per (symbol, layer) of the WHOLE hop
    uint  npf;          // pilots one block carries per DM-RS symbol of THIS group = b_prb * ncomb
    uint  pilot_base;   // first pilot of this group inside the hop = gb_start * ncomb
    uint  n_blk_slots;  // block slots per system (the engine's stride: a merged tail group carries
                        // the standard block count while filling only n_blk_real of them)
    uint  n_blk_real;   // blocks this group really fills; the remaining slots are zeroed
    uint  Ls;           // rows of one block slot (the engine's L: n_blk_real * nof_symb * npf with
                        // the merged tail's rows padded up to the standard geometry)
    float inv_beta;     // 1 / beta_scaling, the DM-RS to data scaling
};

kernel void mmse_pilots_scatter_y(device const float*           lse [[buffer(0)]],
                                  device float*                 y   [[buffer(1)]],
                                  constant mmse_scatter_params& p   [[buffer(2)]],
                                  uint3                         gid [[thread_position_in_grid]])
{
    const uint i_layer = gid.z;
    const uint b       = gid.y;
    const uint k       = gid.x; // row of the block slot: i_symb * npf + j
    if ((i_layer >= p.nof_layers) || (b >= p.n_blk_slots) || (k >= p.Ls)) {
        return;
    }
    device float* dst = y + (static_cast<ulong>(i_layer) * p.n_blk_slots + b) * 2 * p.Ls;
    if ((b >= p.n_blk_real) || (k >= p.nof_symb * p.npf)) {
        dst[2 * k]     = 0.0F;
        dst[2 * k + 1] = 0.0F;
        return;
    }
    const uint  i_symb = k / p.npf;
    const uint  j      = k - i_symb * p.npf;
    const ulong src =
        (static_cast<ulong>(i_symb) * p.nof_layers + i_layer) * p.nof_pilots + p.pilot_base + b * p.npf + j;
    dst[2 * k]     = lse[2 * src] * p.inv_beta;
    dst[2 * k + 1] = lse[2 * src + 1] * p.inv_beta;
}

/// ---- S-7f-5w: the hop's noise variance, computed where its inputs already are -------------------
///
/// `estimate_sigma2()` on the host is the last CPU computation on the estimator's IQ-to-LLR path: it
/// smooths the least-squares pilots in frequency (virtual edge pilots + a raised-cosine filter) and
/// then runs the classical noise estimator on the smoothed pilots. Both halves are here, riding the
/// SAME command buffer the pilot extraction already commits and waits for, so the host reads one
/// float instead of computing it (measured on air: 3.3 us per hop).
///
/// ---- TERMINATION AND BOUNDS ARE PARAMETER-INDEPENDENT (hard rule, see the plan's 48.131) --------
/// A GPU kernel that does not finish takes the WEDGE with it: the command buffer never completes, the
/// window server blocks on the GPU and the machine freezes, and only a power cycle recovers it
/// (measured). A wrong parameter must therefore be able to produce a WRONG NUMBER and nothing else:
///   - every loop bound is a compile-time constant (the same maxima the buffers are sized with); the
///     parameters only ever SKIP or BREAK inside those bounds;
///   - every index is clamped into the buffers' maxima before it is used, for reads and for writes;
///   - the threadgroup size is a compile-time constant and is never read back from
///     [[threads_per_threadgroup]], whose scalar form was never established to be safe;
///   - no thread returns before a threadgroup_barrier.
///
/// ---- Numerics: tolerance, not bit-exactness (see the file header and the plan's rule) -----------
/// sigma2 reaches the output only through A's diagonal, where it carries a weight of ~1e-3 (the
/// noise-to-pilot-power ratio) against unit-magnitude off-diagonal entries - an amplification of
/// about one, not the cond_2(A) ~ 2e4 of the correlation kernels. On top of that, the device cannot
/// reproduce libm's cos/sin/atan2 or the host's floating-point contraction exactly, which is the same
/// reason the K0-a pilots themselves are accepted on a tolerance. The gate is therefore the
/// OCUDU_CE_SIGMA2_CHECK probe plus the decision-level A/B (capture_gates.sh sig2), while the
/// byte-identical gates (k0d/k0dm) keep working unchanged: both of their routes read the SAME sigma2.

/// Threadgroup sizes of the two kernels below. Compile-time constants on purpose: they stride the
/// walks, so a zero here would be an infinite loop.
/// \note The sizes and the upper bounds they clamp against are declared at the TOP of this file
///       (mmse_max_*): mmse_pilots_lse() needs them for the received-pilot store.

struct mmse_sigma2_params {
    uint  nof_dmrs_symb; // DM-RS symbols of the hop
    uint  nof_layers;    // Tx layers
    uint  nof_pilots;    // pilots per (symbol, layer)
    uint  nof_v_pilots;  // virtual pilots per edge (at most 12)
    uint  filter_len;    // raised-cosine filter length (odd, at most 31)
    uint  nof_cdm;       // CDM groups (the received pilots are indexed by group)
    // Number of pilots the mean power divides its sum by, i.e. the host's nof_power_pilots
    // (nof_dmrs_symb * nof_layers * nof_pilots, in that order of operations). 0 means "no mean and no
    // ratio wanted"; both slots are then left at zero.
    //
    // /!\ THIS STRUCT IS MIRRORED, and so are mmse_sigma2_dims and mmse_sigma2_clamp below:
    // ocudu_mmse_pilots_power.metal (which owns the mean-power kernel and is the file compiled with
    // -fno-fast-math) carries its own copy, and the host mirror is mmse_sigma2_params_t in
    // ocudu_metal_mmse_engine.mm. MSL gives these files no shared header, so the three copies are kept
    // in step BY HAND: the static_asserts pin the size, the host pins the offsets.
    uint  nof_power_pilots;
    uint  compensate_cfo;
    float beta;          // DM-RS to data amplitude scaling
    float inv_beta;      // 1 / beta: the caller scales the pilots by it BEFORE smoothing (see below)
    // Slot symbol index of each hop DM-RS symbol (the CFO phasor of estimate_noise() uses the SLOT
    // symbol, not the hop-local one).
    uint dmrs_symb[4];
    // Symbol start epochs travel as (numerology, CP type) - see ocudu_mmse_epochs.h - instead of as a
    // 14-float array the host had to upload (batch 5g). Appended, so the host's offsets are unchanged.
    uint numerology;   // mu of the transmission (subcarrier_spacing enum value)
    uint cp_extended;  // 1 for extended cyclic prefix (12 symbols per slot), 0 for normal
};
// The host mirrors this layout in mmse_sigma2_params_t (ocudu_metal_mmse_engine.mm) and passes it with
// setBytes, so a field added on one side only would silently shift every field after it - and so does
// a same-size swap, which the size assert below cannot see. The host pins the offsets for that reason.
static_assert(sizeof(mmse_sigma2_params) == 64, "mmse_sigma2_params must stay in step with its host mirror");


/// \brief Complex product of two interleaved pairs.
///
/// NOT `a * b`: Metal's vector `operator*` is COMPONENT-WISE, so `float2 * float2` would give
/// (a.x*b.x, a.y*b.y) - a mistake this file made once, against a C++ reference that used std::complex
/// semantics and therefore agreed with the host while the kernel did not (found by the L1 GPU run).
static inline float2 mmse_cmul(float2 a, float2 b)
{
    return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

/// The parameters as the kernels use them: every field clamped into the compile-time maxima above, so
/// that a caller's mistake cannot become an out-of-range index (let alone a loop that never ends).
struct mmse_sigma2_dims {
    uint nof_dmrs_symb;
    uint nof_layers;
    uint nof_pilots;
    uint nof_v_pilots;
    uint filter_len;
    uint nof_cdm;
};

static inline mmse_sigma2_dims mmse_sigma2_clamp(constant mmse_sigma2_params& p)
{
    mmse_sigma2_dims d;
    d.nof_dmrs_symb = min(p.nof_dmrs_symb, mmse_max_dmrs_symb);
    d.nof_layers    = min(p.nof_layers, mmse_max_layers);
    d.nof_pilots    = min(p.nof_pilots, mmse_max_pilots_symb);
    d.nof_v_pilots  = min(p.nof_v_pilots, mmse_max_v_pilots);
    d.filter_len    = min(p.filter_len, mmse_max_filter_len);
    d.nof_cdm       = min(p.nof_cdm, mmse_max_cdm);
    return d;
}

/// Evaluates the value the host's enlarged array holds at \c j: the pilots in the middle, the
/// extrapolated virtual pilots at either end, and ZERO outside - the host's convolution_same() treats
/// the outer partial-overlap region as zero-padded, and the virtual pilots only cover \c nof_v_pilots
/// of it (nof_v_pilots <= filter_len / 2). \c j may be negative.
/// \note The dimensions are passed BY VALUE: MSL requires an explicit address space on reference
/// parameters, and this struct is a handful of integers.
static inline float2 mmse_sigma2_extended(device const float*      lse,
                                          threadgroup const float* fit,
                                          mmse_sigma2_dims         d,
                                          uint                     i_base,
                                          int                      j)
{
    const int npf = static_cast<int>(d.nof_pilots);
    const int nv  = static_cast<int>(d.nof_v_pilots);
    if ((j >= nv) && (j < nv + npf)) {
        const ulong src = static_cast<ulong>(i_base) * d.nof_pilots + static_cast<uint>(j - nv);
        return float2(lse[2 * src], lse[2 * src + 1]);
    }
    // Virtual pilot: the same straight line the host fits on the edge window (abs and unwrapped
    // argument), sampled at the requested position. fit[] = {slope_abs, inter_abs, slope_arg,
    // inter_arg} of the start window in [0, 4) and of the end window in [4, 8).
    float x = 0.0F;
    uint  f = 0;
    if (j < nv) {
        x = static_cast<float>(j - nv); // host: i_virtual = i_pilot - nof_v_pilots
        f = 0;
    } else if (j < nv + npf + nv) {
        x = static_cast<float>(j - npf); // host: i_virtual = i_pilot + nof_v_pilots
        f = 4;
    } else {
        return float2(0.0F, 0.0F); // outside the enlarged array: zero padding
    }
    const float rho   = fit[f + 0] * x + fit[f + 1];
    const float phase = fit[f + 2] * x + fit[f + 3] + ((rho > 0.0F) ? 0.0F : 3.14159265358979323846F);
    return float2(cos(phase), sin(phase)) * fabs(rho);
}

/// \brief Frequency-domain smoothing of one (symbol, layer): the virtual pilots of both edges plus the
/// raised-cosine convolution, exactly as apply_fd_smoothing(...strategy=filter...) does it.
///
/// One threadgroup per (symbol, layer), each with mmse_smooth_tg_size threads (the host dispatches
/// exactly that many). The filter coefficients come from the host (they depend only on the hop's
/// geometry), so nothing of filter_type() has to be reproduced here.
kernel void mmse_pilots_fd_smooth(device const float*          lse      [[buffer(0)]],
                                  device float*                smoothed [[buffer(1)]],
                                  device const float*          filt     [[buffer(2)]],
                                  constant mmse_sigma2_params& p        [[buffer(3)]],
                                  uint                         tid      [[thread_position_in_threadgroup]],
                                  uint                         tgid     [[threadgroup_position_in_grid]])
{
    const mmse_sigma2_dims d      = mmse_sigma2_clamp(p);
    const uint             i_symb = (d.nof_layers != 0u) ? (tgid / d.nof_layers) : 0u;
    const uint             i_lay  = (d.nof_layers != 0u) ? (tgid % d.nof_layers) : 0u;
    if ((i_symb >= d.nof_dmrs_symb) || (i_lay >= d.nof_layers) || (d.nof_pilots == 0u)) {
        return; // before any barrier: nothing below runs for this threadgroup
    }
    const uint i_base = i_symb * d.nof_layers + i_lay;
    const int  nv     = static_cast<int>(d.nof_v_pilots);

    threadgroup float fit[8];

    if (tid == 0) {
        // Least-squares straight line through the edge windows, on |.| and on the unwrapped argument
        // (add_v_pilots() -> compute_v_pilots(), the x axis being the index inside the window).
        for (uint which = 0; which != 2u; ++which) {
            const uint  first     = (which == 0u) ? 0u : (d.nof_pilots - d.nof_v_pilots);
            const float nvf       = static_cast<float>(d.nof_v_pilots);
            const float mean_x    = nvf * (nvf - 1.0F) / 2.0F / nvf;
            const float norm_x_sq = (nvf - 1.0F) * nvf * (2.0F * nvf - 1.0F) / 6.0F;
            const float denom     = norm_x_sq - nvf * mean_x * mean_x;
            float       sum_abs   = 0.0F;
            float       sum_arg   = 0.0F;
            float       dot_abs   = 0.0F;
            float       dot_arg   = 0.0F;
            float       arg_prev  = 0.0F;
            float       k_unwrap  = 0.0F;
            for (uint t = 0; t != mmse_max_v_pilots; ++t) {
                if (t >= d.nof_v_pilots) {
                    break;
                }
                const ulong src = static_cast<ulong>(i_base) * d.nof_pilots + first + t;
                const float re  = lse[2 * src];
                const float im  = lse[2 * src + 1];
                const float a   = atan2(im, re);
                if (t != 0u) {
                    const float jump = a - arg_prev;
                    if (fabs(jump) > 3.14159265358979323846F) {
                        k_unwrap -= copysign(1.0F, jump);
                    }
                }
                const float arg = a + 2.0F * k_unwrap * 3.14159265358979323846F;
                arg_prev        = a;
                const float ab  = sqrt(re * re + im * im);
                sum_abs += ab;
                sum_arg += arg;
                dot_abs += ab * static_cast<float>(t);
                dot_arg += arg * static_cast<float>(t);
            }
            const float mean_abs  = sum_abs / nvf;
            const float mean_arg  = sum_arg / nvf;
            const float slope_abs = (denom != 0.0F) ? ((dot_abs - mean_x * mean_abs * nvf) / denom) : 0.0F;
            const float slope_arg = (denom != 0.0F) ? ((dot_arg - mean_x * mean_arg * nvf) / denom) : 0.0F;
            fit[which * 4 + 0]    = slope_abs;
            fit[which * 4 + 1]    = mean_abs - slope_abs * mean_x;
            fit[which * 4 + 2]    = slope_arg;
            fit[which * 4 + 3]    = mean_arg - slope_arg * mean_x;
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    const int npf    = static_cast<int>(d.nof_pilots);
    const int center = static_cast<int>(d.filter_len) / 2;
    for (int m = static_cast<int>(tid); m < npf; m += static_cast<int>(mmse_smooth_tg_size)) {
        float2 acc = float2(0.0F, 0.0F);
        for (uint k = 0; k != mmse_max_filter_len; ++k) {
            if (k >= d.filter_len) {
                break;
            }
            const float2 v = mmse_sigma2_extended(lse, fit, d, i_base, m + nv + center - static_cast<int>(k));
            const float  w = filt[k];
            acc += v * w;
        }
        // The host smooths the pilots the caller has already scaled by 1/beta (see
        // estimate_sigma2(): "The caller has already applied the DM-RS to data scaling (1 / beta) to
        // the LSE pilots"), and the noise estimator then multiplies by beta/nof_dmrs_symb - the two
        // cancel. This kernel reads the UNSCALED device LSE, so the scaling has to happen here or the
        // reconstruction is beta^2 off (measured on the first GPU run: sigma2 7.3% high; the filter is
        // linear, so scaling the output is the same arithmetic as scaling the input).
        device float* dst = smoothed + (static_cast<ulong>(i_base) * d.nof_pilots + static_cast<uint>(m)) * 2;
        dst[0]            = acc.x * p.inv_beta;
        dst[1]            = acc.y * p.inv_beta;
    }
}

/// \brief The sigma2 reduction's whole work item, in a function.
///
/// A function rather than the body of the kernel below so that the fused sigma2+EPRE dispatch
/// (RANK 4, further down) runs THIS code and not a copy of it: a fusion's only claim is that it
/// computes what the two dispatches computed, and one implementation is the strongest form of
/// that claim (the same rule mmse_corr_a_rhp_block() follows in ocudu_mmse_corr.metal).
///
/// \param red the caller's threadgroup scratch: mmse_sigma2_tg_size / 32 floats, one partial per
///            SIMD group. Passed in rather than declared here so the fused kernel can give each
///            phase its own array.
static inline void mmse_pilots_sigma2_body(device const float*          smoothed,
                                           device const float*          ref,
                                           device const float*          rx,
                                           device const float*          cfo,
                                           device float*                out,
                                           constant mmse_sigma2_params& p,
                                           threadgroup float*           red,
                                           uint                         tid,
                                           uint                         lane,
                                           uint                         sgi)
{

    const mmse_sigma2_dims d         = mmse_sigma2_clamp(p);
    const float            scaling   = (d.nof_dmrs_symb != 0u) ? (p.beta / static_cast<float>(d.nof_dmrs_symb)) : 0.0F;
    const uint             nof_pairs = (d.nof_layers + 1u) / 2u;
    float                  sigma2    = 0.0F;

    // The start epoch of each of the hop's DM-RS symbols, derived once per thread (batch 5g) instead
    // of loaded from the host-uploaded array inside the pilot loop. The slot symbol index is clamped
    // exactly as it was at the load site: it comes from the caller, and an out-of-range one must read
    // the wrong epoch, not memory outside anything.
    float ep[mmse_max_dmrs_symb];
    for (uint s = 0; s != mmse_max_dmrs_symb; ++s) {
        const uint i_slot = min(p.dmrs_symb[s], mmse_max_slot_symb - 1u);
        ep[s]             = ocudu_mmse_symbol_start_epoch(p.numerology, p.cp_extended, i_slot);
    }

    // Every loop below is bounded by a compile-time constant; the parameters only skip iterations.
    for (uint pair = 0; pair != mmse_max_layers / 2; ++pair) {
        if ((pair >= nof_pairs) || (d.nof_pilots == 0u) || (d.nof_dmrs_symb == 0u)) {
            break;
        }
        const uint l0    = 2u * pair;
        const uint l1    = ((l0 + 2u) < d.nof_layers) ? (l0 + 2u) : d.nof_layers;
        // The received pilots of a pair are those of its CDM group.
        const uint i_cdm = (d.nof_cdm != 0u) ? min(pair, d.nof_cdm - 1u) : 0u;
        const bool pair2 = (l1 - l0) == 2u;

        float energy = 0.0F;
        for (uint i = tid; i < d.nof_pilots; i += mmse_sigma2_tg_size) {
            // scaled[l][i] = SUM over symbols of filtered[s][l][i] * scaling, as the host accumulates it.
            float2 scaled0 = float2(0.0F, 0.0F);
            float2 scaled1 = float2(0.0F, 0.0F);
            for (uint s = 0; s != mmse_max_dmrs_symb; ++s) {
                if (s >= d.nof_dmrs_symb) {
                    break;
                }
                // NOTE the l0 term: the layout is [symbol][layer][pilot], so the pair's first layer is
                // at s * nof_layers + l0 - dropping l0 made every pair but the first read layers 0 and 1
                // (found by the CPU-side comparison of this kernel against the host's estimate_noise()).
                const ulong  base = (static_cast<ulong>(s) * d.nof_layers + l0) * d.nof_pilots + i;
                const float2 f0   = float2(smoothed[2 * base], smoothed[2 * base + 1]) * scaling; // layer l0
                scaled0           = (s == 0u) ? f0 : (f0 + scaled0);
                if (pair2) {
                    const float2 f1 = float2(smoothed[2 * (base + d.nof_pilots)],
                                             smoothed[2 * (base + d.nof_pilots) + 1]) *
                                      scaling;
                    scaled1 = (s == 0u) ? f1 : (f1 + scaled1);
                }
            }
            for (uint s = 0; s != mmse_max_dmrs_symb; ++s) {
                if (s >= d.nof_dmrs_symb) {
                    break;
                }
                const ulong ib = (static_cast<ulong>(s) * d.nof_layers + l0) * d.nof_pilots + i;
                // The phasor is applied to EACH layer's regenerated pilots before they are summed
                // (compensate_cfo_and_accumulate()/estimate_noise() both rotate per layer).
                float2 ph = float2(1.0F, 0.0F);
                if (p.compensate_cfo != 0u) {
                    const float theta = 6.283185307179586F * ep[s] * cfo[0];
                    ph                = float2(cos(theta), sin(theta));
                }
                float2 predicted = mmse_cmul(float2(ref[2 * ib], ref[2 * ib + 1]), scaled0);
                predicted        = float2(predicted.x * ph.x - predicted.y * ph.y,
                                          predicted.x * ph.y + predicted.y * ph.x);
                if (pair2) {
                    float2 p1 = mmse_cmul(float2(ref[2 * (ib + d.nof_pilots)], ref[2 * (ib + d.nof_pilots) + 1]),
                                          scaled1);
                    p1        = float2(p1.x * ph.x - p1.y * ph.y, p1.x * ph.y + p1.y * ph.x);
                    // The host accumulates the pair as (second layer) + (first layer).
                    predicted = p1 + predicted;
                }
                const ulong  irx = (static_cast<ulong>(s) * d.nof_cdm + i_cdm) * d.nof_pilots + i;
                const float2 r   = float2(rx[2 * irx], rx[2 * irx + 1]);
                const float2 n   = r - predicted;
                energy += n.x * n.x + n.y * n.y;
            }
        }
        // ---- The hop's energy for this layer pair, reduced ------------------------------------------
        // SIMD-group reduction (2026-09-20, under the ruling that took the line off the byte-exact
        // gate, design document 5.8.19). This used to be a 256-entry threadgroup tree: eight stages,
        // each with its own threadgroup_barrier, ten barriers per layer pair. simd_sum() combines the
        // 32 lanes of a SIMD group IN REGISTERS - no barrier, no threadgroup memory - so only ONE
        // partial per SIMD group has to be published and the tree over those is a second shuffle. Two
        // barriers replace ten. The order changes, which the gate now allows and the value net judges.
        const float v = simd_sum(energy);
        if (lane == 0u) {
            red[sgi] = v;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (sgi == 0u) {
            float t = (lane < (mmse_sigma2_tg_size / 32u)) ? red[lane] : 0.0F;
            t       = simd_sum(t);
            if (lane == 0u) {
                const float total = t;
                const bool  ok    = isfinite(total) && (total != 0.0F);
                sigma2 += ok ? (total / static_cast<float>(d.nof_pilots * d.nof_dmrs_symb * (l1 - l0))) : 0.0F;
            }
        }
        // Before the next pair publishes into red[] again.
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    if (tid == 0u) {
        out[0] = (nof_pairs == 0u) ? 0.0F : (sigma2 / static_cast<float>(nof_pairs));
    }
}

/// \brief The classical noise variance of the hop: one threadgroup reduces the whole hop.
///
/// Reproduces estimate_sigma2()'s structure: the layers are processed in CDM PAIRS, each pair gives one
/// noise energy (the difference between the received pilots and the pilots regenerated from the
/// smoothed channel estimates, summed over the DM-RS symbols), and the caller averages the pairs.
kernel void mmse_pilots_sigma2(device const float*          smoothed [[buffer(0)]],
                               device const float*          ref      [[buffer(1)]],
                               device const float*          rx       [[buffer(2)]],
                               device const float*          cfo      [[buffer(3)]],
                               device float*                out      [[buffer(4)]],
                               constant mmse_sigma2_params& p        [[buffer(5)]],
                               uint                         tid      [[thread_position_in_threadgroup]],
                               uint                         lane     [[thread_index_in_simdgroup]],
                               uint                         sgi      [[simdgroup_index_in_threadgroup]])
{
    threadgroup float red[mmse_sigma2_tg_size / 32u]; // one partial per SIMD group (see below)

    mmse_pilots_sigma2_body(smoothed, ref, rx, cfo, out, p, red, tid, lane, sgi);
}

/// Parameters of the EPRE reduction: the [symbol][CDM group][pilot] extent of the received pilots it
/// walks. Appended as a struct of its own rather than reusing mmse_sigma2_params because the host
/// mirror (mmse_epre_params_t in ocudu_metal_mmse_engine.mm) is then trivially small and cannot drift
/// with a field added for another kernel.
struct mmse_epre_params {
    uint nof_dmrs_symb; // DM-RS symbols of the hop
    uint nof_cdm;       // CDM groups of the hop (the received pilots are indexed by group)
    uint nof_pilots;    // pilots per (symbol, group)
};

/// \brief The hop's EPRE sum: SUM of |rx|^2 over the received DM-RS pilots. One threadgroup.
///
/// The estimator's base class accumulates its EPRE statistic from the received pilots it extracts
/// (port_channel_estimator_average_impl::compute_hop_submit()). A hop whose received pilots the DEVICE
/// builds - mmse_pilots_lse() above writes them - has no host copy to accumulate, so the same sum is
/// reduced here, in the extraction's own command buffer, from the very array that kernel just wrote
/// (the host then adds it to the statistic exactly where its own per-symbol terms used to go, and the
/// final division by the hop's pilot count is unchanged).
///
/// It is a REPORTING value (EPRE reaches the channel state information and the debug dump, never the
/// LLR path), and this reduction is deliberately NOT bit-identical to the host's: that one walks each
/// DM-RS symbol with ocuduvec::average_power(), a SIMD-vectorized accumulation with its own lane
/// order, and multiplies the mean back by the length; this is a strided sum with a tree reduction
/// over the same values. The difference is in the last bits - the acceptance the device RSRP and the
/// device TA already have. It is a kernel of its own, and not a line in mmse_pilots_sigma2() or in
/// mmse_pilots_power(), because those two produce DATA-PATH values (the noise variance and the
/// diagonal loading of A): adding arithmetic there moves the published estimate (see the file header
/// and mmse_pilots_power.metal).
/// \brief The EPRE reduction's whole work item, in a function - see mmse_pilots_sigma2_body() for
/// why these bodies are functions and what that buys the fused dispatch.
static inline void mmse_pilots_epre_body(device const float*        rx,
                                         device float*              epre,
                                         constant mmse_epre_params& p,
                                         threadgroup float*         red,
                                         uint                       tid,
                                         uint                       lane,
                                         uint                       sgi)
{

    // Clamped into the buffers' maxima before anything is read: a caller's mistake must be able to
    // produce a wrong number and nothing else (see the safety note above the constants).
    const uint ns   = min(p.nof_dmrs_symb, mmse_max_dmrs_symb);
    const uint ncdm = min(p.nof_cdm, mmse_max_cdm);
    const uint npf  = min(p.nof_pilots, mmse_max_pilots_symb);
    // Bounded by MAX_DMRS_SYMBOLS * (MAX_LAYERS / 2) * MAX_NOF_PILOTS_SYMBOL = 26592, and the walk
    // strides by a compile-time threadgroup size, so the loop always terminates.
    const uint total = ns * ncdm * npf;

    float acc = 0.0F;
    for (uint i = tid; i < total; i += mmse_sigma2_tg_size) {
        acc += rx[2 * i] * rx[2 * i] + rx[2 * i + 1] * rx[2 * i + 1];
    }

    // SIMD-group reduction for the same reason as mmse_pilots_sigma2() above: ten threadgroup barriers
    // become two, and the lanes combine in registers. The comment above already accepts a different
    // summation order for this reduction, so this only shortens the barrier chain.
    const float v = simd_sum(acc);
    if (lane == 0u) {
        red[sgi] = v;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (sgi == 0u) {
        float t = (lane < (mmse_sigma2_tg_size / 32u)) ? red[lane] : 0.0F;
        t       = simd_sum(t);
        if (lane == 0u) {
            epre[0] = t;
        }
    }
}
kernel void mmse_pilots_epre(device const float*        rx   [[buffer(0)]], // [symb][cdm][pilot], cf32
                             device float*              epre [[buffer(1)]], // ONE float
                             constant mmse_epre_params& p    [[buffer(2)]],
                             uint                       tid  [[thread_position_in_threadgroup]],
                             uint                       lane [[thread_index_in_simdgroup]],
                             uint                       sgi  [[simdgroup_index_in_threadgroup]])
{
    threadgroup float red[mmse_sigma2_tg_size / 32u]; // one partial per SIMD group (see below)

    mmse_pilots_epre_body(rx, epre, p, red, tid, lane, sgi);
}

// ---------------------------------------------------------------------------------------------------
// RANK 4 (CE fusion, 2026-10-07): the noise variance and the EPRE sum in ONE dispatch.
//
// WHY. Both are one threadgroup of mmse_sigma2_tg_size threads reducing the hop's pilots, both are
// dispatched at the SAME site (the extraction's own command buffer), and NOTHING passes between them:
// sigma2 WRITES out[0] and reads smoothed / ref / rx / cfo; EPRE writes epre[0] and reads rx. The
// received pilots are the only array they share, and only for reading. So the boundary between them
// orders nothing - it is a dispatch because they were written as two kernels.
//
// WHY IT NEEDS NO REORDERING AND NO NEW BARRIER, which is what makes this pair different from the
// others ranked in the design document: EPRE's own note says it "reads rx_buf, so it goes AFTER the
// barrier the sigma2 block already puts between the extraction and its consumers" - and a fused kernel
// placed where sigma2 is sits after exactly that barrier. The sigma2 site also comes BEFORE
// mmse_pilots_power (which writes out[1] of the same buffer this kernel writes out[0] of), so no
// consumer sees a different ordering either.
//
// HOW. Each phase calls the same body its own kernel calls, with its OWN threadgroup scratch, so
// neither phase can disturb the other's published partials. Both walk `tid` with the same
// `i += mmse_sigma2_tg_size` stride and reduce with the same simd_sum tree, over the same 256 threads:
// the thread count and the SIMD-group layout are part of both reductions, and this dispatch has
// exactly the geometry the two separate ones had (one threadgroup, mmse_sigma2_tg_size threads).
//
// \warning Dispatch ONE threadgroup of mmse_sigma2_tg_size threads. Neither phase is written for any
//          other count: the stride, the red[] sizes and the simd_sum grouping all follow from it.
kernel void mmse_pilots_sigma2_epre(device const float*          smoothed [[buffer(0)]],
                                    device const float*          ref      [[buffer(1)]],
                                    device const float*          rx       [[buffer(2)]],
                                    device const float*          cfo      [[buffer(3)]],
                                    device float*                out      [[buffer(4)]],
                                    constant mmse_sigma2_params& p        [[buffer(5)]],
                                    device float*                epre     [[buffer(6)]],
                                    constant mmse_epre_params&   q        [[buffer(7)]],
                                    uint                         tid      [[thread_position_in_threadgroup]],
                                    uint                         lane     [[thread_index_in_simdgroup]],
                                    uint                         sgi      [[simdgroup_index_in_threadgroup]])
{
    // One scratch array per phase. They are separate rather than shared because the two reductions
    // publish into red[] at different points - sigma2 once per layer pair, EPRE once at the end - and a
    // shared array would need a barrier this kernel otherwise does not have to reason about at all.
    threadgroup float red_sigma2[mmse_sigma2_tg_size / 32u];
    threadgroup float red_epre[mmse_sigma2_tg_size / 32u];

    mmse_pilots_sigma2_body(smoothed, ref, rx, cfo, out, p, red_sigma2, tid, lane, sgi);
    mmse_pilots_epre_body(rx, epre, q, red_epre, tid, lane, sgi);
}
