// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief MMSE correlation matrices, built on the device (K0-d).
///
/// The 2D MMSE weights are W = R_hp . A^-1, and both matrices are analytic: every element is the
/// product of a time correlation and a frequency correlation, each a closed-form function of the
/// distance between two DM-RS symbols and two pilot subcarriers. The host used to evaluate those
/// products in nested loops per hop - O(L^2) time-correlations times O(nout * L) frequency ones,
/// with the memory traffic of two matrices per system - and then copy the result into the engine
/// slots, which was the single largest CPU block of the estimator ([mmse_time_sum] stage + corr).
///
/// Nothing in the product needs the received signal: the geometry (which slot symbols carry DM-RS,
/// which subcarriers carry pilots) and the statistics (the maximum Doppler shift and the RMS delay
/// spread, both fixed constants in v1, and the noise variance, which K4 already produces on the
/// device) are the whole input. So the matrices are built where they are consumed, and the host
/// never touches them.
///
/// The kernel reproduces the host arithmetic expression for expression - the same integer
/// difference cast to float, the same order of the multiplies, the same literals - so that A and
/// R_hp are bit-identical to build_correlation_matrices().

#include <metal_stdlib>
using namespace metal;

struct mmse_corr_params {
    uint  nof_systems; // systems of the batch (the second grid dimension)
    uint  npt;      // DM-RS symbols of the hop (the time dimension of the block)
    uint  npf;      // pilots per DM-RS symbol (the frequency dimension of the block)
    uint  ncomb;    // pilots per PRB of a DM-RS symbol (the DM-RS comb size)
    uint  nf;       // subcarriers of the block (nout = nf * 14)
    uint  L;        // matrix order: npt * npf
    // Row stride of BOTH destination slots: A is [Ls][Ls] and R_hp is [Ns][Ls]. The two matrices
    // share the stride because the host stages them that way (stage_engine_group(): `row = rp_slot +
    // o * Ls`) and because every consumer reads them that way (mmse_weights.metal: `rp = r_hp + sys *
    // nout * L + row * L`; mmse_weights_matrix.metal: row stride Lp). It is the SLOT's stride, which
    // is >= L: a merged batch tucks a narrower edge block (order L_e) into the standard group's slots
    // (stride L_std), and the matrix flavor pads the block to ceil8. The pad is left untouched by
    // this kernel - the caller zeroes it.
    uint  Ls;       // row stride of the A and R_hp slots (>= L)
    // Distance between two systems of the batch. The engine call that consumes these slots uses the
    // PACKED order the weights kernel expects ([sys][L][L] and [sys][nout][L]), while the slot's own
    // row stride may belong to a different geometry (a merged batch puts a narrower edge block into
    // the standard slot: Ls = L_std but the block order is L_e). Stepping the systems by L*L there
    // would walk into the middle of the standard group.
    uint  a_sys;    // spacing between A systems    (>= Ls * Ls)
    uint  r_sys;    // spacing between R_hp systems (>= Ns * Ls, Ns being the slot's output rows)
    float ts;       // slot symbol period in seconds, 1 / (scs_hz * 14)
    float scs_hz;   // subcarrier spacing in hertz
    float fd_hz;    // maximum Doppler shift (time correlation)
    float tau_rms_s;// RMS delay spread (frequency correlation)
    float sigma2;   // noise variance (diagonal loading of A): the host's value, or scalars[2] when asked
    float ridge;    // diagonal ridge, identical to the host's (A's diagonal is 1 + sigma2 + ridge)
    // When 1, the diagonal loading is read from the DEVICE buffer the A kernel receives as buffer(2)
    // (its element 2, the ratio the extraction's own command buffer computed) instead of from the
    // float above. That is what keeps the host out of the chain from the received grid to A: with the
    // device LSE and the device noise variance, sigma2 and its mean-power divisor are both device
    // scalars, and the ratio between them is the only thing A's diagonal wants. Only the A kernel
    // reads it; the R_hp kernel does not depend on the noise.
    //
    // scalars[2] is the host's quotient bit for bit, and that is a MEASURED property of the build, not
    // of the expression: ocudu_mmse_pilots.metal (which computes it) is compiled with -fno-fast-math,
    // because under Metal's default fast math that divide rounds differently from the host's in 28.4%
    // of 2^20 pairs - and this loading is amplified by cond_2(A) ~ 2e4 (S-7g-20). See that file.
    uint  sigma2_from_device;
    // Which element of that buffer holds the ratio (the estimator's is 2). A caller with no device
    // buffer says so with sigma2_from_device = 0; the engine binds the buffer either way, because an
    // unbound device pointer is undefined in MSL.
    uint  sigma2_slot;
    // Slot symbols carrying DM-RS in this hop, ascending (npt entries).
    uint  dmrs_slots[4];
    // Pilot positions within a PRB, ascending (npf / nprb entries).
    uint  pilot_re[12];
};

// The host mirrors this layout in mmse_corr_params_t (ocudu_metal_mmse_engine.mm) and passes it with
// setBytes, so a field added on one side only would silently shift every field after it.
static_assert(sizeof(mmse_corr_params) == 132, "mmse_corr_params must stay in step with its host mirror");

/// Two pi, as the float the host's TWOPI constant holds.
///
/// The host's TWOPI is `2.0F * static_cast<float>(M_PI)` (include/ocudu/support/math/math_utils.h),
/// and this is the same value bit for bit: (float)M_PI is 0x40490FDB and doubling it is exact, so the
/// product here reproduces the host's float multiply exactly. The kernels are compiled with strict
/// IEEE semantics (-fno-fast-math, see CMakeLists.txt) because the default fast math is free to
/// contract, reassociate and approximate these expressions - and a 1-ulp difference from the host is
/// amplified by the matrix inverse into ~1% of W and h.
constant float MMSE_TWOPI = as_type<float>(0x40C90FDBu);

/// The threadgroup size of every O1 and pair dispatch. It is a compile-time constant HERE because
/// work item identity is decoded from the threadgroup INDEX and the element index from the thread's
/// position inside it: a host that dispatched a different size would mis-index the matrices, and both
/// sides deriving "256" separately is one more chance for them to disagree (dev doc 6.174).
constant uint MMSE_CORR_TPT = 256u;

/// Real part of the exponential-PDP time correlation (identical to the host's rt_corr).
static inline float mmse_rt_corr(float delta_t_s, float fd_hz)
{
    const float x = MMSE_TWOPI * delta_t_s * fd_hz;
    return 1.0F / (1.0F + x * x);
}

/// Real part of the exponential-PDP frequency correlation (identical to the host's rf_corr).
static inline float mmse_rf_corr(float delta_f_hz, float tau_rms_s)
{
    const float x = MMSE_TWOPI * delta_f_hz * tau_rms_s;
    return 1.0F / (1.0F + x * x);
}

/// Subcarrier of the \c i_pilot -th pilot within the block: pilots are PRB-major, comb ascending,
/// exactly like the host's pilot_sc[].
static inline uint mmse_corr_pilot_subcarrier(constant mmse_corr_params& p, uint i_pilot)
{
    return (i_pilot / p.ncomb) * 12u + p.pilot_re[i_pilot % p.ncomb];
}

/// \brief Fills the A slot (row stride \c p.Ls ) of one system: A = kron(R_t_pp, R_f_pp) + (sigma2 + ridge) I.
///
/// The slot is assumed to be zeroed by the caller: this writes the L x L block only, and the
/// diagonal loading is added to the first L diagonal entries.
///
/// \c scalars is the caller's sigma2 buffer; the kernel reads \c scalars[p.sigma2_slot] when
/// \c p.sigma2_from_device is set, and \c p.sigma2 otherwise. The element is the noise-to-pilot-power
/// ratio the extraction's own command buffer produced, i.e. the same float the host would have passed
/// in \c p.sigma2 (see mmse_pilots_power) - reading it here is what lets A be built with the host
/// never having read the hop's noise variance.
/// \note The buffer is the BASE of the caller's allocation, never the element's own address: the
/// kernel indexes it with \c sigma2_slot, so an element address would read past the end.
kernel void mmse_corr_a(device float* a [[buffer(0)]],
                        constant mmse_corr_params& p [[buffer(1)]],
                        device const float* scalars [[buffer(2)]],
                        uint2 gid [[thread_position_in_grid]])
{
    // One thread per matrix element of one system: the second grid dimension is the SYSTEM, so the
    // whole batch is one dispatch (a dispatch per system cost more than the host loops it replaces).
    // EXPERIMENT (not committed): the grid covers the whole slot and this kernel writes the
    // blockdiag identity in the pad, so the pad's writer and the inversion's read are both inside the
    // command buffer instead of depending on the host store's visibility.
    const uint Ls = (p.Ls != 0u) ? p.Ls : p.L;
    if ((gid.x >= Ls * Ls) || (gid.y >= p.nof_systems)) {
        return;
    }
    device float* a_sys = a + (ulong)gid.y * p.a_sys;
    const uint    i     = gid.x;
    const uint    row   = i / Ls;
    const uint    col   = i % Ls;
    if ((row >= p.L) || (col >= p.L)) {
        a_sys[(ulong)row * Ls + col] = (row == col) ? 1.0f : 0.0f;
        return;
    }
    const uint t1  = row / p.npf;
    const uint f1  = row % p.npf;
    const uint t2  = col / p.npf;
    const uint f2  = col % p.npf;

    const int dt = (int)p.dmrs_slots[t1] - (int)p.dmrs_slots[t2];
    const float rt = mmse_rt_corr((float)abs(dt) * p.ts, p.fd_hz);

    const int df = (int)mmse_corr_pilot_subcarrier(p, f1) - (int)mmse_corr_pilot_subcarrier(p, f2);
    const float rf = mmse_rf_corr((float)abs(df) * p.scs_hz, p.tau_rms_s);

    // The host adds the loading to the correlation's own diagonal (R_pp has unit diagonal), so the
    // value there is 1 + sigma2 + ridge.
    const float sigma2 = (p.sigma2_from_device != 0u) ? scalars[p.sigma2_slot] : p.sigma2;
    float v = rt * rf;
    if (row == col) {
        v += sigma2 + p.ridge;
    }
    a_sys[(ulong)row * p.Ls + col] = v;
}

/// \brief Fills the R_hp slot (row stride \c p.Ls , like A) of one system: R_hp[o][k] = rt(sym(o) - t_k) * rf(sc(o) - f_k).
///
/// Rows are (slot symbol, subcarrier) in symbol-major order, columns are (DM-RS symbol, pilot) -
/// the same indexing the host's build_correlation_matrices() uses.
kernel void mmse_corr_r_hp(device float* r_hp [[buffer(0)]],
                           constant mmse_corr_params& p [[buffer(1)]],
                           uint2 gid [[thread_position_in_grid]])
{
    const uint nout = p.nf * 14u;
    if ((gid.x >= nout * p.L) || (gid.y >= p.nof_systems)) {
        return;
    }
    device float* r_sys = r_hp + (ulong)gid.y * p.r_sys;
    const uint    i     = gid.x;
    const uint    o     = i / p.L;
    const uint    col   = i % p.L;
    const uint sym = o / p.nf;
    const uint sc  = o % p.nf;
    const uint t2  = col / p.npf;
    const uint f2  = col % p.npf;

    const int dt = (int)sym - (int)p.dmrs_slots[t2];
    const float rt = mmse_rt_corr((float)abs(dt) * p.ts, p.fd_hz);

    const int df = (int)sc - (int)mmse_corr_pilot_subcarrier(p, f2);
    const float rf = mmse_rf_corr((float)abs(df) * p.scs_hz, p.tau_rms_s);

    // Row stride Ls, NOT the slot's output-row count: R_hp[o][k] is stored row-major with the same
    // stride as A (see the struct). Stepping the rows by the output count wrote o * Ns instead, so
    // only the first L rows landed inside the slot and every row past the first L*L entries was
    // written elsewhere in the buffer (measured: 2916 of 27216 non-zero, 2916 = L * L).
    r_sys[(ulong)o * p.Ls + col] = rt * rf;
}

// ---------------------------------------------------------------------------------------------------
// The O1 work item and the geometry its dispatch is built from.
//
// These are functions, not part of the kernel below, for one reason: "one dispatch" is only worth
// anything if it computes what two dispatches computed, and the strongest form of that guarantee is a
// single implementation of "compute an element of A or of R_hp" that BOTH the single-group kernel and
// the fused pair kernel (RANK 3, further down) call. A copy with the same expressions would be a
// promise; a shared body is a fact.
/// \brief Threadgroups ONE A block needs: its Ls x Ls elements, rounded up to whole threadgroups.
static inline uint mmse_corr_tgs_a(constant mmse_corr_params& p)
{
    const uint Ls = (p.Ls != 0u) ? p.Ls : p.L;
    return (Ls * Ls + MMSE_CORR_TPT - 1u) / MMSE_CORR_TPT;
}

/// \brief Threadgroups ONE R_hp block needs: its (nf * 14) x L elements, rounded up.
static inline uint mmse_corr_tgs_r(constant mmse_corr_params& p)
{
    return (p.nf * 14u * p.L + MMSE_CORR_TPT - 1u) / MMSE_CORR_TPT;
}

/// \brief Threadgroups per (matrix, system) block: the grid is sized for the WIDER of the two
/// matrices, so A's blocks and R_hp's blocks are handed the same lane count and the narrower one
/// sends the lanes it does not need home (see the guard in mmse_corr_a_rhp_block).
static inline uint mmse_corr_tgs_wide(constant mmse_corr_params& p)
{
    const uint a = mmse_corr_tgs_a(p);
    const uint r = mmse_corr_tgs_r(p);
    return (a > r) ? a : r;
}

/// \brief ONE (matrix, system) block of the O1 build - the whole of the work item, in a function.
///
/// It is a function rather than the body of the kernel below so that the fused PAIR build (RANK 3,
/// further down) runs the same code instead of a copy of it: two correlation groups fused into one
/// dispatch must compute what two dispatches computed, and the strongest way to guarantee that is to
/// have exactly one implementation of "compute an element of A or of R_hp".
///
/// \param block index in the [0, 2 * p.nof_systems) layout: below \c p.nof_systems it is A's system
///              \c block, at or above it R_hp's system \c block - p.nof_systems .
/// \param lane  the threadgroup's lane inside that block (0 .. tgs_wide - 1).
/// \param i     the element this thread owns inside the block: \c lane * TPT + (gid_x % TPT),
///              with TPT = MMSE_CORR_TPT.
static inline void mmse_corr_a_rhp_block(device float*              a,
                                         device float*              r_hp,
                                         constant mmse_corr_params& p,
                                         device const float*        scalars,
                                         uint                       i,
                                         uint                       block,
                                         uint                       lane)
{
    const uint Ls        = (p.Ls != 0u) ? p.Ls : p.L;
    const uint a_elems   = Ls * Ls;
    const uint nout      = p.nf * 14u;
    const uint rhp_elems = nout * p.L;
    // A's blocks need `tgs_a` threadgroups, R_hp's need `tgs_r`; the grid is sized for the wider of the
    // two, so the narrower matrix's blocks receive LANES THEY DO NOT NEED. Return before touching
    // anything: an out-of-range lane would compute an out-of-range element index from `lane * MMSE_CORR_TPT`,
    // which lands in the NEXT system's slot rather than harmlessly past the end.
    //
    // This guard is also the reason a first version of this kernel measured SLOWER than the two it
    // replaces: without it, A's blocks were each handed ceil(27216/256)=107 threadgroups instead of
    // ceil(2916/256)=12, so 190 threadgroups per dispatch were launched, found nothing to do and
    // returned - and their launch is not free (dev doc 6.177).
    const uint my_tgs = (block < p.nof_systems) ? mmse_corr_tgs_a(p) : mmse_corr_tgs_r(p);
    if (lane >= my_tgs) {
        return;
    }

    if (block < p.nof_systems) {
        // ---- A: the mmse_corr_a element, expression for expression ----------------------------------
        if (i >= a_elems) {
            return;
        }
        device float* a_sys = a + (ulong)block * p.a_sys;
        const uint    row   = i / Ls;
        const uint    col   = i % Ls;
        if ((row >= p.L) || (col >= p.L)) {
            a_sys[(ulong)row * Ls + col] = (row == col) ? 1.0f : 0.0f;
            return;
        }
        const uint t1 = row / p.npf;
        const uint f1 = row % p.npf;
        const uint t2 = col / p.npf;
        const uint f2 = col % p.npf;

        const int   dt = (int)p.dmrs_slots[t1] - (int)p.dmrs_slots[t2];
        const float rt = mmse_rt_corr((float)abs(dt) * p.ts, p.fd_hz);

        const int   df = (int)mmse_corr_pilot_subcarrier(p, f1) - (int)mmse_corr_pilot_subcarrier(p, f2);
        const float rf = mmse_rf_corr((float)abs(df) * p.scs_hz, p.tau_rms_s);

        const float sigma2 = (p.sigma2_from_device != 0u) ? scalars[p.sigma2_slot] : p.sigma2;
        float       v      = rt * rf;
        if (row == col) {
            v += sigma2 + p.ridge;
        }
        a_sys[(ulong)row * p.Ls + col] = v;
        return;
    }

    // ---- R_hp: the mmse_corr_r_hp element, expression for expression --------------------------------
    const uint sys = block - p.nof_systems;
    if ((sys >= p.nof_systems) || (i >= rhp_elems)) {
        return;
    }
    device float* r_sys = r_hp + (ulong)sys * p.r_sys;
    const uint    o     = i / p.L;
    const uint    col   = i % p.L;
    const uint    sym   = o / p.nf;
    const uint    sc    = o % p.nf;
    const uint    t2    = col / p.npf;
    const uint    f2    = col % p.npf;

    const int   dt = (int)sym - (int)p.dmrs_slots[t2];
    const float rt = mmse_rt_corr((float)abs(dt) * p.ts, p.fd_hz);

    const int   df = (int)sc - (int)mmse_corr_pilot_subcarrier(p, f2);
    const float rf = mmse_rf_corr((float)abs(df) * p.scs_hz, p.tau_rms_s);

    r_sys[(ulong)o * p.Ls + col] = rt * rf;
}

// ---------------------------------------------------------------------------------------------------
// O1 (dev doc 6.174): A and R_hp in ONE dispatch.
//
// WHY. The two kernels above have identical shapes - same parameter block, same second grid
// dimension (the system), one thread per output element - and their outputs are INDEPENDENT: A is
// L*L per system, R_hp is (nout*L) per system, and neither reads what the other writes. Dispatched
// separately they cost two dispatch boundaries per correlation build, and the air legs price a
// boundary at ~39us (p72/p73/p74: merged_hop 468.7 -> 703.4us as the front end's 14 transforms went
// from 1 dispatch to 7, with the threadgroup count unchanged) against the ~1.6us the same boundary
// costs off-line - a 24x gap that no measurement of the boundary itself explains, which is exactly
// why removing one is worth trying.
//
// HOW. One flat grid over [0, Ls*Ls + nout*L) with the system as the second dimension: an index
// below a_elems is an A element (and the pad inside Ls*Ls keeps the blockdiag identity, as the A
// kernel does), one above it is an R_hp element. Every thread computes exactly what its own kernel
// above computes, with the same expressions, so the two destinations end up bit-identical to the two
// dispatches' result - "one dispatch" here changes WHEN the work is issued, not what is computed.
//
// \note The grids differ in size (Ls*Ls against nout*L), so the dispatch covers the union and the
//       guard below is that union's bound. Both original kernels already guard their own index, and
//       this one reproduces both guards: the pad of A is still written, which is what the inversion
//       reads.
kernel void mmse_corr_a_rhp(device float* a [[buffer(0)]],
                            device float* r_hp [[buffer(1)]],
                            constant mmse_corr_params& p [[buffer(2)]],
                            device const float* scalars [[buffer(3)]],
                            uint  gid_x [[thread_position_in_grid]],
                            uint  tgid [[threadgroup_position_in_grid]])
{
    // ONE DIMENSIONAL GRID OF THREADGROUPS. Work item identity comes from `tgid` and the threadgroup
    // size, never from gid.y: a threadgroup is either one lane of A's or one lane of R_hp's, and which
    // system it serves is decoded from its index.
    //
    // WHY IT IS BUILT THIS WAY. Two earlier layouts were dispatched, and the offline byte-for-byte arm
    // caught both:
    //   * both matrices end to end in gid.x with the system in gid.y - R_hp came out correct while A's
    //     SECOND system kept whatever the buffer held before the dispatch;
    //   * the matrix in gid.y (0 = A, 1..nof_systems = R_hp) on a 2-D grid of threadgroups - A's first
    //     system and BOTH systems' R_hp came out correct, A's second system was never written.
    // A missing write is invisible until something reads the slot, which is why the layout no longer
    // depends on how the driver maps a second grid dimension at all.
    //
    // LAYOUT: `tgs_wide` threadgroups per (matrix, system) block, blocks laid out as
    //   [0, nof_systems)                     -> A, system = block
    //   [nof_systems, 2 * nof_systems)       -> R_hp, system = block - nof_systems
    //
    // \warning Dispatch ONE dimensionally with
    //          `tgs_wide * 2 * nof_systems` threadgroups of MMSE_CORR_TPT threads, via dispatchThreadgroups().
    const uint tgs_wide = mmse_corr_tgs_wide(p);
    const uint block    = tgid / tgs_wide;
    const uint lane     = tgid % tgs_wide;
    // `gid_x` is the thread's position INSIDE its threadgroup (0..255) when the grid is one dimensional
    // of threadgroups, which is the only way this kernel may be dispatched (see the warning above).
    const uint i = lane * MMSE_CORR_TPT + (gid_x % MMSE_CORR_TPT);

    mmse_corr_a_rhp_block(a, r_hp, p, scalars, i, block, lane);
}

// ---------------------------------------------------------------------------------------------------
// RANK 3 (CE fusion, 2026-10-07): the TWO correlation groups of one fenced build in ONE dispatch.
//
// WHY. A hop carries up to two correlation groups - the standard blocks, and the narrower edge block
// tucked into the systems after them - and each group is one O1 dispatch (above). The two are
// independent: they write different systems of the same slots, and no element of either feeds the
// other. They already share everything a dispatch needs - the destination allocation, the slot
// strides, the scalars buffer - and what differs is the GEOMETRY (nof_systems, L, Ls, nf, npt, the
// DM-RS slots, the pilot positions), which is exactly what a second parameter block carries. Fusing
// them removes one dispatch boundary per hop from the correlation build, and it removes it from a
// boundary that is NOT ordered by anything today either: both groups are already encoded into the
// same command buffer, back to back, with no barrier between them.
//
// HOW. One flat grid of threadgroups over the CONCATENATION of the two groups' O1 grids:
//   [0, nof_tgs0)                             -> group 0, block/lane decoded from the index itself
//   [nof_tgs0, nof_tgs0 + tgs_wide(g1)*2*n1)  -> group 1, decoded from (index - nof_tgs0)
// and every threadgroup runs mmse_corr_a_rhp_block() - the SAME function the single-group kernel
// above runs, not a copy of it. One dispatch therefore changes WHEN the two groups' work is issued,
// not what either group computes.
//
// \note A group whose threadgroups the host over-counted is harmless: mmse_corr_a_rhp_block() guards
//       both `block` and `lane` and computes nothing outside its own matrices. A group it
//       UNDER-counted would leave slots unwritten, which the offline byte-for-byte arm and the
//       estimator's own pending_corr_check both read.
struct mmse_corr_pair_params {
    /// Threadgroups the whole of group 0 occupies: 2 * g[0].nof_systems * mmse_corr_tgs_wide(g[0]).
    /// Group 1's threadgroups follow it, so a threadgroup index below this one belongs to group 0.
    ///
    /// It is PASSED rather than derived because the host has to size the grid with it anyway
    /// (dispatchThreadgroups), and a second derivation of the same quantity is a second chance for the
    /// two sides to disagree. Group 1's threadgroup count is deliberately NOT passed: the host never
    /// needs it (the grid is the SUM of the two groups' counts, each derived on its own side from the
    /// same parameters with the same expression).
    uint             nof_tgs0;
    mmse_corr_params g[2];
};

static_assert(sizeof(mmse_corr_pair_params) == 268, "mmse_corr_pair_params must stay in step with its host mirror");

/// \warning Dispatch ONE dimensionally with
///          `nof_tgs0 + mmse_corr_tgs_wide(g[1]) * 2 * g[1].nof_systems` threadgroups of
///          MMSE_CORR_TPT threads,
///          via dispatchThreadgroups().
kernel void mmse_corr_a_rhp_pair(device float* a0 [[buffer(0)]],
                                 device float* r_hp0 [[buffer(1)]],
                                 device float* a1 [[buffer(2)]],
                                 device float* r_hp1 [[buffer(3)]],
                                 constant mmse_corr_pair_params& q [[buffer(4)]],
                                 device const float* scalars [[buffer(5)]],
                                 uint  gid_x [[thread_position_in_grid]],
                                 uint  tgid [[threadgroup_position_in_grid]])
{
    // Which group this threadgroup belongs to, and where it sits inside that group's own O1 grid.
    const uint gi    = (tgid < q.nof_tgs0) ? 0u : 1u;
    const uint local = (gi == 0u) ? tgid : (tgid - q.nof_tgs0);
    // The group's own threadgroup width, derived from its own parameters by the same expression the
    // single-group kernel uses - the one thing the two sides of this dispatch must agree on.
    const uint tgs_wide = mmse_corr_tgs_wide(q.g[gi]);
    const uint block    = local / tgs_wide;
    const uint lane     = local % tgs_wide;
    const uint i        = lane * MMSE_CORR_TPT + (gid_x % MMSE_CORR_TPT);

    if (gi == 0u) {
        mmse_corr_a_rhp_block(a0, r_hp0, q.g[0], scalars, i, block, lane);
    } else {
        mmse_corr_a_rhp_block(a1, r_hp1, q.g[1], scalars, i, block, lane);
    }
}
