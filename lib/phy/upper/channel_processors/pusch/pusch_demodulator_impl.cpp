// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief PUSCH demodulator implementation definition.

#include "pusch_demodulator_impl.h"
#include "ul_capture.h"
#include "ocudu/adt/format.h"
#include "ocudu/ocudulog/ocudulog.h"
#include "ocudu/ocuduvec/simd.h"
#include "ocudu/phy/phy_pipeline_contract.h"
#include "ocudu/phy/phy_pipeline_crossings.h"
#include "ocudu/phy/upper/channel_processors/pusch/pusch_codeword_buffer.h"
#include "ocudu/phy/upper/channel_processors/pusch/pusch_demodulator_notifier.h"
#include "ocudu/phy/upper/equalization/channel_equalizer_device_grid.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__SSE3__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

using namespace ocudu;

namespace {

/// A/B knob (documented in the plan, env only for debug and A/B): OCUDU_CE_CPU_CE=1 keeps the
/// per-symbol host gather even when the estimator offers device estimates, and keeps the estimator
/// itself on the host.
bool force_host_ch_estimates()
{
  static const bool forced = (std::getenv("OCUDU_CE_CPU_CE") != nullptr);
  return forced;
}

} // namespace

static void
revert_scrambling(span<log_likelihood_ratio> out, span<const log_likelihood_ratio> in, const bit_buffer& sequence)
{
  ocudu_assert(in.size() == out.size(),
               "Input size (i.e., {}) and output size (i.e., {}) must be equal.",
               in.size(),
               out.size());

  unsigned i      = 0;
  unsigned length = in.size();

#if defined(__AVX512F__) && defined(__AVX512BW__)
  // Number of bits that can be processed with an AVX512 register.
  static constexpr unsigned nof_bits_per_avx512 = 64;

  const __mmask64* avx512_sequence_ptr = reinterpret_cast<const __mmask64*>(sequence.get_buffer().data());
  for (unsigned i_end = (length / nof_bits_per_avx512) * nof_bits_per_avx512; i != i_end; i += nof_bits_per_avx512) {
    // Load 64 bits in a go as a mask.
    __mmask64 xor_mask = *(avx512_sequence_ptr++);

    // Convert XOR mask to 0xff (for 1s) and 0x00 (for 0s).
    __m512i mask = _mm512_movm_epi8(xor_mask);

    // Reverses bits within bytes.
    __m512i shuffle_idx = _mm512_set_epi8(
        // clang-format off
        0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
        0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
        0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07
        // clang-format on
    );
    mask = _mm512_shuffle_epi8(mask, shuffle_idx);

    // Load 64 soft bits.
    __m512i data = _mm512_loadu_si512(reinterpret_cast<const __m512i*>(in.data() + i));

    // Negate.
    data = _mm512_xor_si512(mask, data);

    // Add one.
    mask = _mm512_and_si512(mask, _mm512_set1_epi8(1));
    data = _mm512_add_epi8(mask, data);

    // Store register.
    _mm512_storeu_si512(reinterpret_cast<__m512i*>(out.data() + i), data);
  }
#endif // defined(__AVX512F__) && defined(__AVX512BW__)

#if defined(__AVX__) && defined(__AVX2__)
  // Number of bits that can be processed with an AVX register.
  static constexpr unsigned nof_bits_per_avx  = 32;
  const uint8_t*            avx2_sequence_ptr = sequence.get_buffer().data();

  for (unsigned i_byte = i / 8, i_end = (length / nof_bits_per_avx) * nof_bits_per_avx; i != i_end;
       i_byte += nof_bits_per_avx / 8, i += nof_bits_per_avx) {
    // Load sequence in different registers.
    __m256i mask = _mm256_setzero_si256();
    mask         = _mm256_insert_epi8(mask, avx2_sequence_ptr[i_byte + 0], 0);
    mask         = _mm256_insert_epi8(mask, avx2_sequence_ptr[i_byte + 1], 8);
    mask         = _mm256_insert_epi8(mask, avx2_sequence_ptr[i_byte + 2], 16);
    mask         = _mm256_insert_epi8(mask, avx2_sequence_ptr[i_byte + 3], 24);

    // Repeats each byte 8 times.
    __m256i shuffle_mask = _mm256_setr_epi8(
        // clang-format off
        0, 0, 0, 0, 0, 0, 0, 0,
        8, 8, 8, 8, 8, 8, 8, 8,
        0, 0, 0, 0, 0, 0, 0, 0,
        8, 8, 8, 8, 8, 8, 8, 8
        // clang-format on
    );
    mask = _mm256_shuffle_epi8(mask, shuffle_mask);

    // Selects each of the bits.
    __m256i bit_mask = _mm256_set_epi8(
        // clang-format off
        1, 2, 4, 8, 16, 32, 64, -128,
        1, 2, 4, 8, 16, 32, 64, -128,
        1, 2, 4, 8, 16, 32, 64, -128,
        1, 2, 4, 8, 16, 32, 64, -128
        // clang-format on
    );
    mask = _mm256_and_si256(bit_mask, mask);

    mask = ~_mm256_cmpeq_epi8(mask, _mm256_setzero_si256());

    // Load 64 soft bits.
    __m256i data = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in.data() + i));

    // Negate.
    data = _mm256_xor_si256(mask, data);

    // Add one.
    mask = _mm256_and_si256(mask, _mm256_set1_epi8(1));
    data = _mm256_add_epi8(mask, data);

    // Store register.
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out.data() + i), data);
  }
#endif // defined(__AVX__) && defined(__AVX2__)

#if defined(__SSE2__) && defined(__SSE3__)
  // Number of bits that can be processed with an SSE register.
  static constexpr unsigned nof_bits_per_sse = 16;

  for (unsigned i_byte = i / 8, i_end = (length / nof_bits_per_sse) * nof_bits_per_sse; i != i_end;
       i_byte += 2, i += nof_bits_per_sse) {
    uint8_t byte0 = sequence.get_byte(i_byte);
    uint8_t byte1 = sequence.get_byte(i_byte + 1);
    int32_t c     = static_cast<int32_t>(byte0) + (static_cast<int32_t>(byte1) << 8);

    // Preload bits of interest in the 16 LSB.
    __m128i mask = _mm_set1_epi32(c);
    mask         = _mm_shuffle_epi8(mask, _mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1));

    // Mask each bit.
    mask = _mm_and_si128(mask, _mm_set_epi64x(0x0102040810204080, 0x0102040810204080));

    // Get non zero mask.
    mask = _mm_cmpeq_epi8(mask, _mm_set_epi64x(0x0102040810204080, 0x0102040810204080));

    // Load input.
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in.data() + i));

    // Negate.
    v = _mm_xor_si128(mask, v);

    // Add one.
    mask = _mm_and_si128(mask, _mm_set1_epi8(1));
    v    = _mm_add_epi8(v, mask);

    _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data() + i), v);
  }
#endif // defined(__SSE2__) && defined(__SSE3__)

#ifdef __aarch64__
  // Number of bits that can be processed with a SIMD register.
  static constexpr unsigned nof_bits_per_simd = 16;

  for (unsigned i_byte = 0, i_end = (length / nof_bits_per_simd) * nof_bits_per_simd; i != i_end;
       i_byte += 2, i += nof_bits_per_simd) {
    uint8_t byte0 = sequence.get_byte(i_byte);
    uint8_t byte1 = sequence.get_byte(i_byte + 1);
    int32_t c     = static_cast<int32_t>(byte0) + (static_cast<int32_t>(byte1) << 8);

    // Preload bits of interest in the 16 LSB.
    uint32x2_t c_dup_u32 = vdup_n_u32(c);
    uint8x16_t mask_u8 =
        vcombine_u8(vdup_lane_u8(vreinterpret_u8_u32(c_dup_u32), 0), vdup_lane_u8(vreinterpret_u8_u32(c_dup_u32), 1));

    // Create bit masks.
    const uint8_t    bit_masks[8] = {0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01};
    const uint8x16_t bit_masks_u8 = vcombine_u8(vcreate_u8(*(reinterpret_cast<const uint64_t*>(bit_masks))),
                                                vcreate_u8(*(reinterpret_cast<const uint64_t*>(bit_masks))));
    // Mask each bit.
    mask_u8 = vandq_u8(mask_u8, bit_masks_u8);

    // Get non zero mask.
    mask_u8 = vceqq_u8(mask_u8, bit_masks_u8);

    // Load input.
    int8x16_t v = vld1q_s8(reinterpret_cast<const int8_t*>(in.data() + i));

    // Negate.
    v = veorq_s8(vreinterpretq_s8_u8(mask_u8), v);

    // Add one.
    int8x16_t one_s8 = vandq_s8(vreinterpretq_s8_u8(mask_u8), vdupq_n_s8(1));
    v                = vaddq_s8(v, one_s8);

    // Store the result.
    vst1q_s8(reinterpret_cast<int8_t*>(out.data() + i), v);
  }
#endif // __aarch64__

  // Apply remaining bits.
  for (; i != length; ++i) {
    out[i] = in[i].to_value_type() * ((sequence.extract(i, 1) == 1) ? -1 : 1);
  }
}

static float filter_infinite_and_accumulate(unsigned& count, span<const float> input)
{
  float    sum = 0;
  unsigned i   = 0;

#if OCUDU_SIMD_F_SIZE
  const simd_f_t simd_infinity     = ocudu_simd_f_set1(std::numeric_limits<float>::infinity());
  const simd_f_t simd_neg_infinity = ocudu_simd_f_set1(-std::numeric_limits<float>::infinity());
  const simd_i_t simd_one          = ocudu_simd_i_set1(1);

  if (input.size() > 2 * OCUDU_SIMD_F_SIZE) {
    simd_i_t simd_count = ocudu_simd_i_set1(0);
    simd_f_t simd_sum   = ocudu_simd_f_set1(0.0);
    for (unsigned i_end = (input.size() / OCUDU_SIMD_F_SIZE) * OCUDU_SIMD_F_SIZE; i != i_end; i += OCUDU_SIMD_F_SIZE) {
      simd_f_t in = ocudu_simd_f_loadu(&input[i]);

      simd_sel_t isnormal_mask =
          ocudu_simd_sel_and(ocudu_simd_f_gt(simd_infinity, in), ocudu_simd_f_lt(simd_neg_infinity, in));

      simd_sum   = ocudu_simd_f_select(simd_sum, ocudu_simd_f_add(simd_sum, in), isnormal_mask);
      simd_count = ocudu_simd_i_select(simd_count, ocudu_simd_i_add(simd_count, simd_one), isnormal_mask);
    }

    std::array<float, OCUDU_SIMD_F_SIZE> temp_sum;
    ocudu_simd_f_storeu(temp_sum.data(), simd_sum);
    sum = std::accumulate(temp_sum.begin(), temp_sum.end(), 0.0F);
    std::array<int, OCUDU_SIMD_I_SIZE> temp_count;
    ocudu_simd_i_storeu(temp_count.data(), simd_count);
    count += std::accumulate(temp_count.begin(), temp_count.end(), 0);
  }
#endif // OCUDU_SIMD_F_SIZE

  for (unsigned i_end = input.size(); i != i_end; ++i) {
    // Exclude outliers with infinite variance. This makes sure that handling of the DC carrier does not skew
    // the SINR results.
    if (std::isinf(input[i])) {
      continue;
    }

    sum += input[i];
    ++count;
  }

  return sum;
}

bool pusch_demodulator_impl::serves_hop_in_place(const dmrs_pusch_estimator_results& est_results,
                                                 unsigned                            nof_ports,
                                                 unsigned                            nof_layers) const
{
  // The three conditions demodulate() checks, in one place: the knob that forces the host, the topology
  // the equalizer's kernel can read out of the estimator's buffer, and whether the estimator covered the
  // hop at all.
  return !force_host_ch_estimates() && equalizer->consumes_device_estimates(nof_ports, nof_layers) &&
         est_results.device_results_cover_last_estimate();
}

void pusch_demodulator_impl::demodulate(pusch_codeword_buffer&              codeword_buffer,
                                        pusch_demodulator_notifier&         notifier,
                                        const resource_grid_reader&         grid,
                                        const dmrs_pusch_estimator_results& est_results,
                                        const configuration&                config)
{
  // Number of receive antenna ports.
  auto nof_rx_ports = static_cast<unsigned>(config.rx_ports.size());

  // Debug probe (documented in the plan): OCUDU_PUSCH_FORCE_SERIAL=1 drives the classic
  // synchronous chain (one wait per stage and symbol) even with back ends that support the
  // deferred one, so an RX regression can be bisected between the two without rebuilding.
  static const bool force_serial = []() {
    const char* env = std::getenv("OCUDU_PUSCH_FORCE_SERIAL");
    return (env != nullptr) && (std::strtoul(env, nullptr, 10) != 0);
  }();

  // Fused (deferred) equalization + demapping: only when both backends support it and the
  // transform precoding path - which reads the equalized symbols on the CPU before the demapping -
  // is disabled.
  const bool deferred_chain = !force_serial && equalizer->supports_deferred_chain() &&
                              demapper->supports_deferred_chain() && !config.enable_transform_precoding;

  // \name FUSED equalization and demapping (metal_kernel_fusion M1, OCUDU_LANE_FUSE_EQDEMOD).
  ///
  /// On this route the equalizer's kernel computes the soft bits of the group itself and the demapper
  /// is not called for those symbols at all - one dispatch instead of two, and the equalized symbols
  /// never reach memory. That makes the route's preconditions stricter than the deferred chain's, and
  /// every one of them is a way the two stages are wired together here:
  ///
  ///  * ON BY DEFAULT since 2026-10-07 (user ruling), with `OCUDU_LANE_FUSE_EQDEMOD=0` as the
  ///    escape hatch. It was off while the route was being judged - two air pairs, 16QAM and 64QAM,
  ///    measured it a strict improvement (dispatches per hop 4.0000 -> 3.0000, lane busy -1.5..-1.9%,
  ///    the long tail 15..28% shorter, CRC the same tier, zero functional cost), so the delivery
  ///    default follows the evidence rather than the A/B convention. Every precondition below still
  ///    holds: where one fails, the two-stage route is what runs, and the log says which one failed;
  ///  * the modulation and the layer count are the fused kernel's scope (16QAM, one layer - see
  ///    channel_equalizer::supports_fused_demapping()), and the backend has to have the kernel;
  ///  * the EVM calculation reads the EQUALIZED SYMBOLS on the host in pass 3, and a fused dispatch
  ///    does not write them - so a configuration that asks for EVM stays on the two-stage route.
  ///    NOTHING ELSE DOES: the post-equalization SINR reduction reads the NOISE VARIANCES, and the
  ///    fused kernel keeps producing those. That is not a detail - it is the DEFAULT PUSCH SINR
  ///    method in this tree, so a route that dropped them would never run in the shipped
  ///    configuration, and one that ran and reported an infinite SINR would feed the uplink link
  ///    adaptation a value nothing measured.
  ///@{
  static const bool fuse_eq_demod = []() {
    // Default ON (see the note above): the environment variable is the ESCAPE HATCH, and the leg
    // protocol's control arm is `OCUDU_LANE_FUSE_EQDEMOD=0`. Same shape as the other route knobs of
    // this lane (OCUDU_EQ_DEFER_ENCODE, OCUDU_EQ_DIRECT_GRID): unset or non-zero means on, an
    // explicit 0 means off.
    const char* env = std::getenv("OCUDU_LANE_FUSE_EQDEMOD");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  const bool fused_chain = deferred_chain && fuse_eq_demod && (evm_calc == nullptr) &&
                           equalizer->supports_fused_demapping(config.modulation, nof_rx_ports, config.nof_tx_layers);
  ///@}

  // ONE definition, shared with serves_hop_in_place(): a strict caller asks the demodulator whether the
  // host would do the work, and the answer has to be what this function actually does.
  const bool estimates_read_in_place = serves_hop_in_place(est_results, nof_rx_ports, config.nof_tx_layers);
#if defined(OCUDU_METAL_STATS)
  // Whether this pass reads the channel estimates and the noise variances where they were produced.
  // When it does, the estimation does not have to complete before the demodulation - the device
  // queue orders the two stages, and running the pass while it finishes is the whole point of
  // deferring the estimation - so the estimator is left running. When it does not, this pass gathers
  // the values from host memory and the estimation must have published them first.
  //
  // Read ONLY by the routing report below, which exists only in a Metal-stats build
  // (ENABLE_METAL_STATS): declaring these unconditionally made a NON-Metal build fail on
  // -Werror=unused-variable, which is how Linux builds ocudu (measured on the Ubuntu build box,
  // 2026-09-21).
  const bool force_host_estimates_now = force_host_ch_estimates();
  const bool equalizer_reads_device   = equalizer->consumes_device_estimates(nof_rx_ports, config.nof_tx_layers);
  const bool estimator_published      = est_results.device_results_cover_last_estimate();
  // One-shot routing report (info level, so it lands in the log file): reading the estimates where
  // they were produced is what lets the estimation stay deferred, and the three conditions are
  // indistinguishable from the timings alone.
  static const bool estimates_route_logged = [&]() {
    ocudulog::fetch_basic_logger("PHY").info("PUSCH: estimates read {} of the demodulation (OCUDU_CE_CPU_CE={}, "
                                             "equalizer reads device={}, estimator published device={})",
                                             estimates_read_in_place ? "in place, before" : "from host memory, after",
                                             force_host_estimates_now,
                                             equalizer_reads_device,
                                             estimator_published);
    return true;
  }();
  (void)estimates_route_logged;
#endif
  if (!estimates_read_in_place) {
    (void)est_results.sync_device_estimates();
  }
  const bool use_device_noise_vars = estimates_read_in_place;

  // Whether the received symbols of this hop reach the equalizer through a device gather instead of
  // the host copy below. It needs the backend to accept the plan (see
  // channel_equalizer::consumes_gathered_symbols()) and the grid storage to be device-addressable.
  const resource_grid_device_view device_view   = grid.get_device_view();
  const bool                      device_gather = equalizer->supports_deferred_chain() &&
                             equalizer->consumes_gathered_symbols(nof_rx_ports, config.nof_tx_layers) &&
                             device_view.is_valid();

  // Initialize scrambling sequence. When msgA is sent over PUSCH, an alternative scrambling sequence is used, as per
  // TS 38.211 Section 6.3.1.1 Release 16.
  unsigned c_init  = to_underlying(config.rnti) * pow2(15) + config.n_id;
  bool     is_msgA = config.n_rapid.has_value();
  if (is_msgA) {
    c_init = to_underlying(config.rnti) * pow2(16) + *config.n_rapid * pow2(10) + config.n_id;
  }

  descrambler->init(c_init);

  // Prepare PRB active RE mask.
  re_prb_mask active_re_per_prb      = ~re_prb_mask();
  re_prb_mask active_re_per_prb_dmrs = ~get_dmrs_prb_mask(config.dmrs_type, config.nof_cdm_groups_without_data);

  // Prepare RE mask.
  re_symbol_mask_type re_mask      = config.rb_mask.kronecker_product<NOF_SUBCARRIERS_PER_RB>(active_re_per_prb);
  re_symbol_mask_type re_mask_dmrs = config.rb_mask.kronecker_product<NOF_SUBCARRIERS_PER_RB>(active_re_per_prb_dmrs);

  // Device gather plan of this hop: the received symbols (the equalizer's y input) are the one input
  // of the demodulation that comes straight out of the resource grid, and a backend that accepts the
  // plan reads them where the device wrote them instead of from the host copy get_ch_data_re() would
  // make for it. The plan describes the very same resource elements re_mask selects - the active RE
  // of a data PRB and of a DM-RS PRB - so the device gather produces the bytes the host gather would
  // have produced. It is built only when it is going to be used: it describes an allocation, and
  // building it costs a scan of that allocation.
  static const ch_gather_desc no_gather_plan;
  if (device_gather) {
    device_gather_plan = std::make_unique<ch_gather_desc>(device_view,
                                                          config.rb_mask,
                                                          config.start_symbol_index,
                                                          config.nof_symbols,
                                                          nof_rx_ports,
                                                          config.dmrs_symb_pos,
                                                          active_re_per_prb.to_uint64(),
                                                          active_re_per_prb_dmrs.to_uint64());
  }

  // Calculate the number of bits per RE and port.
  unsigned nof_bits_per_re = config.nof_tx_layers * get_bits_per_symbol(config.modulation);
  ocudu_assert(nof_bits_per_re > 0,
               "Invalid combination of transmit layers (i.e., {}) and modulation (i.e., {}).",
               config.nof_tx_layers,
               to_string(config.modulation));

  // Stats accumulators.
  unsigned total_evm_symbol_count     = 0;
  unsigned total_sinr_softbit_count   = 0;
  float    total_noise_var_accumulate = 0.0;
  float    total_evm_accumulate       = 0.0;

  // Number of OFDM symbols whose dispatches share a single wait: the deferred chain commits the
  // equalization and the demapping of a whole group and synchronizes once. Without it the group is
  // a single symbol and the code below reproduces the original per-symbol path call for call.
  // Debug probe (documented in the plan): OCUDU_PUSCH_DEFERRED_GROUP overrides the group size so a
  // suspicious RX regression can be bisected down to the per-symbol chain (1) without rebuilding.
  static const unsigned deferred_group_size = []() {
    const char* env = std::getenv("OCUDU_PUSCH_DEFERRED_GROUP");
    return (env != nullptr) ? static_cast<unsigned>(std::strtoul(env, nullptr, 10)) : max_deferred_group_symbols;
  }();
  const unsigned group_size = deferred_chain ? std::clamp(deferred_group_size, 1U, max_deferred_group_symbols) : 1;

  // One-shot routing diagnostic: the effective chain and, when it is the synchronous one, which
  // condition disabled it. It makes every run self-describing instead of relying on the shape of
  // the Metal commit/wait counters.
  static const bool routing_logged = [&]() {
    if (fused_chain) {
      ocudulog::fetch_basic_logger("PHY").info(
          "PUSCH: FUSED equalization + demapping chain enabled (OCUDU_LANE_FUSE_EQDEMOD, group of {} OFDM "
          "symbols, {}): the equalizer's kernel writes the soft bits and the demapper is not called",
          group_size,
          to_string(config.modulation));
    } else if (deferred_chain) {
      ocudulog::fetch_basic_logger("PHY").info("PUSCH: deferred chain enabled (group of {} OFDM symbols)", group_size);
    } else {
      ocudulog::fetch_basic_logger("PHY").info(
          "PUSCH: synchronous chain (forced {}, equalizer {}, demapper {}, transform precoding {})",
          force_serial,
          equalizer->supports_deferred_chain(),
          demapper->supports_deferred_chain(),
          config.enable_transform_precoding);
    }
    if (fuse_eq_demod && !fused_chain) {
      // The knob was set and the route was not taken: name the condition, because the run is then
      // indistinguishable from a control leg whose env assignment never reached the process - which
      // is exactly the mistake this workstream's leg protocol documents.
      ocudulog::fetch_basic_logger("PHY").info(
          "PUSCH: OCUDU_LANE_FUSE_EQDEMOD is set but the fused route is NOT taken (deferred chain {}, evm {}, "
          "backend supports {} for {} / {} layer(s))",
          deferred_chain,
          evm_calc != nullptr,
          equalizer->supports_fused_demapping(config.modulation, nof_rx_ports, config.nof_tx_layers),
          to_string(config.modulation),
          config.nof_tx_layers);
    }
    return true;
  }();
  (void)routing_logged;

  // Per-symbol data and stats of one group.
  struct symbol_state {
    unsigned    i_symbol             = 0;
    unsigned    nof_re               = 0;
    unsigned    llr_offset           = 0;
    span<cf_t>  eq                   = {};
    span<float> nv                   = {};
    unsigned    evm_symbol_count     = 0;
    unsigned    sinr_softbit_count   = 0;
    float       noise_var_accumulate = 0.0F;
    float       evm_accumulate       = 0.0F;
  };

  // Process the OFDM symbols of the slot in groups.
  for (unsigned group_begin = config.start_symbol_index, group_stop = config.start_symbol_index + config.nof_symbols;
       group_begin < group_stop;
       group_begin += group_size) {
    const unsigned group_end = std::min(group_begin + group_size, group_stop);

    std::array<symbol_state, max_deferred_group_symbols> symbols{};
    unsigned                                             nof_group_symbols = 0;

    // Pass 1: extract the channel data, equalize channels and, for each Tx layer, combine
    // contribution from all Rx antenna ports. With the deferred chain the equalization is only
    // submitted here, so the whole group is in flight before the single synchronization point.
    unsigned llr_offset = 0;
    for (unsigned i_symbol = group_begin; i_symbol != group_end; ++i_symbol) {
      // Select RE mask for the symbol.
      re_symbol_mask_type& symbol_re_mask = config.dmrs_symb_pos.test(i_symbol) ? re_mask_dmrs : re_mask;

      // Count the amount of active RE in the symbol.
      unsigned nof_re_symbol = symbol_re_mask.count();

      // Skip symbol if it does not contain data.
      if (nof_re_symbol == 0) {
        continue;
      }

      // Select the page-aligned region of the group buffers that holds this OFDM symbol: every
      // region - the LLRs included - starts on a page boundary, so the Metal kernels read and write
      // them in place. The LLR region is a page-aligned slot of its own (not a compact run of soft
      // bits) because that is what lets one batched dispatch write the soft bits of EVERY symbol of
      // the group: a staged layout would leave the kernel with no addressable destination.
      const unsigned i_group = nof_group_symbols++;
      symbol_state&  state   = symbols[i_group];
      state.i_symbol         = i_symbol;
      state.nof_re           = nof_re_symbol;
      state.llr_offset       = llr_offset;
      state.eq               = span<cf_t>(temp_eq_re)
                     .subspan(static_cast<size_t>(i_group) * eq_symbol_stride_re, nof_re_symbol * config.nof_tx_layers);
      state.nv = span<float>(temp_eq_noise_vars)
                     .subspan(static_cast<size_t>(i_group) * eq_symbol_stride_nv, nof_re_symbol * config.nof_tx_layers);
      llr_offset += llr_symbol_stride;

      ocudu_assert(nof_re_symbol <= max_symbol_re,
                   "The number of active RE of symbol {} (i.e., {}) exceeds the configured bandwidth (i.e., {}).",
                   i_symbol,
                   nof_re_symbol,
                   max_symbol_re);
      ocudu_assert(llr_offset <= max_deferred_group_symbols * llr_symbol_stride,
                   "The group of {} symbols needs {} soft bits, more than the {} available.",
                   max_deferred_group_symbols,
                   llr_offset,
                   max_deferred_group_symbols * llr_symbol_stride);

      // Look for DC (Direct Current) subcarrier only with transform precoding disabled. This step is skipped when
      // transform precoding is used, as forcing the DC to zero in that case may introduce non-linear distortion after
      // the inverse transform. The issue is particularly pronounced for narrowband PUSCH transmissions.
      std::optional<unsigned> dc_position = config.enable_transform_precoding ? std::nullopt : config.dc_position;

      // Extract channel estimates from the resource grid.
      interval<unsigned>      re_interval(config.rb_mask.find_lowest() * NOF_SUBCARRIERS_PER_RB,
                                     (config.rb_mask.find_highest() + 1) * NOF_SUBCARRIERS_PER_RB);
      re_symbol_mask_type     symbol_re_mask_local = symbol_re_mask.slice(re_interval.start(), re_interval.stop());
      std::optional<unsigned> dc_position_local    = std::nullopt;
      if (dc_position.has_value() && (re_interval.contains(*dc_position))) {
        dc_position_local = *dc_position - re_interval.start();
      }

      const channel_equalizer::ch_est_list& ch_estimates = get_ch_data_estimates(
          est_results, i_symbol, config.nof_tx_layers, symbol_re_mask_local, dc_position_local, config.rx_ports);

      // Extract the Rx port noise variances. When the equalizer reads the estimates off the device
      // and the estimator produced the variance there too, it is handed the device address instead:
      // the host copy is what costs a synchronization, so it is read only when it is the source
      // (a backend that does not use device estimates, or an estimator that did not produce one).
      const bool device_noise_vars = use_device_noise_vars && (&ch_estimates == &device_ch_estimates);
      for (unsigned i_port = 0; i_port != nof_rx_ports; ++i_port) {
        const float* dev_nv = device_noise_vars ? est_results.get_device_noise_variance(i_port) : nullptr;
        if (dev_nv != nullptr) {
          device_ch_estimates.set_device_noise_variance(i_port, dev_nv);
        } else {
          noise_var_estimates[i_port] = est_results.get_noise_variance(i_port);
        }
      }

      // Extract the data symbols, equalize channels and, for each Tx layer, combine contribution from all Rx antenna
      // ports. The extraction is skipped when the backend takes the received symbols off the device
      // grid: the plan below describes the very same resource elements, so the copy would be written
      // and then never read.
      const re_buffer_reader<cbf16_t>* ch_re = &ch_re_device_stub;
      if (!device_gather) {
        ch_re = &get_ch_data_re(grid, i_symbol, symbol_re_mask, config.rx_ports);
      }
      if (fused_chain) {
        // Fused route: the equalizer's dispatch writes the soft bits of THIS symbol directly into its
        // page-aligned slot of the group's LLR staging - the very slot pass 2 would have handed the
        // demapper, and the very slot pass 3 splay the codeword blocks out of. So pass 2 has nothing
        // left to do for this symbol and the demapper is not called at all (see the routing log).
        equalizer->set_device_grid(device_gather ? *device_gather_plan : no_gather_plan, i_symbol);
        equalizer->submit_fused(
            span<log_likelihood_ratio>(temp_llr).subspan(state.llr_offset, state.nof_re * nof_bits_per_re),
            state.eq,
            state.nv,
            *ch_re,
            ch_estimates,
            span<float>(noise_var_estimates).first(nof_rx_ports),
            1.0F,
            config.modulation);
      } else if (deferred_chain) {
        // Offer the backend the grid itself for this symbol. An empty plan is announced when this
        // symbol was gathered on the host, so a backend never keeps the plan of the previous one.
        equalizer->set_device_grid(device_gather ? *device_gather_plan : no_gather_plan, i_symbol);
        // Fused path: submit the equalization without waiting. The demapper dispatches on the
        // same command queue, so waiting for its command buffer also guarantees this one
        // completed; the equalized symbols and noise variances are read only after that wait.
        equalizer->submit(
            state.eq, state.nv, *ch_re, ch_estimates, span<float>(noise_var_estimates).first(nof_rx_ports), 1.0F);
      } else {
        // The synchronous route stages the received symbols itself, so the backend must not keep a
        // plan from an earlier symbol.
        equalizer->set_device_grid(no_gather_plan, i_symbol);
        equalizer->equalize(
            state.eq, state.nv, *ch_re, ch_estimates, span<float>(noise_var_estimates).first(nof_rx_ports), 1.0F);

        // Revert transform precoding for the entire OFDM symbol.
        if (config.enable_transform_precoding) {
          ocudu_assert(config.nof_tx_layers == 1,
                       "Transform precoding is only possible with one layer (i.e. {}).",
                       config.nof_tx_layers);
          precoder->deprecode_ofdm_symbol(state.eq, state.eq);
          precoder->deprecode_ofdm_symbol_noise(state.nv, state.nv);
        }

        // Estimate post equalization Signal-to-Interference-plus-Noise Ratio.
        if (compute_post_eq_sinr) {
          state.noise_var_accumulate += filter_infinite_and_accumulate(state.sinr_softbit_count, state.nv);
        }
      }
    }

    if (deferred_chain) {
      // The demapping of the group reads the equalized symbols and their noise variances, which the
      // equalization dispatches of this same group wrote. Both stages go into one command buffer
      // and the pipeline change inserts a memory barrier between them, so the hand-off is ordered
      // without waiting on the CPU and without depending on the command-queue ordering.

      // Pass 2: demap every symbol of the group. A whole OFDM symbol is dispatched as one command
      // buffer into its page-aligned staging region: how the codeword buffer splits a symbol into
      // blocks only materializes once its cursor advances, so that split is replayed by the
      // consumption pass below. On the FUSED route there is nothing to do here: the equalizer's own
      // dispatch already wrote every symbol's soft bits into the staging pass 3 reads.
      if (!fused_chain) {
        for (unsigned i_group = 0; i_group != nof_group_symbols; ++i_group) {
          const symbol_state&        state = symbols[i_group];
          span<log_likelihood_ratio> llrs =
              span<log_likelihood_ratio>(temp_llr).subspan(state.llr_offset, state.nof_re * nof_bits_per_re);
          demapper->submit(llrs, state.eq, state.nv, config.modulation);
        }
      }

      // Single synchronization point of the group. The demapper's wait also covers the
      // equalization command buffers: both stages dispatch on the same back-end queue and the
      // equalization of the whole group was committed first.
      demapper->wait();
      equalizer->wait();

      // Post-equalization SINR of every symbol of the group: the very same reduction as the
      // non-deferred path, moved past the wait so the equalized noise variances are guaranteed to
      // be visible.
      if (compute_post_eq_sinr) {
        for (unsigned i_group = 0; i_group != nof_group_symbols; ++i_group) {
          symbol_state& state = symbols[i_group];
          state.noise_var_accumulate += filter_infinite_and_accumulate(state.sinr_softbit_count, state.nv);
        }
      }
    }

    // Pass 3: consume the codeword blocks of every symbol of the group, in the original order.
    for (unsigned i_group = 0; i_group != nof_group_symbols; ++i_group) {
      symbol_state& state = symbols[i_group];

      // Counts the number of processed RE for the OFDM symbol.
      unsigned count_re_symbol = 0;

      // Process subcarriers in groups.
      while (count_re_symbol != state.nof_re) {
        // Calculate the remainder number of subcarriers to process for the current OFDM symbol.
        unsigned remain_nof_subc = state.nof_re - count_re_symbol;

        // Get a view of the codeword buffer destination.
        span<log_likelihood_ratio> codeword = codeword_buffer.get_next_block_view(remain_nof_subc * nof_bits_per_re);

        // Limit block size if the codeword block is smaller.
        ocudu_assert(codeword.size() % nof_bits_per_re == 0,
                     "The codeword block size (i.e., {}) must be multiple of the number of bits per RE (i.e., {}).",
                     codeword.size(),
                     nof_bits_per_re);

        // Select equalizer output.
        unsigned          nof_block_softbits    = codeword.size();
        unsigned          codeword_block_offset = count_re_symbol * config.nof_tx_layers;
        unsigned          codeword_block_size   = nof_block_softbits / get_bits_per_symbol(config.modulation);
        span<const cf_t>  eq_re_block           = state.eq.subspan(codeword_block_offset, codeword_block_size);
        span<const float> eq_noise_vars_block   = state.nv.subspan(codeword_block_offset, codeword_block_size);

        if (deferred_chain) {
          // The LLRs of this OFDM symbol were produced by the group dispatch, each in its own
          // page-aligned slot: take the block the codeword cursor is asking for.
          std::memcpy(codeword.data(),
                      temp_llr.data() + state.llr_offset + count_re_symbol * nof_bits_per_re,
                      nof_block_softbits);
        } else {
          // Build LLRs from channel symbols.
          demapper->demodulate_soft(codeword, eq_re_block, eq_noise_vars_block, config.modulation);
        }

        // Calculate EVM only if it is available.
        if (evm_calc) {
          state.evm_accumulate +=
              static_cast<float>(codeword_block_size) * evm_calc->calculate(codeword, eq_re_block, config.modulation);
          state.evm_symbol_count += codeword_block_size;
        }

        // Generate scrambling sequence.
        static_bit_buffer<pusch_constants::MAX_NOF_BITS_PER_OFDM_SYMBOL> scrambling_seq(nof_block_softbits);
        descrambler->generate(scrambling_seq);

        // Revert scrambling.
        revert_scrambling(codeword, codeword, scrambling_seq);

        // Increment the number of processed RE within the OFDM symbol.
        count_re_symbol += nof_block_softbits / nof_bits_per_re;

        // Update and notify statistics if it is the last processed block for the OFDM symbol. The provisional stats
        // must be notified earlier than the new processed block to ensure the stats are available upon the notification
        // of the results.
        if (count_re_symbol == state.nof_re) {
          // Prepare OFDM symbol stats and report.
          pusch_demodulator_notifier::demodulation_stats stats;
          if ((state.sinr_softbit_count != 0) && (state.noise_var_accumulate > 0.0)) {
            float mean_noise_var = state.noise_var_accumulate / static_cast<float>(state.sinr_softbit_count);
            stats.sinr_dB.emplace(-convert_power_to_dB(mean_noise_var));
          } else {
            stats.sinr_dB.emplace(std::numeric_limits<float>::infinity());
          }
          if (state.evm_symbol_count != 0) {
            stats.evm.emplace(state.evm_accumulate / static_cast<float>(state.evm_symbol_count));
          }
          notifier.on_provisional_stats(state.i_symbol, stats);

          // Prepare final stats.
          total_evm_symbol_count += state.evm_symbol_count;
          total_sinr_softbit_count += state.sinr_softbit_count;
          total_noise_var_accumulate += state.noise_var_accumulate;
          total_evm_accumulate += state.evm_accumulate;
        }

        // Notify a new processed block.
        // Debug capture of the soft bits (no-op unless OCUDU_UL_DUMP_LLR is set, and not judged by the
        // crossing contract - see the design document's ruling on debug captures).
        {
          phy_pipeline_crossings::scoped_debug_touches debug_capture;
          ul_capture::capture_llr(codeword);
        }

        codeword_buffer.on_new_block(codeword, scrambling_seq);
      }
    }
  }

  pusch_demodulator_notifier::demodulation_stats stats;
  if ((total_sinr_softbit_count != 0) && (total_noise_var_accumulate > 0.0)) {
    float mean_noise_var = total_noise_var_accumulate / static_cast<float>(total_sinr_softbit_count);
    stats.sinr_dB.emplace(-convert_power_to_dB(mean_noise_var));
  } else {
    stats.sinr_dB.emplace(std::numeric_limits<float>::infinity());
  }
  if (total_evm_symbol_count != 0) {
    stats.evm.emplace(total_evm_accumulate / static_cast<float>(total_evm_symbol_count));
  }

  notifier.on_end_stats(stats);
  codeword_buffer.on_end_codeword();
}

const re_buffer_reader<cbf16_t>&
pusch_demodulator_impl::get_ch_data_re(const resource_grid_reader&              grid,
                                       unsigned                                 i_symbol,
                                       const re_symbol_mask_type&               re_mask,
                                       const static_vector<uint8_t, MAX_PORTS>& rx_ports)
{
  // Extract RE boundaries.
  unsigned nof_re = re_mask.count();
  int      begin  = re_mask.find_lowest();
  int      end    = re_mask.find_highest();
  ocudu_assert(begin <= end, "Invalid mask.");

  // Check if the mask is contiguous.
  if (nof_re == static_cast<unsigned>(end + 1 - begin)) {
    // Prepare channel estimates view.
    ch_re_view.resize(rx_ports.size(), nof_re);

    // Iterate over all layers and ports.
    for (unsigned i_port = 0, i_port_end = rx_ports.size(); i_port != i_port_end; ++i_port) {
      // View of the channel estimation for an OFDM symbol.
      span<const cbf16_t> ch_data_re = grid.get_view(i_port, i_symbol);

      // Set the view in the channel estimates.
      ch_re_view.set_slice(i_port, ch_data_re.subspan(begin, nof_re));
    }
    return ch_re_view;
  }

  // Prepare channel estimates copy destination.
  ch_re_copy.resize(rx_ports.size(), nof_re);

  // Extract RE for each port and symbol.
  for (unsigned i_port = 0, i_port_end = rx_ports.size(); i_port != i_port_end; ++i_port) {
    // Get a view of the port data RE.
    span<cbf16_t> re_port_buffer = ch_re_copy.get_slice(i_port);

    // Copy grid data resource elements into the buffer.
    re_port_buffer = grid.get(re_port_buffer, rx_ports[i_port], i_symbol, 0, re_mask);

    // Verify buffer size.
    ocudu_assert(
        re_port_buffer.empty(), "Invalid number of RE read from the grid. {} RE are missing.", re_port_buffer.size());
  }

  return ch_re_copy;
}

// THE COUNTERS AND THE CONTRACT CHECK BELOW ARE NOT PART OF THE STATS AID (M4 acceptance, 2026-10-07).
// The contract is deliberately mode-independent and the test suite asserts that it is REGISTERED, so
// it has to exist in every configuration - with the aid off it simply reports 0 device / 0 host, which
// is the truth for a build that does not count. Keeping it inside the aid's block made this test fail
// in the default (probes-off) configuration that CI builds. The COUNTING sites below stay guarded, so a
// build without the aid does no counting at all.
namespace {

/// Device channel-estimate accounting (see get_ch_data_estimates()): how many per-symbol
/// extractions read the estimator's device buffer and how many gathered the estimates on the host.
/// A fallback is legitimate (the estimator may not offer device estimates for this hop), but a run
/// whose device count is zero has not exercised the device path at all.
struct demod_ch_est_stats {
  std::atomic<uint64_t> device{0};
  std::atomic<uint64_t> host{0};
};

demod_ch_est_stats& demod_ch_est_counters()
{
  static demod_ch_est_stats s;
  static std::once_flag     flag;
  std::call_once(flag, []() {
    std::atexit([]() {
      const demod_ch_est_stats& c = demod_ch_est_counters();
      std::fprintf(stderr,
                   "[metal_stats] pusch_demod ch_est device=%llu host=%llu\n",
                   static_cast<unsigned long long>(c.device.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(c.host.load(std::memory_order_relaxed)));
    });
  });
  return s;
}

/// \brief Registers the estimator-input requirement: exactly one side did the work.
///
/// \c device > 0 with \c host == 0 is the offloaded route, \c host > 0 with \c device == 0 the CPU one
/// - both are fine and the check is therefore mode-independent, which also keeps it honest in tools
/// that never publish a mode. What it catches is BOTH sides working: that is the S-7f-6a failure, in
/// which the host silently covered for a device path that had gone missing.
static const bool demod_ch_est_contract_registered = []() {
  register_phy_pipeline_check({"ce device estimates", []() -> std::optional<bool> {
                                 const demod_ch_est_stats& c      = demod_ch_est_counters();
                                 uint64_t                  device = c.device.load(std::memory_order_relaxed);
                                 uint64_t                  host   = c.host.load(std::memory_order_relaxed);
                                 std::fprintf(stderr,
                                              "%llu device, %llu host",
                                              static_cast<unsigned long long>(device),
                                              static_cast<unsigned long long>(host));
                                 if ((device == 0 && host == 0) || !phy_pipeline_mode_registry::is_published()) {
                                   // No channel estimate in this run, or a process that never selected a pipeline (a
                                   // unit test, a tool): nothing to require.
                                   return std::nullopt;
                                 }
                                 if (phy_pipeline_mode_registry::get() == phy_pipeline_mode::cpu) {
                                   // The CPU mode claims the host estimates every hop: a device estimate means the
                                   // CPU-mode configuration is not what actually ran.
                                   return (host > 0) && (device == 0);
                                 }
                                 // An offloaded mode claims the device estimator. The host may still cover individual
                                 // hops - a geometry the device path refuses is a legitimate fallback, and it is
                                 // reported above - but none at all is the S-7f-6a failure, where the device path had
                                 // gone missing unnoticed.
                                 return device > 0;
                               }});
  return true;
}();

} // namespace

const channel_equalizer::ch_est_list&
pusch_demodulator_impl::get_ch_data_estimates(const dmrs_pusch_estimator_results&      est_results,
                                              unsigned                                 i_symbol,
                                              unsigned                                 nof_tx_layers,
                                              const re_symbol_mask_type&               re_mask,
                                              std::optional<unsigned>                  dc_position,
                                              const static_vector<uint8_t, MAX_PORTS>& rx_ports)
{
  // Extract RE boundaries.
  const bool force_host_estimates = force_host_ch_estimates();

  unsigned nof_re = re_mask.count();
  int      begin  = re_mask.find_lowest();
  int      end    = re_mask.find_highest();
  ocudu_assert((begin >= 0) && (end >= 0), "Invalid mask.");

  // Device fast path: when the estimator built these estimates on the GPU with the same RE layout,
  // hand the equalizer views of its buffer instead of gathering them here RE by RE. The RE count is
  // the guard - the estimator derives the RE layout of the allocation itself, so a mismatch means
  // the two disagree and the host path below is the correct source.
  if (!force_host_estimates && (nof_re != 0)) {
    bool device_ok = true;
    device_ch_estimates.reset(nof_re, rx_ports.size(), nof_tx_layers);
    for (unsigned i_layer = 0; device_ok && (i_layer != nof_tx_layers); ++i_layer) {
      for (unsigned i_port = 0; i_port != rx_ports.size(); ++i_port) {
        std::optional<ch_est_device_view> view = est_results.get_device_ch_estimates(i_symbol, i_port, i_layer);
        if (!view.has_value()) {
          device_ok = false;
          break;
        }
        span<const cbf16_t> ch = view->get_layer(i_layer);
        if (ch.size() != nof_re) {
          device_ok = false;
          break;
        }
        device_ch_estimates.set_channel(i_port, i_layer, ch, view->data);
      }
    }
    if (device_ok) {
#if defined(OCUDU_METAL_STATS)
      demod_ch_est_counters().device.fetch_add(1, std::memory_order_relaxed);
#endif
      return device_ch_estimates;
    }
  }
#if defined(OCUDU_METAL_STATS)
  demod_ch_est_counters().host.fetch_add(1, std::memory_order_relaxed);
#endif

  ch_estimates_copy.resize(nof_re, rx_ports.size(), nof_tx_layers);

  // Extract data RE coefficients from the channel estimation.
  for (unsigned i_layer = 0, i_layer_end = nof_tx_layers; i_layer != i_layer_end; ++i_layer) {
    for (unsigned i_port = 0, i_port_end = rx_ports.size(); i_port != i_port_end; ++i_port) {
      // Get a view of the channel estimates buffer for a single Rx port.
      span<cbf16_t> ch_port_buffer = ch_estimates_copy.get_channel(i_port, i_layer);

      // Store non-DM-RS REs.
      est_results.get_symbol_ch_estimate(ch_port_buffer, i_symbol, i_port, i_layer, re_mask);

      if (dc_position.has_value() && re_mask.test(*dc_position)) {
        // The number of active REs before the DC position gives the offset inside ch_port_buffer.
        re_symbol_mask_type local_mask        = re_mask.slice(begin, *dc_position);
        unsigned            relative_position = local_mask.count();
        ch_port_buffer[relative_position]     = 0;
      }
    }
  }

  return ch_estimates_copy;
}
