// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

// (Derives from the upstream port_channel_estimator_average_impl base class.)

#include "port_channel_estimator_metal_mmse_impl.h"
#include "../port_channel_estimator_helpers.h"
// Batch 5g: the symbol start epochs the kernels derive are checked against the host array with the
// very function the kernels compile (see the file's header for why one function and not two).
#include "ocudu_mmse_epochs.h"
#include "ocudu_mmse_refusals.h"

using ocudu::metal::mmse_refusal;
using ocudu::metal::mmse_refusals;
#include "ocudu/ocuduvec/copy.h"
#include "ocudu/ocuduvec/sc_prod.h"
#include "ocudu/ocudulog/ocudulog.h"
#include "ocudu/phy/phy_pipeline_crossings.h"
#include "ocudu/phy/phy_pipeline_report.h"
#include "ocudu_metal_lane_clock.h"
#include "ocudu/support/math/math_utils.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <map>
#include <algorithm>
#include <mutex>
#include <set>
#include <vector>

namespace {

/// \brief Aggregated channel-estimation phase statistics (ENABLE_CE_TIME build only).
///
/// The per-hop [mmse_time] debug line is far too verbose to run under load (tens of lines per
/// slot, which perturbs what it measures) and needs all_level: debug on top. This accumulator
/// keeps the same fields and prints one summary line per process, to stderr, like [metal_stats].
/// \brief A1 (dev doc 6.169): REUSE the matrices that do not depend on the received signal.
///
/// WHAT IS REUSED AND WHY IT IS LEGAL. A, A^-1, R_hp and W = R_hp . A^-1 are functions of the GEOMETRY
/// (which symbols carry DM-RS, which subcarriers carry pilots, how many blocks and systems) and of the
/// STATISTICS (fd_hz, tau_rms_s and the noise loading). None of them reads the received grid, which only
/// enters at the apply step (h = W . y). The geometry is fixed by the cell and the PUSCH configuration;
/// fd/tau are constants; and the noise loading is what the user's ruling is about: it is a measured noise
/// LEVEL, a slow variable, and A's diagonal is the only place it enters. Caching the four matrices and
/// reusing them for following hops therefore trades a small, bounded accuracy error (the width of the
/// noise level's variation over the reuse window) for the whole correlation + inversion + weights prefix.
///
/// WHY THERE IS NO COPY. gpu_a / gpu_r_hp / gpu_w are allocated once in the constructor and their
/// per-system slots are at fixed offsets, so a hit means "leave the slots alone": the apply step reads the
/// matrices the previous hop's kernels left there. Nothing is copied on either side.
///
/// OFF BY DEFAULT (OCUDU_CE_MATRIX_CACHE=1 turns it on), and only for the plain kernel flavor: the matrix
/// (nn) flavor has its own entry point and is left alone.
struct mmse_matrix_cache {
  bool     valid = false;
  uint64_t hits  = 0;
  uint64_t misses = 0;
  // key
  unsigned L = 0;
  unsigned nout = 0;
  unsigned nf = 0;
  unsigned l_key = 0;
  unsigned npf = 0;
  unsigned ncomb = 0;
  unsigned nof_blocks = 0;
  unsigned a_stride = 0;
  unsigned r_stride = 0;
  unsigned nof_systems = 0;
  unsigned nof_prb = 0;
  float    fd_hz = 0.0F;
  float    tau_rms_s = 0.0F;
  float    ts = 0.0F;
  float    scs_hz = 0.0F;
  /// The sigma2 the cached matrices were built with. Logged, because the whole trade is about how far
  /// this drifts from the per-hop value over the reuse window (dev doc 6.169).
  float    sigma2 = 0.0F;
};

mmse_matrix_cache& matrix_cache()
{
  static mmse_matrix_cache* c = new mmse_matrix_cache();
  return *c;
}

/// Whether the reuse is asked for. Read once: a knob that moved under a running leg would make two hops
/// of one leg incomparable.
bool matrix_cache_enabled()
{
  static const bool value = (std::getenv("OCUDU_CE_MATRIX_CACHE") != nullptr);
  return value;
}

/// The sigma2 spread over the run, so the reuse window's accuracy cost can be read instead of assumed.
struct sigma2_spread {
  std::atomic<uint64_t> samples{0};
  std::atomic<uint64_t> min_bits{0};
  std::atomic<uint64_t> max_bits{0};
  std::atomic<uint64_t> first_bits{0};
};

sigma2_spread& sigma2_stats()
{
  static sigma2_spread* s = new sigma2_spread();
  return *s;
}

/// Records one hop's sigma2. First/last/min/max only: the reading this exists for is "how much does the
/// noise level move across a leg", and four numbers answer it without a distribution's memory.
void note_sigma2(float value)
{
  sigma2_spread& s = sigma2_stats();
  uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  s.samples.fetch_add(1, std::memory_order_relaxed);
  uint64_t prev = s.first_bits.load(std::memory_order_relaxed);
  if ((prev == 0) && (bits != 0)) {
    s.first_bits.compare_exchange_strong(prev, bits);
  }
  prev = s.min_bits.load(std::memory_order_relaxed);
  while (((prev == 0) || (bits < prev)) && !s.min_bits.compare_exchange_weak(prev, bits)) {
  }
  prev = s.max_bits.load(std::memory_order_relaxed);
  while (bits > prev && !s.max_bits.compare_exchange_weak(prev, bits)) {
  }
}

float bits_to_float(uint64_t bits)
{
  const uint32_t b = static_cast<uint32_t>(bits);
  float          f = 0.0F;
  std::memcpy(&f, &b, sizeof(f));
  return f;
}

/// Prints the sigma2 spread once, at exit, next to the other CE summaries.
void sigma2_report()
{
  sigma2_spread& s = sigma2_stats();
  if (s.samples.load(std::memory_order_relaxed) == 0) {
    return;
  }
  const float lo = bits_to_float(s.min_bits.load(std::memory_order_relaxed));
  const float hi = bits_to_float(s.max_bits.load(std::memory_order_relaxed));
  const float fi = bits_to_float(s.first_bits.load(std::memory_order_relaxed));
  std::fprintf(stderr,
               "[ce_sigma2] samples=%llu first=%.6g min=%.6g max=%.6g (max/min=%.3f) - how SLOW the noise "
               "loading is, i.e. what the matrix reuse window costs in accuracy (dev doc 6.169)\n",
               static_cast<unsigned long long>(s.samples.load(std::memory_order_relaxed)),
               static_cast<double>(fi),
               static_cast<double>(lo),
               static_cast<double>(hi),
               (lo > 0.0F) ? (static_cast<double>(hi) / static_cast<double>(lo)) : 0.0);
}

/// \note \c [[maybe_unused]] because with the CE-time aid off nothing calls sigma2_report() from this file's
///       own code - the registration below is what keeps it alive, and that is deliberate rather than dead: the
///       noise-level spread is a RUNTIME reading (it prices the matrix reuse window, dev doc 6.169), not part of
///       the timing aid.
[[maybe_unused]] const bool sigma2_report_registered = []() {
  std::atexit(sigma2_report);
  ocudu::register_p0_report(sigma2_report);
  return true;
}();

// ---- Everything BELOW this point is the CE-timing aid (ENABLE_CE_TIME / OCUDU_CE_TIME) --------------------
//
// WHY THE GUARD MOVED HERE (M4 acceptance, 2026-10-07). This anonymous namespace used to open INSIDE the
// OCUDU_CE_TIME block, and its `#endif` sat far below at the end of the timing accumulator - so with the aid
// off, the block removed the namespace AND every RUNTIME helper that had been declared in it: note_sigma2(),
// mmse_matrix_cache, matrix_cache() and matrix_cache_enabled(). Their callers stayed, and the file could not
// be compiled with ENABLE_CE_TIME=OFF at all. Nothing caught it because an INCREMENTAL build never recompiled
// this object, while a fresh configure and build fails in seconds - which is exactly what M4's "the probes can
// be switched off and it still compiles" check is for. The runtime readings (sigma2 spread, matrix reuse) are
// NOT instrumentation and do not belong to the timing aid; only mmse_time_stats and its report do.
#if defined(OCUDU_CE_TIME)

struct mmse_time_stats {
  std::atomic<uint64_t> calls{0};
  std::atomic<uint64_t> hops_gpu{0};
  std::atomic<uint64_t> hops_no_gpu{0};
  std::atomic<uint64_t> hops_nn{0};
  std::atomic<uint64_t> fallback_blocks{0};
  std::atomic<uint64_t> total_us{0};
  std::atomic<uint64_t> gpu_path_us{0};
  std::atomic<uint64_t> gpu_wait_us{0};
  std::atomic<uint64_t> cpu_blocks_us{0};
  std::atomic<uint64_t> device_hops{0};
  std::atomic<uint64_t> pre_stage_ns{0};
  std::atomic<uint64_t> stage_ns{0};
  std::atomic<uint64_t> submit_ns{0};
  std::atomic<uint64_t> unpack_ns{0};
  std::atomic<uint64_t> completion_wait_ns{0};
  std::atomic<uint64_t> completion_unpack_ns{0};
  std::atomic<uint64_t> completion_fill_ns{0};
  std::atomic<uint64_t> sigma2_us{0};
  std::atomic<uint64_t> corr_us{0};
  std::atomic<uint64_t> deferred_wait_us{0};
  std::atomic<uint64_t> max_total_us{0};
  /// \brief The deferred wait of every hop, so the report can give its DISTRIBUTION and not only its mean.
  ///
  /// Why it matters: this is the one term in this budget big enough to BE a hop's whole span. Measured on
  /// `s59-stall` (2026-09-23), the median [ul_pipeline] span of 1906us is almost exactly [ul_rx_wait] 1057us plus
  /// this term's 835.6us, and the leg's slow hops differ from its fast ones in NOTHING else (same rx wait, same
  /// transport block size, a lane whose own maximum is 1285us, a 71us decode). A mean cannot say whether the
  /// stalls that make up the tail are waits of this kind; a p95 can.
  mutable std::mutex   deferred_mutex;
  std::vector<double>  deferred_wait_samples_us;
};

mmse_time_stats& mmse_stats()
{
  // Never destroyed on purpose: the report below runs from an atexit handler, which runs AFTER the static
  // destructors of this translation unit - the same reasoning as handed() in ocudu_metal_burst.mm. It used to be
  // trivially destructible (atomics only); the defer_wait distribution is what makes it not.
  static mmse_time_stats* s = new mmse_time_stats();
  return *s;
}

void mmse_stats_register_atexit()
{
  static std::once_flag flag;
  std::call_once(flag, []() {
    std::atexit([]() {
      const mmse_time_stats& s = mmse_stats();
      const uint64_t          n = s.calls.load(std::memory_order_relaxed);
      if (n == 0) {
        return;
      }
      const auto avg = [n](const std::atomic<uint64_t>& v) {
        return static_cast<double>(v.load(std::memory_order_relaxed)) / static_cast<double>(n);
      };
      std::fprintf(stderr,
                   "[mmse_time_sum] calls=%llu hops_gpu=%llu hops_no_gpu=%llu hops_nn=%llu fb_blocks=%llu | "
                   "mean total=%.1fus pre=%.2fus stage=%.2fus submit=%.2fus unpack=%.2fus cpl_wait=%.1fus cpl_unpack=%.1fus cpl_fill=%.1fus sigma2=%.1fus corr=%.1fus gpu_path=%.1fus (gpu_wait=%.1fus) "
                   "cpu_blocks=%.1fus defer_wait=%.1fus | device_hops=%llu max total=%lluus\n",
                   static_cast<unsigned long long>(n),
                   static_cast<unsigned long long>(s.hops_gpu.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(s.hops_no_gpu.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(s.hops_nn.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(s.fallback_blocks.load(std::memory_order_relaxed)),
                   avg(s.total_us),
                   static_cast<double>(s.pre_stage_ns.load(std::memory_order_relaxed)) / static_cast<double>(n) / 1e3,
                   static_cast<double>(s.stage_ns.load(std::memory_order_relaxed)) / static_cast<double>(n) / 1e3,
                   static_cast<double>(s.submit_ns.load(std::memory_order_relaxed)) / static_cast<double>(n) / 1e3,
                   static_cast<double>(s.unpack_ns.load(std::memory_order_relaxed)) / static_cast<double>(n) / 1e3,
                   static_cast<double>(s.completion_wait_ns.load(std::memory_order_relaxed)) / static_cast<double>(n) / 1e3,
                   static_cast<double>(s.completion_unpack_ns.load(std::memory_order_relaxed)) / static_cast<double>(n) / 1e3,
                   static_cast<double>(s.completion_fill_ns.load(std::memory_order_relaxed)) / static_cast<double>(n) / 1e3,
                   avg(s.sigma2_us),
                   avg(s.corr_us),
                   avg(s.gpu_path_us),
                   avg(s.gpu_wait_us),
                   avg(s.cpu_blocks_us),
                   avg(s.deferred_wait_us),
                   static_cast<unsigned long long>(s.device_hops.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(s.max_total_us.load(std::memory_order_relaxed)));

      // The DISTRIBUTION of the deferred wait, not only its mean. It is the one term in this budget large enough
      // to BE a hop's whole span - measured on `s59-stall` (2026-09-23): the median [ul_pipeline] span of 1906us
      // is almost exactly [ul_rx_wait] 1057us plus this term's 835.6us, and the leg's slow hops differ from its
      // fast ones in nothing else (same wait, same transport block, a lane whose own max is 1285us, a 71us
      // decode). A mean cannot say whether the stalls behind the tail are waits of this kind; this can.
      {
        std::vector<double> dw;
        {
          std::lock_guard<std::mutex> lock(s.deferred_mutex);
          dw = s.deferred_wait_samples_us;
        }
        if (!dw.empty()) {
          std::sort(dw.begin(), dw.end());
          const auto pct = [&dw](double q) { return dw[static_cast<size_t>((dw.size() - 1) * q)]; };
          double     sum = 0.0;
          for (double v : dw) {
            sum += v;
          }
          std::fprintf(stderr,
                       "[mmse_time_sum] defer_wait distribution: samples=%zu mean=%.1fus median=%.1fus p95=%.1fus "
                       "p99=%.1fus max=%.1fus\n",
                       dw.size(),
                       sum / static_cast<double>(dw.size()),
                       pct(0.5),
                       pct(0.95),
                       pct(0.99),
                       dw.back());
        }
      }
    });
  });
}

/// Counts the hops whose device-side estimates (K3) were produced: a consumer that reads them is
/// what makes the device path observable, and a hop that does not produce them falls back silently.
void mmse_stats_device_hop()
{
  mmse_stats_register_atexit();
  mmse_stats().device_hops.fetch_add(1, std::memory_order_relaxed);
}

/// \param deferred_wait_us Wall time between the end of a deferred stage and the completion of its
///        batch. The stage returns before its batch is done, so this wait happens outside the window
///        the other measurements cover - and, because the estimator is deferred, the rest of the
///        receiving chain (the equalization and the demapping) runs inside it. It is therefore
///        reported on its own instead of being folded into gpu_path/total, which stay the stage's
///        own window and remain comparable with the non-deferred measurements.
void mmse_stats_accumulate(unsigned nof_prb,
                           unsigned nof_dmrs_symbols,
                           bool     hop_gpu,
                           bool     hop_nn,
                           unsigned fallback_blocks,
                           double   pre_stage_us,
                           double   stage_us,
                           double   submit_us,
                           double   unpack_us,
                           double   sigma2_us,
                           double   corr_us,
                           double   gpu_path_us,
                           double   gpu_wait_us,
                           double   cpu_blocks_us,
                           double   total_us,
                           double   deferred_wait_us = 0.0)
{
  mmse_stats_register_atexit();
  mmse_time_stats& s = mmse_stats();
  s.calls.fetch_add(1, std::memory_order_relaxed);
  (hop_gpu ? s.hops_gpu : s.hops_no_gpu).fetch_add(1, std::memory_order_relaxed);
  if (hop_nn) {
    s.hops_nn.fetch_add(1, std::memory_order_relaxed);
  }
  s.fallback_blocks.fetch_add(fallback_blocks, std::memory_order_relaxed);
  s.pre_stage_ns.fetch_add(static_cast<uint64_t>(pre_stage_us * 1e3), std::memory_order_relaxed);
  s.stage_ns.fetch_add(static_cast<uint64_t>(stage_us * 1e3), std::memory_order_relaxed);
  s.submit_ns.fetch_add(static_cast<uint64_t>(submit_us * 1e3), std::memory_order_relaxed);
  s.unpack_ns.fetch_add(static_cast<uint64_t>(unpack_us * 1e3), std::memory_order_relaxed);
  s.sigma2_us.fetch_add(static_cast<uint64_t>(sigma2_us), std::memory_order_relaxed);
  s.corr_us.fetch_add(static_cast<uint64_t>(corr_us), std::memory_order_relaxed);
  s.gpu_path_us.fetch_add(static_cast<uint64_t>(gpu_path_us), std::memory_order_relaxed);
  s.gpu_wait_us.fetch_add(static_cast<uint64_t>(gpu_wait_us), std::memory_order_relaxed);
  s.cpu_blocks_us.fetch_add(static_cast<uint64_t>(cpu_blocks_us), std::memory_order_relaxed);
  s.total_us.fetch_add(static_cast<uint64_t>(total_us), std::memory_order_relaxed);
  s.deferred_wait_us.fetch_add(static_cast<uint64_t>(deferred_wait_us), std::memory_order_relaxed);
  {
    // One push per hop (about one per millisecond), and bounded: a leg is seconds long, and an unbounded vector
    // in a probe is what 5.9.68 (4) was about.
    std::lock_guard<std::mutex> lock(s.deferred_mutex);
    if (s.deferred_wait_samples_us.size() < 200000) {
      s.deferred_wait_samples_us.push_back(deferred_wait_us);
    }
  }
  uint64_t prev = s.max_total_us.load(std::memory_order_relaxed);
  const auto cur = static_cast<uint64_t>(total_us);
  while (cur > prev && !s.max_total_us.compare_exchange_weak(prev, cur, std::memory_order_relaxed)) {
  }
}

#endif // OCUDU_CE_TIME
} // namespace

#include <chrono>
#include <cmath>
#include <cstring>
#include <new>

using namespace ocudu;

namespace {

/// Number of block slots a hop's device-rsrp region holds: one per standard block, plus the edge
/// block's own run of ceil(nf_tail / nf_std) slots.
///
/// A merged batch gives the standard and the edge geometry the same block index, so the edge needs
/// slots of its own or the two overwrite each other - and the kernel addresses the ring by block
/// slot (see ocudu_mmse_rsrp.metal), so the count is what both sides must agree on.
static unsigned rsrp_region_slots(unsigned n_std, bool has_tail, unsigned nf_std, unsigned nf_tail)
{
  const unsigned tail_slots = (has_tail && (nf_std != 0)) ? ((nf_tail + nf_std - 1) / nf_std) : 0;
  return n_std + tail_slots;
}

/// Floats a hop's device-rsrp region holds: the block slots times the layers times the two words
/// ({sum, count}) a slot holds per layer. THIS is the single definition the reservation, the wrap
/// length in the engine and the readback all use, so "the device wrote past the mapping" and "the
/// host read the wrong offset" cannot happen one without the other.
static unsigned rsrp_region_floats(unsigned n_std, bool has_tail, unsigned nf_std, unsigned nf_tail,
                                   unsigned nof_layers)
{
  return rsrp_region_slots(n_std, has_tail, nf_std, nf_tail) * nof_layers * 2U;
}

/// Real part of the exponential-PDP frequency correlation: 1 / (1 + (2 pi df tau)^2).
inline float rf_corr(float delta_f_hz, float tau_rms_s)
{
  const float x = TWOPI * delta_f_hz * tau_rms_s;
  return 1.0F / (1.0F + x * x);
}

/// Jakes time correlation: J0(2 pi f_d delta_t).
inline float rt_corr(float delta_t_s, float fd_hz)
{
  return static_cast<float>(::j0(static_cast<double>(TWOPI * fd_hz * delta_t_s)));
}

/// 4KB-aligned allocation (Metal zero-copy requires page alignment).
template <typename T>
T* alloc_aligned(std::size_t n)
{
  return new (std::align_val_t(4096)) T[n]();
}

/// \brief 4KB-aligned allocation that owns a whole number of pages.
///
/// Required by the buffers another engine consumes: the process-wide zero-copy mapping rounds the
/// length up to a whole page, so a buffer that only owns part of its last page would be mapped past
/// its end (see mmse_engine::reserve_shared_buffer()).
template <typename T>
T* alloc_aligned_pages(std::size_t n)
{
  constexpr std::size_t page = 4096;
  const std::size_t     bytes = ((n * sizeof(T) + page - 1) / page) * page;
  return new (std::align_val_t(4096)) T[bytes / sizeof(T)]();
}

template <typename T>
void free_aligned(T* p)
{
  if (p != nullptr) {
    ::operator delete[](p, std::align_val_t(4096));
  }
}

/// The device's pilot-extraction stage (K0-a). OCUDU_CE_CPU_LS=1 forces the host pre-stage: the
/// escape hatch, and the A/B of the tolerance probe.
/// Whether the DEVICE builds the correlation matrices (K0-d). Unset or non-zero: it does (the
/// default); zero (OCUDU_CE_CORR_DEV=0) keeps the host build and its staging, which is the A/B arm of
/// the two builders. File scope because two functions ask: the stage that decides, and the refusal
/// counter that names WHY the host had to build them (S13-P1).
/// \brief Whether the correlation build goes into a command buffer of its own, ordered by the shared
///        back-end fence - THE DEFAULT since 5.9.92 - or rides the weights command buffer as a prefix.
///
/// The prefix costs no extra submission and is WRONG on about a quarter of the runs: the memory barrier
/// between the prefix and K1 does not make the prefix's writes visible to K1, so K1 occasionally inverts
/// a half-written A and the noise variance comes out up to 1000x too large (design document 5.9.88 to
/// 5.9.92: A^-1's worst deviation 5049 against a clean 2e-2, the slot holding a value 2838x the host's
/// own inverse on a hop that is not ill-conditioned). The fenced form is correct and measured on air:
/// CE mean total 16.8 to 28.4us, lane residency p95 +6.4%, and the slot-level pipeline span UNCHANGED
/// (p95 and p99 both -0.7%), every contract item passing.
///
/// \note OCUDU_CE_CORR_FENCED=0 is the one-line rollback to the prefix, and it is also the A/B arm the
///       measurements above were taken with.
bool corr_fenced_enabled()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_CORR_FENCED");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

bool device_corr_enabled()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_CORR_DEV");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

bool device_ls_enabled()
{
  static const bool value = (std::getenv("OCUDU_CE_CPU_LS") == nullptr);
  return value;
}

/// \brief Whether the correlation stage loads A's diagonal from the DEVICE's noise-to-pilot-power
/// ratio instead of the host's (S-7g-20, the first half of the K0-a fusion).
///
/// DEFAULT ON since the fast-math flag was fixed. The extraction's own command buffer computes the
/// ratio (mmse_pilots_power's out[2]) in the host's own two operations on the host's own two operands,
/// and that is now bit-identical - but only because ocudu_mmse_pilots.metal is compiled with
/// -fno-fast-math (see CMakeLists.txt): under Metal's default fast math the divide came out
/// differently rounded from the host's in 298151 of 2^20 random (sigma2-like, power-like) pairs
/// (28.4%, both directions), which changed A's diagonal loading - amplified by cond_2(A) ~ 2e4 - on
/// 27 of 27 corpus captures and flipped LLR decisions on all of them (32613 soft bits). With the flag
/// the same sweep is 0 of 2^20 and the device quotient matches the host's on every corpus hop.
///
/// The lesson is in the numbers, not the hardware: this GPU's divide is correctly rounded when the
/// compiler is not allowed to reassociate it. A new float expression on this path must therefore be
/// measured (OCUDU_CE_K0A_RATIO_CHECK=1 prints both quotients per hop), never argued.
///
/// OCUDU_CE_K0A_RATIO_DEV=0 keeps the host's quotient: it is the A/B that produced the numbers above,
/// and the escape hatch for a metallib built without the strict flag (the kernel would then read a
/// differently rounded value - not a wrong route, but not the measured one either).
/// \brief Whether the device-vs-host correlation comparison (OCUDU_CE_CORR_CHECK) is armed.
bool corr_check_enabled()
{
  static const bool value = []() { return std::getenv("OCUDU_CE_CORR_CHECK") != nullptr; }();
  return value;
}

/// \brief Whether the edge-slot comparison (OCUDU_CE_EDGE_CHECK) is armed.
///
/// A diagnostic with no effect on any published value: it builds the edge group's matrices on the
/// host as well and compares them element by element against the device's slots (see
/// check_edge_slots()). Unset is the product.
bool edge_slot_check_enabled()
{
  static const bool value = []() {
    return std::getenv("OCUDU_CE_EDGE_CHECK") != nullptr;
  }();
  return value;
}

bool k0a_ratio_from_device_enabled()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_K0A_RATIO_DEV");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

/// \brief The host <-> device data crossing this estimator used to make (OCUDU_CE_HOST_SCALARS).
///
/// Unset or non-zero: the host reads the hop's CFO, noise variance and pilots' power sum out of the
/// command buffer the extraction wrote, exactly as it always has. This is now the ESCAPE HATCH, kept
/// because it is the reference the default is judged against and because it isolates a device
/// regression to one side.
///
/// Zero (THE DEFAULT, and what this line ships): it does not, and those three scalars are taken from
/// the device or recomputed on the host instead. These reads were the whole of the crossing the `gpu`
/// pipeline mode forbids - they are what phy_pipeline_crossings counts, and on air they measured 3.00
/// per device hop against a requirement of 0. The reason they can go is that the device no longer
/// needs what the host computes from them:
///
///   * the correlation kernel loads A's diagonal from the DEVICE's own quotient whenever
///     corr_stage::sigma2_dev is set (ocudu_mmse_corr.metal: `(p.sigma2_from_device != 0u) ?
///     scalars[p.sigma2_slot] : p.sigma2`), and OCUDU_CE_K0A_RATIO_DEV is on by default, so the
///     host's sigma2 never reaches the kernel on that route;
///   * the reformat reads the hop's CFO from the device since the rotating-slot change, so the host's
///     value only feeds statistics and the host-route kernel parameter.
///
/// What was left was the possibility that some route still consumed the host's copies. That was
/// measured, not argued, before this default was flipped: with the device building the merged edge
/// block too (the TAIL_DEV default), OCUDU_CE_HOST_SCALARS=0 against the reading route is
/// _llr.bin 0 bytes and _h.bin 0 bytes over all 27 corpus captures, with the whole difference 409
/// bytes of _ce.txt naming exactly the three scalars this flag stops reading (noise_variance and the
/// snr derived from it move, cfo_hz becomes na, while rsrp, epre and ta_us do not). The published LLR
/// does not move, which is what makes the skip safe rather than merely quiet.
///
/// \note The values become a fixed zero rather than an uninitialised read, so a run stays
/// deterministic and comparing dumps still means something.
/// \brief The last correlation build still on the host: the merged edge block
/// (OCUDU_CE_TAIL_DEV).
///
/// Unset or non-zero (THE DEFAULT, and what this line ships): the device builds the edge block's
/// correlation matrices, in the standard group's own engine call.
///
/// Zero: the host builds them and stages them - the route every hop took before. It is kept because it
/// is the reference the device build is judged against (TAIL_DEV=0 vs 1 must be byte-identical, see
/// the gate below), and an escape hatch if a device regression ever needs to be isolated.
///
/// \note What this used to be, and why the flip is safe NOW. The device build was previously opt-in
/// because it did not agree with the host's: 6043 differing bytes, confined to the edge region of _h.
/// The cause was NOT the geometry, the pads or the inversion - it was that encode_corr() sized the
/// correlation slots' zero-copy mapping by the PACKED block size (l * l and nout * l) while both
/// kernels write with the SLOT's row stride (Ls), so a block narrower than its slot - exactly the edge
/// group, L_e into the L_std slots - lost every write past the mapped end. A escaped it by being
/// square; R_hp did not. Fixed in 93964256aa; see doc_chinese/phy_pipeline_gpu/wip/S7_s4_root_cause.md
/// for the measurement.
///
/// Gate at the flip: 27 of 27 captures byte-identical between TAIL_DEV=0 and the new default, 0
/// differing bytes (it was 6043); the estimator unit tests pass; the strict and CPU-LS nets are clean.
///
/// This is also the last correlation build out of the host, and with it the host's last reason to read
/// the extraction's scalars: with this on, OCUDU_CE_HOST_SCALARS=0 produces byte-identical dumps on
/// EVERY shape (the S3 A/B), which is what turns the crossing count from 3.00 per hop to 0.
///
/// \note Why the edge could not simply be handed to the existing device path. The edge rides in the
/// STANDARD group's slots (strides L_std / nout_std) while its block order is L_e / nout_e, so its
/// slot is OVERSIZED, and run_engine_blocks() only reports the slots as filled when st.L == L. The
/// pads - A to blockdiag(A, I) and R_hp to zero outside [0,nout)x[0,L) - were therefore written by
/// stage_engine_group(), which skips the whole staging when the slots are filled. They are geometry,
/// not matrix data, so they move into build_slots_on_device() and the host stays out of the matrix
/// business.
/// \brief The SECOND correlation prefix of a merged batch, now THE DEFAULT (OCUDU_CE_EDGE_FUSE).
///
/// Unset or non-zero (THE DEFAULT, and what this line ships): the edge group's correlation is encoded
/// as the merged batch's second corr prefix - inside the engine's own command buffer, before K1 (see
/// encode_run's corr_edge). That is the fused form the `gpu` mode's second clause asks for: one command
/// buffer per hop instead of two, and one host commit/wait pair less. Measured on air, the standalone
/// form cost the lane 0.28 command buffers per hop (cbs/lane 3.00 -> 3.28 for the released leg, 3.00 vs
/// 4.00 for the merged hop alone).
///
/// Zero: the edge group's correlation is built by the device in a command buffer of its OWN
/// (mmse_engine::build_correlation(), the form S4 introduced), and the merged hop's engine call then
/// runs in a second command buffer. Kept as the one-line rollback (S13-P1's plan: every phase keeps an
/// independent way back) and as the reference the fused form is judged against - the two forms must
/// produce BYTE-IDENTICAL dumps, which is checked on every capture
/// (`ab_dumps.sh "OCUDU_CE_EDGE_FUSE=0" ""`: 27 corpus + 20 narrow, 0 differing bytes).
///
/// \note Why the flip waited (2026-09-20). While this was an A/B the fused form computed NaN on its
/// edge group, and the cause was not in this code: the engine's zero-copy cache created a SECOND
/// MTLBuffer object over memory the batch's mapping already covered, and Metal orders memory per
/// MTLBuffer OBJECT - so the edge prefix's writes were unordered against the inversion that reads them
/// (see mmse_engine_impl::wrap(), and wip/metal_alias_order.mm for the measurement in isolation). With
/// one object per region the fused form reproduces the standalone form byte for byte.
bool edge_fuse_enabled()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_EDGE_FUSE");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

bool edge_build_on_device()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_TAIL_DEV");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

/// \brief Whether the host may read the scalars the device reduced (noise variance, RSRP, timing, CFO).
///
/// ON BY DEFAULT, and that is the correction of a defect rather than a preference. These values are
/// produced by the device inside the extraction's command buffer. Reading them costs one synchronisation,
/// which is why a switch exists to take the host copy out of an A/B leg.
///
/// But a consumer that reads them off the host cannot do without them: the AI arm, whose network takes the
/// channel estimate as an input and therefore sits on the host side already, and the mixed path whose
/// equaliser runs on the CPU. The code that published them answered with a hard ZERO when the switch was
/// off, and zero noise variance divides the signal-to-noise into infinity and poisons whatever asked.
///
/// Found the expensive way (2026-11-01): one reception in four decoded to a failed block on one machine and
/// none on another, with nothing to distinguish them but a NaN where the noise variance should have been.
/// The switch's default produced the zero, so the default is what changed. \c OCUDU_CE_HOST_SCALARS=0 still
/// selects the old behaviour for the A/B legs that wanted the host copy out of the measurement - but that
/// arm now has to be asked for instead of being what every run gets.
bool host_reads_device_scalars()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_HOST_SCALARS");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

/// \brief Whether the extraction's command buffer may be held open for the weights stage (S13-P2, P2).
///
/// Unset or non-zero (THE DEFAULT, and what this line ships): the two estimator stages of a deferred hop
/// share ONE submission - the weights stage opens a second encoder on the extraction's command buffer
/// (see pilots_stage::hold_for_weights for the promise that makes this safe, and mmse_engine_impl::
/// held_cb for who closes it when the weights never come).
///
/// Zero: the pre-P2 behaviour - the extraction ends, commits and waits its own command buffer, so the hop
/// has two estimator submissions. It is phase P2's rollback (one line, like P1's OCUDU_CE_EDGE_FUSE=0)
/// and the arm its criterion is read against: commits per reception 2.00 (default) vs 3.00 (this).
bool hold_extraction_for_weights()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_HOLD_EXTRACTION");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

/// \brief Slots of the estimator's sigma2 buffer (gpu_ls_sigma2), all written by the extraction's own
/// command buffer: the noise variance, the pilots' power sum, their ratio and the mean the ratio is
/// derived from (see mmse_pilots_power).
enum sigma2_slot : unsigned {
  /// Classical noise variance of the hop (S-7f-5w).
  kSigma2 = 0,
  /// Sum of |LS pilot|^2 over the hop: the host divides it by nof_power_pilots.
  kPowerSum = 1,
  /// sigma2 / max(kPowerSum / nof_power_pilots, 1e-30F) - the diagonal loading A wants. Handing this
  /// slot to the kernels (corr_stage::sigma2_slot) is what keeps the host out of the received-grid ->
  /// A chain; it is the host's own float because ocudu_mmse_pilots.metal is compiled with
  /// -fno-fast-math (see k0a_ratio_from_device_enabled()).
  kRatioSlot = 2,
  /// kPowerSum / nof_power_pilots: the mean the ratio is derived from, kept so that a discrepancy
  /// between the two quotients could be attributed to an operand instead of guessed at.
  kPowerMean = 3,
  /// Capacity. The engine wraps the buffer with this length, so every slot above must be below it.
  kSigma2Slots = 4,
};
static_assert(kRatioSlot > 0, "The ratio slot must not be 0: 0 is corr_stage::sigma2_slot's 'host value'.");
static_assert(kSigma2Slots > kPowerMean, "Every sigma2 slot must fit in the buffer the engine wraps.");

/// \brief How many of those blocks the buffer holds, i.e. how many hops' scalars can be outstanding at
/// once. The same reason as the CFO's rotating slot (see kCfoSlots in the header), and the same count:
/// a pooled estimator instance is handed to a later hop while the lane of the hop it just submitted is
/// still in flight - the estimator's own code says so, it completes the previous batch at the START of
/// the next hop because "it reads the very staging slots this hop is about to overwrite". The
/// correlation stage reads this block from the WEIGHTS command buffer, one command buffer after the
/// extraction wrote it, so with a single block a later hop's extraction overwrites it first.
static constexpr unsigned kSigma2Blocks = 8;
static_assert((kSigma2Blocks & (kSigma2Blocks - 1)) == 0, "the block rotation assumes a power of two");

/// OCUDU_CE_LS_CHECK=1 compares the device's least-squares pilots against the host's, so both have
/// to exist: it needs the host pre-stage (see stage_produces_ls_pilots()).
bool ls_check_enabled()
{
  static const bool value = (std::getenv("OCUDU_CE_LS_CHECK") != nullptr);
  return value;
}

/// \brief Whether the host still reads the estimated grid back for a REPORTING value (OCUDU_CE_HOST_GRID).
///
/// Zero or unset (THE DEFAULT since batch 5c): a hop whose reporting values the DEVICE produced -
/// rsrp (K5), the noise variance (K4) and the time alignment (K7+K6) - is not unpacked, and the grid
/// is left pending for whoever asks for the estimates themselves (see materialize_host_grid()).
/// That is the whole point of batches 5a/5b/5c: the DM-RS unpack (unpack_engine_group() copying gpu_h
/// through a host mapping) is the lane's last device -> host read, 3 of the estimator's 3.10 reads and
/// 1280 of its 1420 bytes per hop, and every value it fed is now produced where the estimates live.
///
/// Non-zero: the pre-5c behaviour, and the A/B that keeps it honest - every covered hop is unpacked
/// into grid_est as it completes. It is ALSO needed by the two probes (OCUDU_CE_RSRP_CHECK and
/// OCUDU_CE_TA_CHECK), which compare the device's value against the host's and therefore need the host
/// grid to exist.
///
/// \note The gate is per HOP, not global: a hop the device did not cover for either value
/// (device_reports in complete_fd_td_estimation_stage()) keeps its read-back whatever this says, so
/// switching the default over cannot turn a published value into a stale one - at worst it costs a
/// read.
bool host_grid_published()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_HOST_GRID");
    return (env != nullptr) && (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

/// \brief Who carries the CFO forward on a hop that cannot estimate one (OCUDU_CE_CFO_CARRY_HOST).
///
/// The kernel estimates the hop's CFO from the phase ramp between TWO DM-RS symbols, so a hop with
/// one of them has nothing to write - and the invariant every consumer of the rotating slot array
/// depends on is "every slot holds the most recently written value".
///
/// Unset or zero (THE DEFAULT): the DEVICE keeps the invariant. The kernel is handed the previous
/// slot (pilots_stage::cfo_prev) and writes the carry itself when it has nothing to estimate, so the
/// host never touches gpu_ls_cfo.
///
/// Non-zero: the HOST keeps it, by copying the previous slot into this hop's slot before submitting
/// the extraction. That is a device -> host read and a host -> device write in one statement, paid on
/// every hop - the A/B arm, and what every leg before this ran.
///
/// \note Both arms must produce the same published output, and the offline corpus can say so (27
///       captures) - but it CANNOT say whether the device's copy is correct on air, because the copy
///       only does anything on a hop with a single DM-RS symbol and the corpus has none of those
///       (all 27 carry dmrs_symbols=2,7,11). That is the same shape of gap that made the y-pad gate
///       blind, so the on-air A/B is the measurement here, not the corpus.
bool host_carries_cfo_forward()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_CFO_CARRY_HOST");
    return (env != nullptr) && (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

/// \brief Whether the hop statistics are reduced on the DEVICE (OCUDU_CE_DEV_STATS).
///
/// Unset or non-zero (THE DEFAULT, and the design intent): the device computes them. rsrp comes from
/// the K5 reduction over the same h the equalizer's estimates come from, the noise variance from K4,
/// and the host reads one float per layer instead of reading the estimated grid back - which is the
/// last device -> host crossing the fused lane still makes, and the only reason the host consumed the
/// whole DM-RS grid every hop.
///
/// Zero (the escape hatch): the host computes them from the grid it reads back, exactly as it did
/// before this existed. It is deliberately ONE switch for all of the statistics: they are published
/// together, they come from the same pilots, and a half-device configuration would be a state nobody
/// has a use for. If the device values ever turn out not to be good enough, this is the line that
/// puts the host back in charge without reverting anything else.
///
/// \note The reporting values are what the criterion calls "at the exit": they feed the CSI/FAPI
///       report and the debug dump, never the LLR path, so moving them does not touch what the lane
///       publishes. That is exactly why they must be compared against the host rather than assumed -
///       a wrong rsrp would never show up in _llr or _h.
bool device_stats_enabled()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_DEV_STATS");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

/// \brief The per-PRB DM-RS combs the TA stride is derived from.
///
/// Copies of the patterns port_channel_estimator_helpers.cpp keeps to itself: the host's
/// estimate_time_alignment() picks the stride by comparing the layer's pattern against exactly these
/// three, and a device that reproduces the estimate has to make the same choice. A pattern that is
/// none of them takes the host's SPARSE route, which this port does not cover (see ta_attach_stage()).
static constexpr bounded_bitset<NOF_SUBCARRIERS_PER_RB> ce_re_pattern_pucch_f2 =
    {false, true, false, false, true, false, false, true, false, false, true, false};
static constexpr bounded_bitset<NOF_SUBCARRIERS_PER_RB> ce_re_pattern_pusch_0 =
    {true, false, true, false, true, false, true, false, true, false, true, false};
static constexpr bounded_bitset<NOF_SUBCARRIERS_PER_RB> ce_re_pattern_pusch_1 =
    {false, true, false, true, false, true, false, true, false, true, false, true};

/// \brief The OCUDU_CE_TA_CHECK probe's counters, read by the offline harness.
///
/// Function-local statics so that the probe's state is initialized on first use and shared by every
/// estimator instance of the process: the A/B is about the port, not about one instance.
std::atomic<uint32_t>& ta_probe_checks()
{
  static std::atomic<uint32_t> value{0};
  return value;
}

std::atomic<uint32_t>& ta_probe_bad()
{
  static std::atomic<uint32_t> value{0};
  return value;
}

std::atomic<double>& ta_probe_worst_ns()
{
  static std::atomic<double> value{0.0};
  return value;
}

/// \brief Whether the device produces the hop's time alignment (OCUDU_CE_DEV_TA).
///
/// Unset or non-zero (THE DEFAULT): a hop the device covers has its timing advance computed on the
/// device (K7 + the DFT kernel + K6, all in the reformat's own command buffer) and published through
/// get_device_ta_seconds(). Zero: the host's estimator computes it from the pilots as it always has,
/// which needs the estimated grid - so this knob ALSO keeps the grid read-back alive for every hop
/// (see the completion), and is the A/B the offline `_ce.txt` comparison runs.
bool device_ta_enabled()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_DEV_TA");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

/// \brief Whether the HOST still clears the merged tail group's pad slots in y (OCUDU_CE_HOST_Y_PADS).
///
/// Unset or zero (THE DEFAULT): it does NOT. The device's pilot scatter (glue #2) owns those slots -
/// its kernel writes 0 for every slot b >= n_blk_real and every row k >= nof_symb * npf, inside the
/// command buffer whose weights read them - so the host clearing them again is a host -> device
/// write per hop spent on memory the device is about to overwrite.
///
/// Non-zero: the host clears them, with the memset this line ran for every on-air leg before
/// 2026-09-19. Kept as the A/B arm.
///
/// \note The default was flipped on an ON-AIR A/B, not on the corpus gate. The corpus cannot tell the
///       two apart (27 captures byte-identical), which is exactly why it was never evidence here.
///       The air can, and did - same commit c1fdd8891d, both legs attach + ping/iperf3 clean,
///       0 real-time failures, 0 radio-sample gaps:
///
///         host clears (OCUDU_CE_HOST_Y_PADS=1): 2.37 read(s) + 1.64 write(s) per hop, n=3106 hops
///         device clears (default):               2.44 read(s) + 1.31 write(s) per hop, n=2841 hops
///
///       The write difference is 0.336/hop with non-overlapping 95% Wilson intervals, and the bytes
///       per write are the same on both legs (828 vs 830 B) - so a crossing went away, not the size
///       of a write.
bool host_clears_y_pads()
{
  static const bool value = []() {
    const char* env = std::getenv("OCUDU_CE_HOST_Y_PADS");
    return (env != nullptr) && (std::strtoul(env, nullptr, 10) != 0);
  }();
  return value;
}

} // namespace

port_channel_estimator_metal_mmse_impl::port_channel_estimator_metal_mmse_impl(
    std::unique_ptr<interpolator>                        interp,
    std::unique_ptr<time_alignment_estimator>            ta_estimator_,
    std::shared_ptr<const channel_statistics_estimator>  stats_estimator_,
    unsigned                                             block_prb_,
    bool                                                 compensate_cfo_,
    bool                                                 use_matrix_engine_,
    bool                                                 force_cpu_path) :
  port_channel_estimator_average_impl(std::move(interp),
                                      std::move(ta_estimator_),
                                      port_channel_estimator_fd_smoothing_strategy::none,
                                      // Force the interpolate strategy so the LSE pilots are kept per
                                      // DM-RS symbol (the 2D estimator handles time by itself).
                                      port_channel_estimator_td_interpolation_strategy::interpolate,
                                      compensate_cfo_),
  use_matrix_engine(use_matrix_engine_),
  max_blocks(divide_ceil(MAX_NOF_PRBS, std::min(std::max(block_prb_, 1U), MAX_BLOCK_PRB))),
  stats_estimator(std::move(stats_estimator_)),
  block_prb(std::min(std::max(block_prb_, 1U), MAX_BLOCK_PRB))
{
  ocudu_assert(stats_estimator, "Invalid channel statistics estimator.");

  // The goal of the gpu pipeline mode is a crossing count; this is where the crossings that are left
  // are counted and reported (see phy_pipeline_crossings.h). Registered here because this estimator
  // owns the reads: one per concurrent PUSCH thread, and the registration is idempotent.
  register_phy_pipeline_crossing_check();
  // Audited: four device -> host reads (the extracted scalars, gated by host_reads_device_scalars()),
  // and the host -> device writes marked CROSSING below. Declaring is what makes the reported zero's
  // SCOPE visible next to the zero.
  phy_pipeline_crossings::declare_reporter("channel_estimator");

  // Batch 5g's PROVENANCE, once per process and independent of the route this estimator ends up
  // taking: the hop's symbol start epochs are no longer uploaded, and a leg's log says which side
  // produces them. The switch is not cosmetic - the crossing contract's eighth check turns on it.
  static bool epoch_provenance_printed = false;
  if (!epoch_provenance_printed) {
    epoch_provenance_printed = true;
    std::fprintf(stderr,
                 "[epoch_impl] symbol start epochs: nothing is uploaded; K0-a's CFO kernels derive them "
                 "on the device from (numerology, cp), while K4 and the CFO estimator take them as "
                 "parameters (long accumulations - see design doc 19.6)\n");
  }

  // Metal compute engine (K1/K2); the CPU reference math below is the automatic fallback
  // when the engine is unavailable (init failure / stale metallib). Forcing the whole
  // estimator onto the CPU path from the outside is the expert_phy knob:
  // --pusch_channel_estimator_algo cpu (force_cpu_path is the test-only hook used by the
  // head-to-head benchmark).
  engine       = std::make_unique<metal::mmse_engine>();
  engine_ready = !force_cpu_path && engine->init();
  gpu_a        = alloc_aligned<float>(static_cast<std::size_t>(MAX_LAYERS) * MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS);
  gpu_r_hp     = alloc_aligned<float>(static_cast<std::size_t>(MAX_LAYERS) * MAX_BLOCK_OUT * MAX_BLOCK_PILOTS);
  gpu_w        = alloc_aligned<float>(static_cast<std::size_t>(MAX_LAYERS) * MAX_BLOCK_OUT * MAX_BLOCK_PILOTS);
  gpu_y        = alloc_aligned<float>(static_cast<std::size_t>(MAX_LAYERS) * max_blocks * 2 * MAX_BLOCK_PILOTS);
  gpu_h        = alloc_aligned<float>(static_cast<std::size_t>(MAX_LAYERS) * max_blocks * 2 * MAX_BLOCK_OUT);

  // K3 (S-6a): the equalizer's per-symbol estimates. The masks are staged per hop, the destination
  // holds every layer of the hop - the merged batch keeps at most MAX_LAYERS / 2 of them (see the
  // merge gate), the split batches up to MAX_LAYERS.
  // The demodulator consumes these estimates (S-6b), so the device path is the default;
  // OCUDU_CE_CPU_CE=1 keeps both sides on the per-symbol host gather for A/B.
  device_ce_enabled = (std::getenv("OCUDU_CE_CPU_CE") == nullptr);
  gpu_ce    = alloc_aligned_pages<uint16_t>(static_cast<std::size_t>(MAX_LAYERS) * MAX_NOF_PRBS *
                                         NOF_SUBCARRIERS_PER_RB * MAX_NSYMB_PER_SLOT * 2);
  // K4 (S-6c-0): the device noise variance and its pilot inputs (2 floats per complex sample).
  gpu_nv        = alloc_aligned_pages<float>(1);
  gpu_pilots    = alloc_aligned<float>(2 * static_cast<std::size_t>(MAX_DMRS_SYMBOLS) * MAX_LAYERS *
                                    MAX_NOF_PILOTS_SYMBOL);
  // One CDM group per pair of layers (type-1 DM-RS), so at most MAX_LAYERS / 2 of them.
  static constexpr unsigned MAX_CDM_GROUPS = MAX_LAYERS / 2;
  gpu_rx_pilots = alloc_aligned<float>(2 * static_cast<std::size_t>(MAX_DMRS_SYMBOLS) * MAX_CDM_GROUPS *
                                       MAX_NOF_PILOTS_SYMBOL);
  // Batch 5g: no gpu_epochs buffer. The symbol start epochs are a function of (numerology, cp) and the
  // kernels derive them; the 56-byte upload that used to fill this array was the lane's last host ->
  // device write (see epoch_geometry_of and ocudu_mmse_epochs.h).
  gpu_ls_ref    = alloc_aligned<float>(k_ls_floats);
  gpu_ls_out    = alloc_aligned<float>(k_ls_floats);
  // The hop's CFO, in kCfoSlots rotating slots (see the member's note): the extraction writes the
  // current one, the noise reformat reads it back on the device, and the slot outlives both because a
  // later hop on this same pooled instance must not overwrite it before that read happens.
  gpu_ls_cfo    = alloc_aligned<float>(kCfoSlots);
  // S13-P2: the hop's EPRE sum, reduced by the extraction's own command buffer from the received
  // pilots that same buffer produces. Rotating slots for the same reason as the CFO's above: the host
  // reads it much later, when the hop completes, by which time a pooled instance may have started
  // later hops.
  gpu_ls_epre   = alloc_aligned<float>(kEpreSlots);
  // S-7f-5w: the frequency-smoothed copy of the hop's pilots and the noise variance the device
  // leaves behind. Both are read in the SAME command buffer that produces the LSE.
  gpu_ls_smoothed = alloc_aligned<float>(k_ls_floats);
  // Four floats: [0] the noise variance, [1] the sum of the hop's |LS pilot|^2, [2] the ratio
  // sigma2 / max([1] / nof_power_pilots, 1e-30F) and [3] the mean [1] / nof_power_pilots it is derived
  // from - all four written by the extraction's own command buffer (mmse_pilots_power). The host
  // derives the ratio it uses from [0] and [1]; the device may load A's diagonal straight from
  // kRatioSlot, which is the same float as long as ocudu_mmse_pilots.metal keeps -fno-fast-math.
  gpu_ls_sigma2   = alloc_aligned<float>(kSigma2Blocks * kSigma2Slots);
  // K5 (batch 5a): the hop's per-layer rsrp, reduced on the device. Rotating blocks for the same
  // reason as the sigma2 block above. The ring is exported through the process-wide zero-copy cache,
  // whose mapping rounds the length up to a whole page, so the allocation owns whole pages.
  gpu_rsrp        = alloc_aligned_pages<float>(kRsrpBlocks * kRsrpSlots);
  // K7+K6 (batch 5b): the hop's time alignment, produced on the device. ONE PAGE PER SLOT, because
  // the engine binds the destination with a zero-copy wrap and a wrap needs a page-aligned base - a
  // slot at a float offset would be refused (see the member's note).
  gpu_ta = alloc_aligned_pages<float>(kTaSlots * kTaPageFloats);

  // Glue #2 (S-7f-5u): the DEVICE writes the engine's pilot vectors y out of the pilots it just
  // produced (gpu_ls_out), which removes the host's copy of them into the y slots - the last CPU
  // step between K0-a and the weights. DEFAULT ON, like the device inversion and the device LSE:
  // the scatter only re-indexes and applies the same inv_beta product the host applies, so the
  // published output is byte-identical either way, which is what OCUDU_CE_DEV_Y=0 (the host
  // staging) is for: it is the A/B that proves the device writer (capture_gates.sh ydev).
  static const bool device_y_default_on = []() {
    const char* env = std::getenv("OCUDU_CE_DEV_Y");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  device_y_enabled = device_y_default_on;

  // S-7f-5w: the device computes the hop's noise variance (FD smoothing + the classical estimator)
  // inside the extraction's command buffer, and the host reads the scalar it leaves. ON by default
  // like the other device stages; OCUDU_CE_DEV_SIGMA2=0 keeps estimate_sigma2() on the host, which
  // is the A/B of the sig2 gate. It is a TOLERANCE path (see ocudu_mmse_pilots.metal): the value
  // enters A's diagonal with a weight of ~1e-3, so the two computations are not bit-identical.
  static const bool device_sigma2_default_on = []() {
    const char* env = std::getenv("OCUDU_CE_DEV_SIGMA2");
    return (env == nullptr) || (std::strtoul(env, nullptr, 10) != 0);
  }();
  device_sigma2_enabled = device_sigma2_default_on;

  // metal_nn_mmse flavor: compile the simdgroup_matrix 8x8 pipelines and stage the
  // quad-packed pilot matrix qy (zero-initialized: tail-quad columns of non-existent
  // blocks stay zero, which the apply kernel needs for NaN-free accumulation).
  matrix_ready = false;
  if (engine_ready && use_matrix_engine) {
    const std::size_t qy_quads = (static_cast<std::size_t>(max_blocks) + 3u) / 4u;
    gpu_qy = alloc_aligned<float>(static_cast<std::size_t>(MAX_LAYERS) * qy_quads * MAX_BLOCK_PILOTS * 8);
    matrix_ready = engine->init_matrix_pipelines();
    // INFO level (no env needed): confirms which GPU kernels the A/B flavor runs. The nn
    // path is taken on EVERY standard-block hop - nout/L that are not multiples of 8 are
    // zero-padded to ceil8 automatically (see the [mmse_time] pad= field); nn=0 only shows
    // up when this line reports UNAVAILABLE (stale metallib).
    logger.info("[mmse_ce] metal_nn_mmse: matrix pipelines {} - non-8-aligned dims are zero-padded, "
                "per-slot selection: [mmse_time] nn=",
                matrix_ready ? "READY (simdgroup 8x8)" : "UNAVAILABLE (falling back to legacy kernels)");
  }

  // Warm-up dispatch: Metal JIT-compiles the kernels and pays the first command-buffer
  // commit on first use (~3 ms on Apple Silicon, see PLAN.md 7.0.11/7.0.12). Running it
  // here, with the FULL staging-buffer capacities, moves that cost off the slot critical
  // path AND populates the zero-copy buffer cache with entries large enough for every
  // later call (the cache is keyed by pointer). Buffers are zero-initialized.
  if (engine_ready) {
    (void)engine->run_weights_only(
        gpu_a, gpu_r_hp, gpu_w, gpu_y, gpu_h, MAX_BLOCK_OUT, MAX_BLOCK_PILOTS, MAX_LAYERS, max_blocks);
  }
  // The device-side stages (K3/K4) read and write staging buffers whose size follows the
  // allocation, so reserve their zero-copy mappings at capacity here: without this, every hop that
  // needs more than the first allocation seen re-wraps a Metal buffer on the hot path.
  // K3's output (the estimates) and K4's output (the noise variance) are exported: the equalizer
  // binds them, so they are mapped in the process-wide cache every engine shares and the consuming
  // stage binds the same Metal buffer object these kernels wrote through.
  if (engine_ready) {
    (void)engine->reserve_shared_buffer(gpu_ce,
                                        static_cast<std::size_t>(MAX_LAYERS) * MAX_NOF_PRBS *
                                            NOF_SUBCARRIERS_PER_RB * MAX_NSYMB_PER_SLOT * 2 * sizeof(uint16_t));
    (void)engine->reserve_buffer(
        gpu_pilots,
        2 * static_cast<std::size_t>(MAX_DMRS_SYMBOLS) * MAX_LAYERS * MAX_NOF_PILOTS_SYMBOL * sizeof(float));
    (void)engine->reserve_buffer(
        gpu_rx_pilots,
        2 * static_cast<std::size_t>(MAX_DMRS_SYMBOLS) * (MAX_LAYERS / 2) * MAX_NOF_PILOTS_SYMBOL * sizeof(float));
    (void)engine->reserve_shared_buffer(gpu_nv, sizeof(float));
    // S13-P2: the EPRE sum the extraction's command buffer writes, and the HOST reads when the hop
    // completes. Reserved for the same reason as the two above: the wrap cache is pointer-keyed and a
    // request larger than its cached entry re-maps it.
    (void)engine->reserve_shared_buffer(gpu_ls_epre, kEpreSlots * sizeof(float));
    // K5's per-hop RSRP regions are exported to the shared cache. Reserve the whole ring at capacity
    // so the first wrap of the base is the allocation mapping, not a too-short request over a
    // page-rounded allocation.
    (void)engine->reserve_shared_buffer(gpu_rsrp, kRsrpBlocks * kRsrpSlots * sizeof(float));
  }

  // The matrix kernels need their own warm-up (JIT + zero-copy cache entry sized
  // MAX_LAYERS * ceil(max_blocks/4) * 72 * 8 floats - larger than any later call).
  if (matrix_ready) {
    (void)engine->run_nn(
        gpu_a, gpu_r_hp, gpu_w, gpu_qy, gpu_h, MAX_BLOCK_OUT, MAX_BLOCK_PILOTS, MAX_LAYERS, max_blocks);
  }
}

port_channel_estimator_metal_mmse_impl::~port_channel_estimator_metal_mmse_impl()
{
  free_aligned(gpu_a);
  free_aligned(gpu_r_hp);
  free_aligned(gpu_w);
  free_aligned(gpu_y);
  free_aligned(gpu_qy);
  free_aligned(gpu_h);
  free_aligned(gpu_ce);
  free_aligned(gpu_nv);
  free_aligned(gpu_pilots);
  free_aligned(gpu_rx_pilots);
  free_aligned(gpu_ls_ref);
  free_aligned(gpu_ls_out);
  free_aligned(gpu_ls_cfo);
  free_aligned(gpu_ls_epre);
  free_aligned(gpu_ls_smoothed);
  free_aligned(gpu_ls_sigma2);
  free_aligned(gpu_rsrp);
  free_aligned(gpu_ta);
}

unsigned port_channel_estimator_metal_mmse_impl::stage_device_noise_inputs(const fd_td_estimation_stage_args& args,
                                                                             unsigned                           npt,
                                                                             bool device_builds_pilots)
{
  const unsigned npf         = args.nof_symbol_pilots;
  const unsigned nof_cdm_hop = args.rx_pilots.size().nof_slices;
  // \note The caps are the BUFFERS' (gpu_rx_pilots is allocated for MAX_LAYERS / 2 CDM groups), and
  //       they are a superset of K4's own gate - which now keys on this call's answer instead of
  //       re-deriving it, so a geometry that does not fit cannot leave K4 reading unstaged pilots.
  if ((npf == 0) || (nof_cdm_hop == 0) || (npt == 0) || (npt > MAX_DMRS_SYMBOLS) ||
      (nof_cdm_hop > MAX_LAYERS / 2) || (npf > MAX_NOF_PILOTS_SYMBOL)) {
    return 0;
  }
  // The hops the DEVICE builds for are not staged: the extraction kernel stores the received pilots it
  // reads into this very buffer, in this very layout (S13-P2, see mmse_pilots_lse). Copying the host's
  // copy in first would be the write half of the round trip the lane is trying to remove - and the
  // host's copy no longer exists on those hops (the base class skips the extraction entirely).
  if (device_builds_pilots) {
    return nof_cdm_hop;
  }
  for (unsigned i_dmrs = 0; i_dmrs != npt; ++i_dmrs) {
    for (unsigned i_group = 0; i_group != nof_cdm_hop; ++i_group) {
      span<const cf_t> src = args.rx_pilots.get_symbol(i_dmrs, i_group);
      float* dst = gpu_rx_pilots + ((static_cast<std::size_t>(i_dmrs) * nof_cdm_hop + i_group) * npf) * 2;
      for (unsigned j = 0; j != npf; ++j) {
        dst[2 * j]     = src[j].real();
        dst[2 * j + 1] = src[j].imag();
      }
    }
  }
  // CROSSING (host -> device): these are the SAME received pilots account_host_grid_read() reported
  // the host taking off the device-written grid, handed straight back into a buffer the noise stage
  // reads. Only counted when that grid really is the device's: on a host-built grid (a CPU pipeline,
  // or a lane whose DFT ran on the host) the host is writing its OWN data, which is not a crossing.
  if (args.grid.get_device_view().is_valid()) {
    phy_pipeline_crossings::count_host_write_site(
        "ce: rx pilots staged (host)",
        static_cast<uint64_t>(npt) * nof_cdm_hop * npf * sizeof(cf_t));
  }
  // Symbol start times: the CFO phasors of both the noise reduction and K4 read them, but since batch
  // 5g they are not staged - the kernels derive them from (numerology, cp), and the geometry that says
  // which is read where the stages are built.
  return nof_cdm_hop;
}

float port_channel_estimator_metal_mmse_impl::estimate_sigma2(const fd_td_estimation_stage_args& args)
{
  const unsigned nof_layers        = args.dmrs_patterns.size();
  const unsigned nof_symbol_pilots = args.nof_symbol_pilots;
  const unsigned nof_dmrs_symbols  = args.nof_dmrs_symbols;
  const auto&    hop_rb_mask =
      (args.hop == 0) ? args.dmrs_patterns.front().rb_mask : args.dmrs_patterns.front().rb_mask2;
  const unsigned nof_prb = hop_rb_mask.count();
  const unsigned stride  = configure_interpolator(args.dmrs_patterns.front().re_pattern).stride;

  const unsigned enlarged_size = nof_symbol_pilots + 2 * MAX_V_PILOTS;
  tmp_lse_enlarged.resize({.nof_subc = enlarged_size, .nof_symbols = nof_dmrs_symbols, .nof_slices = nof_layers});
  tmp_filtered_enlarged.resize({.nof_subc = enlarged_size, .nof_symbols = nof_dmrs_symbols, .nof_slices = nof_layers});
  modular_re_measurement<cf_t, MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS> tmp_lse(tmp_lse_enlarged);
  modular_re_measurement<cf_t, MAX_NOF_DMRS_SYMBOLS, MAX_LAYERS> tmp_filtered(tmp_filtered_enlarged);
  tmp_lse.assign(tmp_lse_enlarged, MAX_V_PILOTS, nof_symbol_pilots);
  tmp_filtered.assign(tmp_filtered_enlarged, MAX_V_PILOTS, nof_symbol_pilots);

  // The caller has already applied the DM-RS to data scaling (1 / beta) to the LSE pilots, exactly
  // like the classical FD stage, so here they only need smoothing. estimate_noise() reconstructs the
  // received (unscaled) pilots from this buffer and beta, and returns the residual in the received
  // domain. ls_pilot() applies that scaling per element, from whichever side built the pilots.
  // CROSSING (device -> host): every pilot below comes out of ls_pilot(), i.e. out of the DEVICE's
  // least-squares buffer when the device built them. This is the host's sigma2 fallback
  // (OCUDU_CE_DEV_SIGMA2=0, or a geometry the device reduction refused), and the read is named so a
  // fallback hop can be attributed to it (S13-P1).
  if (device_ls_valid) {
    phy_pipeline_crossings::count_host_read_site(
        "ce: sigma2 from the device LSE",
        static_cast<uint64_t>(nof_layers) * nof_dmrs_symbols * nof_symbol_pilots * sizeof(cf_t));
  }
  for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
    for (unsigned i_symbol = 0; i_symbol != nof_dmrs_symbols; ++i_symbol) {
      span<cf_t> dst = tmp_lse.get_symbol(i_symbol, i_layer);
      for (unsigned j = 0; j != dst.size(); ++j) {
        dst[j] = ls_pilot(args, i_symbol, i_layer, j, /*scaled=*/true);
      }
      apply_fd_smoothing(tmp_filtered_enlarged.get_symbol(i_symbol, i_layer),
                         tmp_lse_enlarged.get_symbol(i_symbol, i_layer),
                         nof_prb,
                         stride,
                         port_channel_estimator_fd_smoothing_strategy::filter);
    }
  }

  // \brief CFO the residual below is rotated with: the one that belongs to the LSE being smoothed.
  //
  // K0-a OVERWRITES pilots_lse_view with the device's own LSE and applies the DEVICE's CFO to it in
  // that same command buffer, so smoothing that buffer and then rotating the residual with the host's
  // estimate (args.cfo_hop) mixes two phase ramps. That is not a sigma2 difference - it is the
  // difference between the two CFO estimators - and on a 4-layer capture whose estimates differ by
  // 5e-3 it made the device disagree with this reference by 1.4e-02, while agreeing to 1.3e-07 once
  // the kernel's own CFO was used. On a host-built LSE the host's estimate is the matching one.
  if (device_ls_valid && host_reads_device_scalars()) {
    phy_pipeline_crossings::count_host_read_site("ce: cfo scalar (host read)",
                                                 sizeof(float)); // CROSSING: device-produced.
  }
  const std::optional<float> cfo_ref = (device_ls_valid && host_reads_device_scalars())
                                           ? std::optional<float>(gpu_ls_cfo[cfo_slot_])
                                           : args.cfo_hop;

  // Noise variance from the existing classical estimator, averaged over the CDM layer pairs.
  float    sigma2  = 0.0F;
  unsigned n_pairs = 0;
  for (unsigned i_layer = 0; i_layer < nof_layers; i_layer += 2U) {
    const unsigned stop_layer = std::min(i_layer + 2U, nof_layers);
    const float    energy     = ocudu::estimate_noise(args.pilots,
                                                   args.rx_pilots,
                                                   tmp_filtered,
                                                   args.beta_scaling,
                                                   args.pattern_symbols,
                                                   cfo_ref,
                                                   args.symbol_start_epochs,
                                                   args.compensate_cfo_flag,
                                                   args.first_symbol,
                                                   args.last_symbol,
                                                   args.hop_offset,
                                                   i_layer,
                                                   stop_layer);
    sigma2 += energy / static_cast<float>(nof_symbol_pilots * nof_dmrs_symbols * (stop_layer - i_layer));
    ++n_pairs;
  }
  return n_pairs == 0 ? 0.0F : sigma2 / static_cast<float>(n_pairs);
}

metal::mmse_engine::corr_stage port_channel_estimator_metal_mmse_impl::correlation_stage(
    const channel_statistics&                     stats,
    const bounded_bitset<NOF_SUBCARRIERS_PER_RB>& re_pattern,
    unsigned                                       b_prb,
    span<const unsigned>                           dmrs_slot_symbols,
    unsigned                                       scs_khz,
    unsigned                                       sys_offset,
    unsigned&                                      nout,
    unsigned&                                      L,
    unsigned                                       a_stride,
    unsigned                                       r_stride)
{
  const unsigned nf  = b_prb * NOF_SUBCARRIERS_PER_RB;
  const unsigned npt = dmrs_slot_symbols.size();
  const unsigned npf = b_prb * re_pattern.count();
  L                  = npt * npf;
  nout               = nf * MAX_NSYMB_PER_SLOT;

  // Slots are addressed by the SLOT's strides, the block by its own L / nout. They differ when this
  // block is tucked into another geometry's slots (the merged edge block: slot stride L_std, block
  // order L_e). ocudu_assert rather than a silent clamp: a stride smaller than the block would have
  // the kernel write rows on top of each other.
  ocudu_assert((a_stride >= L) && (r_stride >= nout), "Slot strides must cover the block geometry.");

  metal::mmse_engine::corr_stage c{};
  c.a            = gpu_a + static_cast<std::size_t>(sys_offset) * a_stride * a_stride;
  c.r_hp         = gpu_r_hp + static_cast<std::size_t>(sys_offset) * r_stride * a_stride;
  c.a_l_stride   = a_stride;
  c.r_stride     = r_stride;
  c.a_sys_stride = a_stride * a_stride;
  c.r_sys_stride = r_stride * a_stride;
  c.l            = L;
  c.nf         = nf;
  c.npf        = npf;
  c.ncomb      = re_pattern.count();
  c.ts         = 1.0F / (static_cast<float>(scs_khz) * 1000.0F * MAX_NSYMB_PER_SLOT);
  c.scs_hz     = static_cast<float>(scs_khz) * 1000.0F;
  c.fd_hz      = stats.fd_hz;
  c.tau_rms_s  = stats.tau_rms_s;
  c.sigma2     = stats.sigma2;
  // S-7g-20 (K0-a fusion), first half: A's diagonal is loaded from the extraction's own command buffer
  // output instead of from \c stats.sigma2 (see device_sigma2_rel and k0a_ratio_from_device_enabled()).
  // The BASE goes over, with the slot the ratio lives in - the kernel indexes the base, so passing the
  // element's own address would read past the buffer (that mistake loaded A with no noise at all).
  // \c c.sigma2 still carries the HOST's ratio, so every caller that reads it - the matrix flavor's
  // host build, the merged edge block, a fallback staging - keeps using the host's float, which is the
  // value that must not move.
  c.sigma2_dev  = device_sigma2_rel;
  c.sigma2_slot = kRatioSlot;
  for (unsigned k = 0; k != npt; ++k) {
    c.dmrs_slots[k] = dmrs_slot_symbols[k];
  }
  {
    unsigned n = 0;
    for (unsigned pos = 0; (pos != NOF_SUBCARRIERS_PER_RB) && (n != c.ncomb); ++pos) {
      if (re_pattern.test(pos)) {
        c.pilot_re[n++] = pos;
      }
    }
  }
  return c;
}

bool port_channel_estimator_metal_mmse_impl::build_correlation_matrices_device(
    const channel_statistics&                     stats,
    const bounded_bitset<NOF_SUBCARRIERS_PER_RB>& re_pattern,
    unsigned                                       b_prb,
    unsigned                                       gb_start,
    span<const unsigned>                           dmrs_slot_symbols,
    unsigned                                       scs_khz,
    unsigned                                       sys_offset,
    unsigned                                       n_layers,
    unsigned&                                      nout,
    unsigned&                                      L)
{
  const unsigned nf  = b_prb * NOF_SUBCARRIERS_PER_RB;
  const unsigned npt = dmrs_slot_symbols.size();
  const unsigned npf = b_prb * re_pattern.count();
  L                  = npt * npf;
  nout               = nf * MAX_NSYMB_PER_SLOT;

  metal::mmse_engine::corr_stage c{};
  // The slots are addressed exactly as stage_engine_group() writes them, so a system built here is
  // the one K1 (or the weights kernels) reads.
  c.a                = gpu_a + static_cast<std::size_t>(sys_offset) * L * L;
  c.r_hp             = gpu_r_hp + static_cast<std::size_t>(sys_offset) * nout * L;
  // The kernel writes the PACKED L x L and nout x L regions, one system after another, exactly
  // where the host staging copies used to put them: the row stride it steps by is L, not the slot's
  // stride (the pad beyond L is the caller's, and the device build never touches it).
  c.a_l_stride       = L;
  c.r_stride         = nout;
  c.l                = L;
  c.nf               = nf;
  c.npf              = npf;
  c.ncomb            = re_pattern.count();
  c.ts               = 1.0F / (static_cast<float>(scs_khz) * 1000.0F * MAX_NSYMB_PER_SLOT);
  c.scs_hz           = static_cast<float>(scs_khz) * 1000.0F;
  c.fd_hz            = stats.fd_hz;
  c.tau_rms_s        = stats.tau_rms_s;
  c.sigma2           = stats.sigma2;
  // A1 (dev doc 6.169): THIS is the noise loading the matrices are built with, so this is where the
  // spread that the reuse window trades against is measured. It used to be sampled from
  // corr_stage::sigma2 at the call site, which read 0 because this field is not filled on every route.
  for (unsigned k = 0; k != npt; ++k) {
    c.dmrs_slots[k] = dmrs_slot_symbols[k];
  }
  // Pilot positions within a PRB, ascending - the same walk the host's pilot_sc[] does.
  {
    unsigned n = 0;
    for (unsigned pos = 0; (pos != NOF_SUBCARRIERS_PER_RB) && (n != c.ncomb); ++pos) {
      if (re_pattern.test(pos)) {
        c.pilot_re[n++] = pos;
      }
    }
  }
  (void)gb_start;
  const bool ok = engine->build_correlation(c, n_layers);
  return ok;
}

void port_channel_estimator_metal_mmse_impl::build_correlation_matrices(
    const channel_statistics&                     stats,
    const bounded_bitset<NOF_SUBCARRIERS_PER_RB>& re_pattern,
    unsigned                                       n_prb,
    span<const unsigned>                           dmrs_slot_symbols,
    unsigned                                       scs_khz,
    span<float>                                    a_out,
    span<float>                                    r_hp_out,
    unsigned&                                      nout,
    unsigned&                                      L)
{
  const unsigned nf  = n_prb * NOF_SUBCARRIERS_PER_RB;
  const unsigned npt = dmrs_slot_symbols.size();
  const unsigned npf = n_prb * re_pattern.count();
  L                  = npt * npf;
  nout               = nf * MAX_NSYMB_PER_SLOT;

  // Pilot subcarrier positions within the block (symbol-major pilot ordering).
  static_vector<unsigned, MAX_BLOCK_PILOTS> pilot_sc;
  for (unsigned prb = 0; prb != n_prb; ++prb) {
    re_pattern.for_each(0, re_pattern.size(), [&](unsigned pos) {
      pilot_sc.push_back(prb * NOF_SUBCARRIERS_PER_RB + pos);
    });
  }

  const float scs_hz = static_cast<float>(scs_khz) * 1000.0F;
  const float ts     = 1.0F / (scs_hz * MAX_NSYMB_PER_SLOT);
  // Diagonal ridge: a singularity guard only. It is NOT what sets A's conditioning - sigma2 (the
  // noise-to-pilot-power ratio, ~1e-3) dominates it, and both are far below the smallest eigenvalue
  // the correlation model produces. That is why cond_2(A) reaches ~2e4 on a real capture, and why
  // float32 inversion of A is the accuracy limit of this estimator: measured, the host Gauss-Jordan
  // reaches 1.7e-1 element-wise relative error there and the device kernel 9.7e-1, while a float64
  // factorization reaches 4.6e-10. Raising this ridge buys accuracy back (at 1e-2 the device error
  // drops to 1.8e-2), but that is NOT a free accuracy budget: on 240 staged captures, raising it to
  // 1e-2 changed the published LLR in 221 of them (SINR moved only 0.01-0.31 dB, which is why the
  // knob looked harmless at first). It therefore changes what the receiver decides, and is not a
  // way to buy the device inversion back - see the plan.
  const float ridge  = 1e-6F;

  // --- A = R_pp + sigma2_rel I + ridge I = kron(R_t_pp, R_f_pp) + (sigma2_rel + ridge) I ---
  // R_pp is the correlation of unit-power pilots (its diagonal is one), while the pilots the
  // weights are applied to carry the received power. The diagonal loading must therefore be the
  // noise-to-pilot-power RATIO: with an absolute noise power the regularization follows the radio
  // gain, and away from the nominal level the weights are under-regularized and blow up (the
  // channel estimates and the reported noise variance explode) or over-smooth the channel.
  std::fill(a_out.begin(), a_out.begin() + L * L, 0.0F);
  for (unsigned t1 = 0; t1 != npt; ++t1) {
    for (unsigned t2 = 0; t2 != npt; ++t2) {
      const float rt = rt_corr(std::abs(static_cast<int>(dmrs_slot_symbols[t1]) -
                                        static_cast<int>(dmrs_slot_symbols[t2])) *
                                   ts,
                               stats.fd_hz);
      for (unsigned f1 = 0; f1 != npf; ++f1) {
        for (unsigned f2 = 0; f2 != npf; ++f2) {
          const float rf = rf_corr(std::abs(static_cast<int>(pilot_sc[f1]) - static_cast<int>(pilot_sc[f2])) * scs_hz,
                                   stats.tau_rms_s);
          a_out[(t1 * npf + f1) * L + (t2 * npf + f2)] = rt * rf;
        }
      }
    }
  }
  for (unsigned i = 0; i != L; ++i) {
    a_out[i * L + i] += stats.sigma2 + ridge;
  }

  // --- R_hp = kron(R_t_hp, R_f_hp) ---
  for (unsigned sym = 0; sym != MAX_NSYMB_PER_SLOT; ++sym) {
    for (unsigned sc = 0; sc != nf; ++sc) {
      const unsigned o = sym * nf + sc;
      for (unsigned t2 = 0; t2 != npt; ++t2) {
        const float rt = rt_corr(std::abs(static_cast<int>(sym) - static_cast<int>(dmrs_slot_symbols[t2])) * ts,
                                 stats.fd_hz);
        for (unsigned f2 = 0; f2 != npf; ++f2) {
          const float rf = rf_corr(std::abs(static_cast<int>(sc) - static_cast<int>(pilot_sc[f2])) * scs_hz,
                                   stats.tau_rms_s);
          r_hp_out[o * L + (t2 * npf + f2)] = rt * rf;
        }
      }
    }
  }
}

bool port_channel_estimator_metal_mmse_impl::gauss_jordan_invert(span<float> a, unsigned n)
{
  // Row-major [A | I] with 2n columns; partial pivoting.
  const unsigned n2 = 2 * n;
  for (unsigned col = 0; col != n; ++col) {
    unsigned pivot = col;
    float    pv    = std::abs(a[col * n2 + col]);
    for (unsigned r = col + 1; r != n; ++r) {
      const float v = std::abs(a[r * n2 + col]);
      if (v > pv) {
        pv    = v;
        pivot = r;
      }
    }
    if (pv < 1e-12F) {
      return false;
    }
    if (pivot != col) {
      for (unsigned c = 0; c != n2; ++c) {
        std::swap(a[col * n2 + c], a[pivot * n2 + c]);
      }
    }
    const float inv = 1.0F / a[col * n2 + col];
    for (unsigned c = 0; c != n2; ++c) {
      a[col * n2 + c] *= inv;
    }
    for (unsigned r = 0; r != n; ++r) {
      if (r == col) {
        continue;
      }
      const float factor = a[r * n2 + col];
      if (factor == 0.0F) {
        continue;
      }
      for (unsigned c = 0; c != n2; ++c) {
        a[r * n2 + c] -= factor * a[col * n2 + c];
      }
    }
  }
  return true;
}

port_channel_estimator_metal_mmse_impl::ls_geometry
port_channel_estimator_metal_mmse_impl::ls_geometry_of(const fd_td_estimation_stage_args& args) const
{
  ls_geometry geom;

  const unsigned nof_layers = args.dmrs_patterns.size();
  if ((nof_layers == 0) || (nof_layers > MAX_LAYERS)) {
    return geom;
  }

  const auto& hop_rb_mask =
      (args.hop == 0) ? args.dmrs_patterns.front().rb_mask : args.dmrs_patterns.front().rb_mask2;
  const unsigned nof_prb = hop_rb_mask.count();
  const unsigned comb    = args.dmrs_patterns.front().re_pattern.count();
  geom.nof_prb           = nof_prb;
  geom.ncomb             = comb;
  geom.nof_pilots        = nof_prb * comb;

  // DM-RS symbols of the hop, counted exactly like the stage's own loop.
  unsigned npt = 0;
  args.pattern_symbols.for_each(args.first_symbol, args.last_symbol, [&](unsigned) { ++npt; });

  // A contiguous allocation only: the kernels index the hop as first_prb + k/ncomb, which is the
  // same restriction the device gather of the equalizer works under. The rest is the kernels'
  // compile-time contract and the staging buffers' capacity.
  const bool contiguous =
      (nof_prb != 0) && ((hop_rb_mask.find_highest() + 1 - hop_rb_mask.find_lowest()) == nof_prb);
  geom.ok = (npt != 0) && (npt == args.nof_dmrs_symbols) && contiguous && (comb != 0) &&
            (geom.nof_pilots == args.nof_symbol_pilots) && (geom.nof_pilots <= MAX_NOF_PILOTS_SYMBOL) &&
            args.grid.get_device_view().is_valid();
  return geom;
}

void port_channel_estimator_metal_mmse_impl::account_host_grid_read(unsigned nof_re, bool device_written)
{
  if (device_written) {
    // CROSSING (device -> host): the received DM-RS resource elements the base class just extracted
    // were written by the front-end DFT ON THE DEVICE, and the host now holds them in rx_pilots.
    // NAMED since S13-P1: it is the read a fallback hop pays (the device builds these pilots on every
    // hop it covers), so the read table has to say which one it was.
    phy_pipeline_crossings::count_host_read_site("ce: rx pilots extracted (host)",
                                                 static_cast<uint64_t>(nof_re) * sizeof(cbf16_t));
  }
}

bool port_channel_estimator_metal_mmse_impl::stage_produces_ls_pilots(const fd_td_estimation_stage_args& args) const
{
  if (!device_ls_enabled() || ls_check_enabled() || !engine_ready) {
    return false;
  }
  return ls_geometry_of(args).ok;
}

bool port_channel_estimator_metal_mmse_impl::stage_produces_hop_inputs(const fd_td_estimation_stage_args& args) const
{
  // The same answer as stage_produces_ls_pilots(), plus the EPRE reduction. The base class asks this
  // one BEFORE it would extract the received pilots, so every host consumer of them must be covered for
  // the hop it says yes about: the least-squares pilots and the CFO are the stage's own
  // (stage_produces_ls_pilots()), the noise variance is K4's - its inputs are that same array, built by
  // that same kernel - and the EPRE sum is mmse_pilots_epre's.
  //
  // A metallib without the EPRE kernel therefore keeps the host extraction: the device would build the
  // pilots but publish no sum, and the base class would have nothing to accumulate the statistic from.
  const bool device_builds = stage_produces_ls_pilots(args) && (engine != nullptr) && engine->epre_available();

  // Announce the route once per process. WHO extracts the received pilots is the difference between
  // this batch and the two crossings it removes, and the offline A/B has to be able to see that the two
  // binaries it compares really took different routes - a mis-paired metallib agrees with itself (see
  // ab_replay_bins.sh, whose pairing assertion keys on this line for S13-P2). Per-hop refusals are NOT
  // announced here: a hop that falls back is a hop whose extraction the crossing counter reports.
  static std::once_flag announced;
  std::call_once(announced, [device_builds]() {
    std::fprintf(stderr,
                 device_builds ? "[ce_inputs] received pilots: built on the DEVICE (the extraction kernel stores them; "
                                 "the host extracts and stages nothing)\n"
                               : "[ce_inputs] received pilots: extracted on the HOST (the device build is unavailable: "
                                 "geometry, knobs or metallib)\n");
  });
  return device_builds;
}

std::optional<float> port_channel_estimator_metal_mmse_impl::get_device_epre_sum() const
{
  // Only for a hop the device produced it for: the slot rotates, and the previous hop's value would
  // otherwise be added to this hop's statistic (see device_epre_valid).
  if (!device_epre_valid) {
    return std::nullopt;
  }
  return gpu_ls_epre[epre_slot_];
}

cf_t port_channel_estimator_metal_mmse_impl::ls_pilot(const fd_td_estimation_stage_args& args,
                                                     unsigned                        i_symbol,
                                                     unsigned                        i_layer,
                                                     unsigned                        j,
                                                     bool                            scaled) const
{
  const float scale = scaled ? (1.0F / args.beta_scaling) : 1.0F;

  if (device_ls_valid) {
    // [symbol][layer][pilot], real/imag interleaved, nof_symbol_pilots per (symbol, layer) - the
    // layout K0-a staged (its gate makes its nof_pilots == args.nof_symbol_pilots).
    const float* p = gpu_ls_out +
                     ((static_cast<std::size_t>(i_symbol) * args.dmrs_patterns.size() + i_layer) *
                          args.nof_symbol_pilots +
                      j) * 2;
    return cf_t(p[0] * scale, p[1] * scale);
  }

  // No device result for this hop: the host pre-stage filled pilots_lse_view, in the received domain.
  cf_t v = args.pilots_lse_view.get_symbol(i_symbol, i_layer)[j];
  return scaled ? v * scale : v;
}

metal::ce_lane_order port_channel_estimator_metal_mmse_impl::ce_lane_order_from_env()
{
  // DEFAULT merged (S13-P3, flipped 2026-09-20): the whole deferred hop - the extraction, the weights,
  // and then the equalization and the demapping - is ONE submission, so the receiving chain's control
  // plane has exactly one commit per reception and the host does not take part in the middle of the lane
  // at all. That is the goal's control-plane half (design document 5.8.2, P3).
  //
  // \note CORRECTION (dev doc 6.189/6.196, leg p150, 2026-09-29): the count this comment used to quote as
  //       the PROOF - "cbs/lane 1.00 (max 1), mmse_ce commits per hop 1.000, lane gap 0" - is NOT what the
  //       merged route reads on air. It reads cbs/lane = 2.00: the extraction + the weights really do ride
  //       the lane's burst (one commit), but the hop pays a SECOND one for the correlation matrices, which
  //       `flush_correlations_fenced()` commits on a chain of its own (`arm_gpu_time("ce_weights")` is
  //       issued at BOTH sites, mmse_engine :1151/:1224 and :2960, which is why one label covers two
  //       commits per hop). The intent above is therefore not yet met, and the reason is a fence that
  //       needs a command-buffer boundary - not the state machine. What is left to fix is this comment,
  //       not the route: the two commits are each carrying a real ordering promise.
  //
  // It was implemented and verified on air a session earlier and deliberately left off by default,
  // because its price is latency: the merged submission cannot start the equalizer until the whole hop
  // is encoded, and under a bursty uplink one larger submission queues longer than two overlappable
  // ones. Measured then as +1650us on the median, but CONFOUNDED - the two legs ran under different
  // load. The flip is therefore paired with a leg pair (event against the new default, back to back) so
  // the price is finally read under the same load, and with the same escape hatch as every other stage:
  //
  //   OCUDU_CE_LANE_ORDER=event   -> one line back to the P2 route (2.00 submissions per hop).
  //
  // The other orders, kept because the legs that measured them are the line's history:
  //   * event  - the estimator commits its own command buffer and the lane burst waits for it through the
  //     back-end stage fence. P2's route: 2.00 submissions, and the estimator's GPU work overlaps the
  //     host encoding the equalization and the demapping;
  //   * host_wait - the same own command buffer, waited for by the host right after the commit. The route
  //     until S-7g-16, and the reason the lane used to pay ~125us of [ul_equalization_demod];
  //   * burst - the estimator's dispatches ride the lane's shared command buffer (S-7g-16, Step 1b).
  //     One submission for the whole lane as well, but the estimator cannot start before the group is
  //     fully encoded, which cost the same ~125us as a latency debt.
  // All four are byte-identical by construction (the estimator's unit test compares them), so the choice
  // is purely "how much of the estimator's GPU work overlaps the host's encoding, and how many
  // submissions the control plane pays for".
  const char* order = std::getenv("OCUDU_CE_LANE_ORDER");
  if (order != nullptr) {
    const std::string value(order);
    if (value == "event") {
      return metal::ce_lane_order::event;
    }
    if ((value == "wait") || (value == "host_wait")) {
      return metal::ce_lane_order::host_wait;
    }
    if (value == "burst") {
      return metal::ce_lane_order::burst;
    }
    if (value == "merged") {
      return metal::ce_lane_order::merged;
    }
    // A typo must not silently select a route: say so once, loudly, and run the default.
    static const bool warned = []() {
      ocudulog::fetch_basic_logger("PHY").error(
          "PUSCH: unknown OCUDU_CE_LANE_ORDER value (expected merged, event, wait or burst) - using merged");
      return true;
    }();
    (void)warned;
    return metal::ce_lane_order::merged;
  }
  // Deprecated numeric alias of the S-7g-16 knob, kept because the legs, the A/B script and the design
  // document refer to it: 1 meant "the estimator's dispatches ride the lane burst", 0 "the estimator keeps
  // its own command buffer". Read ONLY when the new name is unset, so a leg can set either one.
  if (const char* legacy = std::getenv("OCUDU_CE_FUSED_BURST"); legacy != nullptr) {
    return (std::strtoul(legacy, nullptr, 10) != 0) ? metal::ce_lane_order::burst : metal::ce_lane_order::host_wait;
  }
  return metal::ce_lane_order::merged;
}

void port_channel_estimator_metal_mmse_impl::apply_fd_td_estimation_stage(fd_td_estimation_stage_args& args)
{
  // Start of a hop, for the refusal record: everything counted from here on belongs to THIS hop, so a
  // consumer that has to decide about it can ask why the device did not cover it (see
  // mmse_refusals::begin_hop and device_shortfall_reason()).
  mmse_refusals::begin_hop();
  // ---- P6.1: the LANE GRID (plan doc §11) - a hop commits on a host-time grid that comes from the RADIO,
  // not from when the data arrived. A delay cannot remove jitter; a clock can - and the clock is anchored in
  // the receive path (lane_grid_note_slot), so this side only WAITS. macOS-only and off by default: with the
  // knob off this returns at once and a leg is byte-identical. `late` in [lane_grid] counts the hops whose
  // instant had ALREADY passed when the lane began, and `overshoot` says how precisely the wait landed.
  compat::lane_grid_wait(args.slot);
  // Diagnostics (see ocudu_metal_lane_clock.h): the earliest host reading of this lane. Paired with
  // the shared "front end finished" reading and with the extraction's commit, it splits the lane's
  // GPU gap into "the host had not handed the lane over yet" and "the burst waited on the fence".
  // The slot is recorded with it (P0-5): it is the key the lane probe pairs this hop's residency/busy
  // with the phase-segment sample of the SAME hop, and this call is where a hop's lane begins.
  metal::lane_clock.mark_stage_entry(args.slot);
  // ---- S-7g-19 (fused lane), Step 1': WHOSE command buffer this hop's dispatches go into -------------
  // The order is decided per hop and handed to the engine (see ce_lane_order in the engine's header):
  // event commits the estimator's own command buffer early and lets the lane burst wait for it through the
  // back-end stage fence, host_wait waits for it here, burst encodes it into the lane's shared command
  // buffer. The gate is the base class's answer to "will this hop be completed AFTER the rest of the chain
  // has had its turn" (args.deferred); it is FALSE for a hop that completes inside its own submit, where
  // nobody would commit a burst before complete_fd_td_estimation_stage() reads the hop's scalars back.
  //
  // Set on EVERY hop, both ways: the adapter outlives the hop, and an engine left in burst order would
  // silently dispatch a later synchronous hop into a burst nobody owns.
  //
  // Read per hop instead of cached in a static because the A/B has to be switchable inside one process:
  // the Metal estimator's unit test compares the orders on the same input.
  const metal::ce_lane_order order = ce_lane_order_from_env();
  // \c merged (S13-P3) rides the lane's burst too - the difference is WHICH command buffer that
  // burst continues in (the extraction's, held open for the weights: see
  // pilots_stage::hold_for_weights) - so the completion is the same one.
  fused_burst_hop = args.deferred && ((order == metal::ce_lane_order::burst) ||
                                      (order == metal::ce_lane_order::merged));
  if (engine != nullptr) {
    // A hop the caller left running takes the selected order. A hop that COMPLETES INSIDE ITS OWN SUBMIT
    // never joins the lane's burst, whatever the knob says, and the engine cannot make that call: its
    // asynchronous entry point serves both (the inline route submits without waiting and completes the
    // stage in the same call, see stage_pending), so "which entry point ran" does not answer "may these
    // dispatches live in the lane's burst". Only this adapter knows whether the hop is complete, so the
    // gate is here. Handing a non-deferred hop to the burst leaves its dispatches in a command buffer
    // nobody commits: measured as an all-zero estimator output on every hop of the inline route.
    engine->set_lane_order(args.deferred ? order : metal::ce_lane_order::host_wait);
    // D1 step 2: tell the engine WHICH grid this hop reads, so its extraction can adopt the receiving
    // chain's block if one was handed over for it (see mmse_engine::set_hop_grid()). Per hop, both ways:
    // the engine does not keep the key, and a hop that follows one which adopted must not inherit its grid.
    // Only a device-addressable grid could have been written by a device block at all.
    const resource_grid_device_view hop_grid = args.grid.get_device_view();
    engine->set_hop_grid(hop_grid.is_valid() ? hop_grid.base : nullptr, args.slot);
  }

  const unsigned nof_layers = args.dmrs_patterns.size();
  const auto&    hop_rb_mask =
      (args.hop == 0) ? args.dmrs_patterns.front().rb_mask : args.dmrs_patterns.front().rb_mask2;
  const unsigned nof_prb = hop_rb_mask.count();
  const unsigned scs_khz = scs_to_khz(args.scs);

  // DM-RS slot symbol indices of the current hop (ascending).
  static_vector<unsigned, MAX_NOF_DMRS_SYMBOLS> dmrs_sym;
  args.pattern_symbols.for_each(args.first_symbol, args.last_symbol, [&](unsigned s) { dmrs_sym.push_back(s); });
  const unsigned npt = dmrs_sym.size();

  // Per-hop state of the deferred unpack, set HERE and not in the device-LS branch below: it decides
  // which symbols the completion publishes, which is needed even when the device builds nothing
  // (OCUDU_CE_CPU_LS=1 and the other host routes) - the hop statistics read the same DM-RS pilots
  // either way. The symbols are the DM-RS ones (the statistics' input) plus the whole grid when the
  // slot hops, where hop 0's estimates must be out before hop 1's batch overwrites the device
  // buffers they would be read from (see complete_fd_td_estimation_stage()).
  unpack_npt     = npt;
  unpack_hopping = args.dmrs_patterns.front().hopping_symbol_index.has_value();
  for (unsigned k = 0; k != npt; ++k) {
    unpack_dmrs_sym[k] = dmrs_sym[k];
  }
  // This hop's batches are about to overwrite the ones the previous hop's host grid would be
  // materialized from: drop that pending work (a hopping hop published it at its completion).
  host_grid_pending = false;
  nof_host_unpacks  = 0;

  // ---- WHO builds this hop's received pilots ------------------------------------------------------
  // The same gate that decides the least-squares pilots (stage_produces_ls_pilots() in the base class
  // reads it through ls_geometry_of()): the extraction kernel reads the grid IN PLACE, so a hop whose
  // geometry it accepts is a hop whose received pilots the device produces - and the host must then
  // keep its hands off them (there is nothing to stage, and nothing to extract). Computed here,
  // BEFORE the staging below and before K0-a's dispatch, because the staging needs the answer.
  // One device hop: the data of this hop lives on the device (the front-end DFT wrote the grid), so
  // the crossing counts can be read per hop. It used to be incremented only when the DEVICE BUILT THE
  // LEAST-SQUARES PILOTS - which made the denominator zero on exactly the routes where a host fallback
  // produces crossings: with OCUDU_CE_CPU_LS=1 the line read "over 0 device hop(s) = 0.00 read(s) +
  // 0.00 write(s) per hop" while the sites below it named a read and a write, and the check came out
  // NOT APPLICABLE instead of FAILED. Found by S13-P1's forced-fallback self-check, which is what that
  // check is for. Per hop, and the stage runs once per hop.
  if (args.grid.get_device_view().is_valid()) {
    phy_pipeline_crossings::count_device_hop();
  }
  const ls_geometry geom                  = ls_geometry_of(args);
  const bool        device_builds_pilots  = device_ls_enabled() && geom.ok;
  // WHY the device did not build them, when it did not (batch S13-P1): a knob is a deliberate arm and
  // a refused geometry is an applicability limit - two different findings that "the device did not
  // run" would merge. Counted once per hop, here, where all three answers exist.
  if (!device_builds_pilots) {
    mmse_refusals::count(!device_ls_enabled() ? mmse_refusal::ls_disabled : mmse_refusal::ls_geometry);
  }

  // ---- S-7f-5w: the arrays the device noise variance reads ---------------------------------------
  // Staged BEFORE the extraction, because the noise reduction rides that same command buffer; K4
  // reads the very same buffers later, and keys its own gate on this call's answer. A hop the device
  // builds for needs no staging: the array is the extraction kernel's own output (S13-P2).
  const unsigned staged_cdm_groups = stage_device_noise_inputs(args, npt, device_builds_pilots);

  // ---- K0-a: the estimator's INPUT stage, on the device --------------------------------
  // The pilots are recomputed HERE, on the device, when the hop qualifies, and every host consumer
  // of them reads them where the device left them (see ls_pilot()): nothing is copied back into
  // pilots_lse_view, which is now only the fallback's buffer. The host pre-stage is what this
  // replaces, so it is SKIPPED for those hops (the base class asks stage_produces_ls_pilots(), which
  // reads the same geometry this gate does through ls_geometry_of()); the CFO is then the device's
  // too (see account_hop_cfo() below). The device path is DEFAULT ON, like the device inversion;
  // OCUDU_CE_CPU_LS=1 forces the host pre-stage (the escape hatch, and the A/B for the tolerance
  // probe), and OCUDU_CE_LS_CHECK=1 needs both sides.
  //
  // The per-hop state of the two device-side consumers of this result lives here: the validity flag
  // the y scatter (glue #2) is gated on, and the descriptors the staging records. Both are reset on
  // EVERY hop, before K0-a decides, so a hop that fails K0-a cannot inherit the previous hop's
  // descriptors - which would make the engine write y from a buffer that no longer holds its pilots.
  // MUST BE READ BEFORE THE RESET BELOW. Written after it (the first version), it read the flag this
  // very statement had just cleared, so it was false on every hop, every hop took the standalone edge
  // form, and the lane fell back to the pre-fusion submission structure: measured on air (leg
  // p56-n78-sigma2fix) cbs/lane 2.00 -> 3.74, V1 1359 -> 1888us. The value wanted here is the one the
  // PREVIOUS call left - "the hop that wrote sigma2_prev_base_ actually produced a device sigma2".
  sigma2_prev_valid_  = device_sigma2_valid;
  device_ls_valid     = false;
  device_sigma2_valid = false;
  // S13-P2: whether THIS hop's EPRE sum was reduced by the extraction's command buffer. Reset with
  // the other per-hop device state, so a hop that fails K0-a cannot hand a later hop's reader a value
  // from an earlier one.
  device_epre_valid   = false;
  // S-7g-20: and the device ratio of the previous hop, for the same reason - it addresses the
  // extraction's own output slot, which this hop has not filled yet.
  device_sigma2_rel   = nullptr;
  nof_device_y_stage  = 0;
  if (device_builds_pilots) {
    const resource_grid_device_view dv         = args.grid.get_device_view();
    const unsigned                  comb       = geom.ncomb;
    const unsigned                  nof_pilots = geom.nof_pilots;
    for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
      for (unsigned i_symb = 0; i_symb != npt; ++i_symb) {
          span<const cf_t> src = args.pilots.get_symbol(args.hop_offset + i_symb, i_layer);
          float*           dst = gpu_ls_ref + (static_cast<std::size_t>(i_symb) * nof_layers + i_layer) * nof_pilots * 2;
          for (unsigned j = 0; j != nof_pilots; ++j) {
            dst[2 * j]     = src[j].real();
            dst[2 * j + 1] = src[j].imag();
          }
        }
      }
      // The symbol start times used to be uploaded here; since batch 5g the kernels derive them from
      // the geometry the stage is built with (see epoch_geometry_of).

      // The raised-cosine coefficients of the FD smoothing: they depend on the hop's geometry only, so
      // the host hands them over (with how many virtual pilots the edges take, including
      // apply_fd_smoothing()'s nof_rb == 1 special case).
      const unsigned stride = configure_interpolator(args.dmrs_patterns.front().re_pattern).stride;
      fd_filter_len         = get_fd_smoothing_filter(span<float>(fd_filter), nof_prb, stride);
      unsigned nof_v_pilots = std::min<unsigned>(MAX_V_PILOTS, fd_filter_len / 2);
      if (nof_prb == 1) {
        nof_v_pilots = nof_pilots;
      }

      // ---- This hop's CFO slot (see kCfoSlots in the header) --------------------------------------
      //
      // Advance the rotation. The invariant the consumers depend on is "every slot holds the most
      // recently written value": the kernel cannot estimate a CFO from fewer than two DM-RS symbols,
      // so a hop with one of them has nothing to write, and the next consumer of its slot must still
      // find the last value that WAS estimated.
      //
      // WHO keeps that invariant is what this decides (OCUDU_CE_CFO_CARRY_HOST):
      //   * the DEVICE (the default): the kernel is handed the previous slot (pilots_stage::cfo_prev)
      //     and writes the carry itself when it has nothing to estimate. The host never touches the
      //     array, so there is no crossing at all;
      //   * the HOST (the A/B arm, and what every leg before this ran): copy the previous slot into
      //     this one before the extraction is submitted. That is a device -> host read and a host ->
      //     device write in one statement, paid on EVERY hop because it has to happen before the
      //     command buffer is even encoded - whether or not the kernel was going to overwrite it.
      cfo_slot_ = (cfo_slot_ + 1) % kCfoSlots;
      const unsigned cfo_prev_slot = (cfo_slot_ + kCfoSlots - 1) % kCfoSlots;
      // S13-P2: the EPRE slot rotates with it, one per hop in flight (the host reads it when the hop
      // completes, see get_device_epre_sum()).
      epre_slot_ = (epre_slot_ + 1) % kEpreSlots;
      if (host_carries_cfo_forward()) {
        // CROSSING: the carry-forward reads the previous slot of a zero-copy mapping and writes
        // another slot of it.
        phy_pipeline_crossings::count_host_read();
        phy_pipeline_crossings::count_host_write_site("ce: cfo slot carried forward (host)", sizeof(float));
        gpu_ls_cfo[cfo_slot_] = gpu_ls_cfo[cfo_prev_slot];
      }
      // The sigma2 block rotates with it, and for the same reason (see kSigma2Blocks). Unlike the CFO
      // it needs no carry-forward: every slot of the block is written unconditionally when the stage
      // runs at all, and when it does not the caller is told (pilots_stage::sigma2_done) and reads
      // neither the host's copy nor the device's.
      // The block this advance leaves behind: the one the PREVIOUS hop's extraction command buffer
      // has written AND completed, so the correlation stage can load A's diagonal from it without an
      // ordering the platform does not provide inside a single command buffer (see the header).
      sigma2_prev_base_           = sigma2_base_;
      sigma2_base_                = (sigma2_base_ + kSigma2Slots) % (kSigma2Blocks * kSigma2Slots);

      metal::mmse_engine::pilots_stage st{};
      // The engine skips the noise-variance stage - leaving the destination untouched - for a geometry
      // outside the kernels' contract, and the build still succeeds: see pilots_stage::sigma2_done.
      bool sigma2_done = false;
      st.sigma2_done   = &sigma2_done;
      st.grid              = dv.base;
      st.grid_bytes        = (static_cast<std::size_t>(dv.nof_ports - 1) * dv.port_stride +
                       static_cast<std::size_t>(dv.nof_symb - 1) * dv.symb_stride +
                       static_cast<std::size_t>(dv.nof_subc - 1) * dv.subc_stride + 1) * sizeof(cbf16_t);
      st.grid_subc_stride  = dv.subc_stride;
      st.grid_symb_stride  = dv.symb_stride;
      st.grid_port_stride  = dv.port_stride;
      st.ref               = gpu_ls_ref;
      st.buf_bytes         = k_ls_floats * sizeof(float);
      st.lse               = gpu_ls_out;
      st.cfo               = &gpu_ls_cfo[cfo_slot_];
      // The kernel carries the previous value forward when it has nothing to estimate; only
      // on the device route, since the host route above has already written this slot.
      st.cfo_prev          = host_carries_cfo_forward() ? nullptr : &gpu_ls_cfo[cfo_prev_slot];
      // S-7f-5w: the noise variance of this hop, computed in this same command buffer when the host
      // is not the one computing it (OCUDU_CE_DEV_SIGMA2=0).
      st.rx_pilots         = gpu_rx_pilots;
      st.rx_bytes          = 2 * static_cast<std::size_t>(MAX_DMRS_SYMBOLS) * (MAX_LAYERS / 2) *
                             MAX_NOF_PILOTS_SYMBOL * sizeof(float);
      st.smoothed          = gpu_ls_smoothed;
      st.sigma2            = device_sigma2_enabled ? (gpu_ls_sigma2 + sigma2_base_) : nullptr;
      // S-7g-20: the divisor of that stage's mean power, i.e. the host's own nof_power_pilots - the
      // kernel turns it into out[3] (the mean) and out[2] (the device's ratio; see
      // mmse_pilots_power). Only meaningful when the sigma2 block runs at all, and 0 is its "neither
      // wanted" value.
      st.nof_power_pilots  = (st.sigma2 != nullptr)
                                 ? static_cast<unsigned>(static_cast<std::size_t>(nof_layers) *
                                                         args.nof_dmrs_symbols * args.nof_symbol_pilots)
                                 : 0;
      // S13-P2: the EPRE sum, reduced by this same command buffer from the received pilots the LSE
      // kernel stores. Only asked for when the base class relied on the device for it - i.e. when it
      // skipped its own extraction - which is the same hop set this stage is building.
      st.epre              = device_builds_pilots ? (gpu_ls_epre + epre_slot_) : nullptr;
      // ---- S13-P2 (phase P2): hand the extraction's command buffer to the weights stage -------------
      //
      // The condition is exactly "nothing on the host reads what this call produces before the weights
      // stage is encoded", and it is a PROMISE, not an optimization: see pilots_stage::hold_for_weights.
      // The three conjuncts:
      //   * device_builds_pilots - the host pre-stage did not run, the received pilots were not extracted
      //     on the host, and ls_geometry_of() (which this shares through stage_produces_ls_pilots()) has
      //     already required a VALID device grid view, so stage_engine_group() stages y from the device
      //     instead of reading ls_pilot() for it;
      //   * !ls_check_enabled() - the tolerance probe reads the device LSE against the host's right after
      //     the call, and the probe also forces the host pre-stage (see stage_produces_ls_pilots());
      //   * !host_reads_device_scalars() - the CFO escape hatch reads the device's slot on the spot.
      //
      // Everything else the host consumes from the extraction (the noise variance, the pilots' power, the
      // EPRE sum, the LSE in the fallback paths) is read at the hop's COMPLETION, by which time the
      // weights have committed the buffer - and on a hop whose weights never come, wait_pending() commits
      // it (see mmse_engine_impl::held_cb). What this buys: two estimator submissions per hop become one
      // (measured on air in phase P2). OCUDU_CE_HOLD_EXTRACTION=0 is the phase's rollback and its A/B arm.
      st.hold_for_weights  = hold_extraction_for_weights() && device_builds_pilots && !ls_check_enabled() &&
                            !host_reads_device_scalars();
      // ONE-SHOT DIAGNOSTIC (dev doc 6.187, remove once the answer is in): WHICH of the four conditions
      // decides whether the hop commits ONE estimator submission or two. The design (ce_lane_order_from_env)
      // says `merged` is one submission per hop; the legs read two (`ce_weights` + `merged_hop`), so one of
      // these four is false and nothing in the report says which.
      // COUNTERS, not a first-N print (dev doc 6.188): the first version printed the first four hops,
      // which all read `hold=1 geom.ok=1` - and that made the mechanism look sound while `ce_weights
      // n=19885` said the weights still committed everywhere. A distribution cannot be read off a prefix.
      if (std::getenv("OCUDU_CE_HOLD_DEBUG") != nullptr) {
        static std::atomic<uint64_t> n_hops{0};
        static std::atomic<uint64_t> n_hold{0};
        static std::atomic<uint64_t> n_geom_bad{0};
        static std::atomic<uint64_t> n_pilots_bad{0};
        n_hops.fetch_add(1, std::memory_order_relaxed);
        if (st.hold_for_weights) {
          n_hold.fetch_add(1, std::memory_order_relaxed);
        } else {
          if (!geom.ok) {
            n_geom_bad.fetch_add(1, std::memory_order_relaxed);
          }
          if (!device_builds_pilots) {
            n_pilots_bad.fetch_add(1, std::memory_order_relaxed);
          }
        }
        if ((n_hops.load(std::memory_order_relaxed) % 4096u) == 0u) {
          std::fprintf(stderr,
                       "[ce_hold_dbg] hops=%llu hold=%llu NOT-hold: geom_bad=%llu pilots_bad=%llu\n",
                       static_cast<unsigned long long>(n_hops.load(std::memory_order_relaxed)),
                       static_cast<unsigned long long>(n_hold.load(std::memory_order_relaxed)),
                       static_cast<unsigned long long>(n_geom_bad.load(std::memory_order_relaxed)),
                       static_cast<unsigned long long>(n_pilots_bad.load(std::memory_order_relaxed)));
        }
      }
      st.fd_filter         = fd_filter.data();
      st.fd_filter_bytes   = sizeof(fd_filter);
      st.fd_filter_len     = fd_filter_len;
      st.nof_v_pilots      = nof_v_pilots;
      st.nof_cdm           = staged_cdm_groups;
      st.beta              = args.beta_scaling;
      st.inv_beta          = 1.0F / args.beta_scaling;
      st.compensate_cfo    = args.compensate_cfo_flag;
      st.nof_dmrs_symb     = npt;
      st.nof_layers        = nof_layers;
      st.nof_pilots        = nof_pilots;
      st.ncomb             = comb;
      st.nof_prb           = nof_prb;
      st.first_prb         = hop_rb_mask.find_lowest();
      st.port              = args.port;
      for (unsigned k = 0; k != npt; ++k) {
        st.dmrs_symb[k] = dmrs_sym[k];
      }
      // Batch 5g: the CFO kernels derive the hop's symbol start epochs from this geometry instead of
      // reading the array the host used to upload (this call also runs the bit-for-bit check against
      // that array, once per distinct geometry).
      const epoch_geometry epochs_geom = epoch_geometry_of(args);
      st.numerology                    = epochs_geom.numerology;
      st.cp_extended                   = epochs_geom.cp_extended;
      // ... except the CFO estimator, which takes the SPAN of its two DM-RS symbols as a parameter:
      // its answer is a phase read out of a long accumulation, and computing the epochs inside that
      // kernel recompiled the accumulation and moved the published CFO by 1 ulp. The span is the
      // difference of two entries of the host array this port has held all along (no restatement), and
      // it is only used when the hop has two DM-RS symbols at all - the same condition the kernel's
      // carry branch tests.
      st.epoch_span = 0.0F;
      if ((npt >= 2) && (dmrs_sym[1] < args.symbol_start_epochs.size())) {
        st.epoch_span = args.symbol_start_epochs[dmrs_sym[1]] - args.symbol_start_epochs[dmrs_sym[0]];
      }
      {
        unsigned n = 0;
        const auto& re_pattern = args.dmrs_patterns.front().re_pattern;
        for (unsigned pos = 0; (pos != NOF_SUBCARRIERS_PER_RB) && (n != comb); ++pos) {
          if (re_pattern.test(pos)) {
            st.pilot_re[n++] = pos;
          }
        }
      }

      const bool ls_ok = engine->build_pilots_lse(st);
      if (!ls_ok) {
        mmse_refusals::count(mmse_refusal::ls_build);
      }
      if (ls_ok) {
        // K0-a produced THIS hop's pilots: from here on the device may also write the engine's
        // pilot vectors out of them (glue #2, see record_device_y_stage()).
        device_ls_valid = true;
        // The CFO that goes with those pilots comes from the device too: the host pre-stage that
        // estimated it did not run for this hop. It is the rotation the statistics have to use with
        // the device's filtered pilots (see account_hop_cfo()), what the caller reports, and - as
        // args.cfo_hop - what the noise reformat below compensates when it reduces the variance the
        // equalizer reads. The kernel reproduces the host's estimate bit for bit (measured: both are
        // the same float on every capture tried), but the host value is not available here.
        // CROSSING: the device produced this scalar in the extraction's command buffer; taking it
        // back to the host is one of the legs the fused lane is supposed to remove. The A/B
        // (OCUDU_CE_HOST_SCALARS=0) reports it as "not measured" instead of reading it, which is what
        // the mode's own accounting would do - see host_reads_device_scalars().
        if (host_reads_device_scalars()) {
          phy_pipeline_crossings::count_host_read_site("ce: cfo scalar (host read)", sizeof(float));
          args.cfo_hop = std::optional<float>(gpu_ls_cfo[cfo_slot_]);
        } else {
          args.cfo_hop = std::nullopt;
        }
        account_hop_cfo(args.cfo_hop);
        // S-7f-5w: and it computed this hop's noise variance, in the command buffer that just
        // completed - so the scalar is valid now, with no extra synchronisation. NOT "sigma2 != nullptr":
        // that pointer stays non-null when the engine skipped the stage, and the buffer then holds the
        // previous hop's value (or nothing). The engine reports it through sigma2_done.
        device_sigma2_valid = (st.sigma2 != nullptr) && sigma2_done;
        // WHY there is no device noise variance for this hop (batch S13-P1): the knob, or a geometry
        // the engine refused (it logs the geometry once - this counts it on every hop).
        if (!device_sigma2_valid) {
          mmse_refusals::count(!device_sigma2_enabled ? mmse_refusal::sigma2_disabled
                                                      : mmse_refusal::sigma2_geometry);
        }
        // S13-P2: and the EPRE sum, when this hop asked for it and the engine encoded the kernel (a
        // build that could not encode it returns false, so reaching here means it did).
        device_epre_valid   = (st.epre != nullptr);
        // Tolerance probe (OCUDU_CE_LS_CHECK=1): the device LSE against the host's, BEFORE the
        // overwrite. It is what makes stage_produces_ls_pilots() keep the host pre-stage when it is
        // on. Tolerance, not bit-exactness: the pilots enter h = W . y linearly, so a relative error
        // carries no amplification factor (see ocudu_mmse_pilots.metal).
        if (ls_check_enabled()) {
          double   max_rel = 0.0;
          unsigned nof_bad = 0;
          for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
            for (unsigned i_symb = 0; i_symb != npt; ++i_symb) {
              span<const cf_t> ref_lse = args.pilots_lse_view.get_symbol(i_symb, i_layer);
              const float*     d = gpu_ls_out + (static_cast<std::size_t>(i_symb) * nof_layers + i_layer) * nof_pilots * 2;
              for (unsigned j = 0; j != nof_pilots; ++j) {
                const double dr = static_cast<double>(d[2 * j]) - ref_lse[j].real();
                const double di = static_cast<double>(d[2 * j + 1]) - ref_lse[j].imag();
                const double mag = static_cast<double>(std::abs(ref_lse[j]));
                const double rel = (mag > 1e-12) ? std::sqrt(dr * dr + di * di) / mag : std::sqrt(dr * dr + di * di);
                if (rel > 1e-5) {
                  ++nof_bad;
                }
                max_rel = std::max(max_rel, rel);
              }
            }
          }
          std::fprintf(stderr,
                       "[ls_check] L=%u symb=%u pilots=%u layers=%u max_rel=%.3e bad(>1e-5)=%u cfo=%g host_cfo=%g\n",
                       nof_pilots,
                       npt,
                       nof_pilots,
                       nof_layers,
                       max_rel,
                       nof_bad,
                       static_cast<double>(gpu_ls_cfo[cfo_slot_]),
                       args.cfo_hop.has_value() ? static_cast<double>(*args.cfo_hop) : 0.0);
          // Per-symbol/per-pilot detail: a small relative error on EVERY pilot is the signature of a
          // neighbouring-subcarrier read (adjacent channel values are similar), while a rotation-like
          // error points at the CFO phasors. Printed for the first few pilots of each symbol.
          for (unsigned i_symb = 0; i_symb != npt; ++i_symb) {
            span<const cf_t> ref_lse = args.pilots_lse_view.get_symbol(i_symb, 0);
            const float*     d = gpu_ls_out + static_cast<std::size_t>(i_symb) * nof_layers * nof_pilots * 2;
            std::fprintf(stderr,
                         "[ls_sym] symb=%u slot_sym=%u ep=%.6g dev[0]=(%.6g,%.6g) host[0]=(%.6g,%.6g) dev[1]=(%.6g,%.6g) "
                         "host[1]=(%.6g,%.6g)\n",
                         i_symb,
                         dmrs_sym[i_symb],
                         static_cast<double>(args.symbol_start_epochs[dmrs_sym[i_symb]]),
                         static_cast<double>(d[0]),
                         static_cast<double>(d[1]),
                         static_cast<double>(ref_lse[0].real()),
                         static_cast<double>(ref_lse[0].imag()),
                         static_cast<double>(d[2]),
                         static_cast<double>(d[3]),
                         static_cast<double>(ref_lse[1].real()),
                         static_cast<double>(ref_lse[1].imag()));
          }
        }

        // The device result is NOT copied back: the host consumers read it where the device left it
        // (see ls_pilot()). What used to be here was a full copy of the hop into pilots_lse_view
        // plus an in-place 1/beta scaling of it, for readers that each need the domain they need.
      } else {
        // Cold path: this hop qualified for the device build, so the base class SKIPPED the host
        // pre-stage (stage_produces_ls_pilots()) and the least-squares pilots and the CFO have to
        // come from the host now - exactly as if the hop had not qualified. It cannot run every
        // hop: the answer above must not depend on this call's outcome.
        //
        // S13-P2: the same answer also stopped the base class from extracting the received pilots,
        // which the host pre-stage reads. They are extracted HERE, after the fact, from the same grid
        // - the fallback the promise was allowed to have, and the read is reported as the crossing it
        // is (see extract_hop_rx_pilots()).
        logger.warning("[mmse_ce] device LSE build failed: running the host pre-stage for this hop");
        if (!host_hop_pilots_ready()) {
          (void)extract_hop_rx_pilots(args.grid, args.port, args.hop);
        }
        std::optional<float> host_cfo = run_ls_pre_stage(args);
        account_hop_cfo(host_cfo);
        args.cfo_hop = host_cfo;
      }
  }

  // Per-phase timing (compile-time debug aid, ENABLE_CE_TIME=ON defines OCUDU_CE_TIME):
  // sigma2 / corr-build / GPU / CPU-blocks / finish, printed through the [mmse_time]
  // debug line. The measurements below are recorded unconditionally; only the reporting block at
  // the end of this function is compiled out when the probe is disabled.
#if defined(OCUDU_CE_TIME)
  using steady_clock = std::chrono::steady_clock;
  const auto t_begin = steady_clock::now();
#endif

  // Mean power of the received DM-RS pilots, in the RECEIVED domain: the classical noise estimator
  // returns the residual in that domain, so this is the reference that turns sigma2 into the
  // noise-to-signal ratio the unit-normalized correlation model needs. It is a reduction over the
  // device's own pilots when the device built them (no copy, see ls_pilot()).
  const size_t nof_power_pilots =
      static_cast<size_t>(nof_layers) * args.nof_dmrs_symbols * args.nof_symbol_pilots;
  float pilots_power = 0.0F;
  if (device_sigma2_valid && device_sigma2_enabled && (nof_power_pilots != 0)) {
    // The device reduced the pilots it extracted (mmse_pilots_power rides the sigma2 block), so the
    // host turns the sum into the mean instead of reading every pilot back: the loop below is the
    // fallback for the routes without a device reduction (no device LSE, OCUDU_CE_DEV_SIGMA2=0, or a
    // metallib without the kernel), and the tolerance probe's reference.
    if (host_reads_device_scalars()) {
      phy_pipeline_crossings::count_host_read_site("ce: pilots power scalar (host read)",
                                                   sizeof(float)); // CROSSING: device-produced.
      pilots_power = gpu_ls_sigma2[sigma2_base_ + kPowerSum] / static_cast<float>(nof_power_pilots);
    }
  }
  if (!(device_sigma2_valid && device_sigma2_enabled) || (std::getenv("OCUDU_CE_PP_CHECK") != nullptr)) {
    float host_pilots_power = 0.0F;
    for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
      for (unsigned i_symbol = 0; i_symbol != args.nof_dmrs_symbols; ++i_symbol) {
        for (unsigned j = 0; j != args.nof_symbol_pilots; ++j) {
          host_pilots_power += std::norm(ls_pilot(args, i_symbol, i_layer, j, /*scaled=*/false));
        }
      }
    }
    host_pilots_power =
        (nof_power_pilots == 0) ? 0.0F : host_pilots_power / static_cast<float>(nof_power_pilots);
    if (std::getenv("OCUDU_CE_PP_CHECK") != nullptr) {
      // Tolerance probe (like OCUDU_CE_SIGMA2_CHECK): the two reductions differ only in their
      // summation order, so the difference is expected in the last bits, not in kind.
      const double rel = (host_pilots_power != 0.0F)
                             ? (static_cast<double>(pilots_power) - host_pilots_power) / host_pilots_power
                             : 0.0;
      std::fprintf(stderr,
                   "[pp_check] dev=%.9e host=%.9e rel=%.3e device=%d\n",
                   static_cast<double>(pilots_power),
                   static_cast<double>(host_pilots_power),
                   rel,
                   (device_sigma2_valid && device_sigma2_enabled) ? 1 : 0);
    }
    pilots_power = host_pilots_power;
  }

  // The DATA domain is what the estimator publishes (and what the equalizer and the demapper
  // expect): the classical FD stage scales the least-squares pilots by 1 / beta, and so does the
  // device's own y scatter (see pilots_stage::inv_beta). Skipping the scaling made every channel
  // estimate 1 / beta too small whenever the PUSCH processor sets a scaling other than one - which
  // it always does in a real cell (0.708 for two CDM groups without data, the configuration this
  // cell runs) and never does in a lab test that leaves the CDM group count at one.
  //
  // It is applied by the consumers, per element, through ls_pilot(..., /*scaled=*/true): the hop is
  // no longer scaled in place here, because after S-7f-5z the device's own pilots are the source
  // and the host buffer is only the fallback's.

  // Classical noise variance: computed by the DEVICE inside the extraction's command buffer when
  // that path ran (S-7f-5w), by the host otherwise (OCUDU_CE_DEV_SIGMA2=0, no device LSE, or a
  // metallib without the kernels - in which case this is also the CPU-block fallback's value).
  // A/B (OCUDU_CE_HOST_SCALARS=0): a fixed zero, NOT an uninitialised read - the run has to stay
  // deterministic or the dump comparison stops meaning anything.
  // S13-P2: the host's own estimate_sigma2() reads the received pilots, and a hop whose pilots the
  // DEVICE built has none in host memory when the device reduction did not run (the cold path below
  // covers the failed build; this covers OCUDU_CE_DEV_SIGMA2=0). Extract them after the fact, from the
  // same grid - the fallback, reported as the host read it is.
  if (!(device_sigma2_valid && device_sigma2_enabled) && !host_hop_pilots_ready()) {
    (void)extract_hop_rx_pilots(args.grid, args.port, args.hop);
  }
  const bool take_device_sigma2 = device_sigma2_valid && device_sigma2_enabled && host_reads_device_scalars();
  if (take_device_sigma2) {
    phy_pipeline_crossings::count_host_read_site("ce: sigma2 scalar (host read)",
                                                 sizeof(float)); // CROSSING: device-produced.
  }
  float sigma2 = take_device_sigma2 ? gpu_ls_sigma2[sigma2_base_ + kSigma2]
                 : (device_sigma2_valid && device_sigma2_enabled) ? 0.0F
                                                                  : estimate_sigma2(args);
  if (std::getenv("OCUDU_CE_SIGMA2_CHECK") != nullptr) {
    // Tolerance probe: sigma2 enters A's diagonal with a weight of ~1e-3, so the two are expected to
    // differ in the last bits, not in kind (see ocudu_mmse_pilots.metal).
    const float host_sigma2 = estimate_sigma2(args);
    const double rel        = (host_sigma2 != 0.0F) ? (static_cast<double>(sigma2) - host_sigma2) / host_sigma2 : 0.0;
    std::fprintf(stderr,
                 "[sigma2_check] dev=%g host=%g rel=%.3e device=%d\n",
                 static_cast<double>(sigma2),
                 static_cast<double>(host_sigma2),
                 rel,
                 device_sigma2_valid ? 1 : 0);
  }
  // A1 (dev doc 6.171): the noise loading the matrices are built with, sampled where every route passes.
  // It used to hang off correlation_stage(), which is NOT on every route - measured on leg p144, where that
  // function never ran and the spread report therefore never printed at all. A reading that only exists on
  // some routes is not a reading.
  note_sigma2(sigma2 / std::max(pilots_power, 1e-30F));
  float sigma2_rel_perturbed = sigma2 / std::max(pilots_power, 1e-30F);
  // TEMPORARY EXPERIMENT: does a relative change of the size a device-side reduction would introduce
  // (tree summation instead of the host's sequential one, ~1e-7 in float) reach the published dumps?
  if (const char* pert = std::getenv("OCUDU_CE_PP_PERTURB"); pert != nullptr) {
    sigma2_rel_perturbed *= (1.0F + static_cast<float>(std::strtod(pert, nullptr)));
  }
  const float sigma2_rel = sigma2_rel_perturbed;
  // S-7g-20 (K0-a fusion), first half: the ratio above is the HOST's, and it stays the host's by
  // default. The device computes its own in the extraction's command buffer (mmse_pilots_power's
  // out[2]) and that value is NOT bit-identical - the Apple GPU's float divide is not correctly
  // rounded (28.4% of 2^20 measured pairs differ, both directions), and A's diagonal loading is
  // amplified by cond_2(A) ~ 2e4, so the device quotient flips LLR decisions on every capture of the
  // corpus. See k0a_ratio_from_device_enabled() for the measurement and wip/ab_tol.sh for the gate
  // that refuses it. OCUDU_CE_K0A_RATIO_DEV=1 selects the device route anyway: it is what produced
  // those numbers and what an A/B would use, never a default.
  //
  // Set BEFORE the correlation stage is built and reset on every hop: the pointer addresses the
  // per-hop slot the extraction's command buffer fills, and a hop the extraction skipped must not
  // load A with the previous hop's noise. device_sigma2_valid is exactly "this hop's extraction ran
  // and its sigma2 block completed".
  //
  // OCUDU_CE_PP_PERTURB forces the host route: it perturbs the host's ratio for a sensitivity probe,
  // and a perturbed value exists nowhere on the device.
  const bool sigma2_from_device = device_sigma2_valid && device_sigma2_enabled &&
                                  (nof_power_pilots != 0) && k0a_ratio_from_device_enabled() &&
                                  (std::getenv("OCUDU_CE_PP_PERTURB") == nullptr);
  // The BASE, not the element: the kernel indexes it with corr_stage::sigma2_slot.
  // The base of THIS hop's block, not of the whole buffer: the kernel indexes it with
  // corr_stage::sigma2_slot, which is an offset within one block.
  // The PREVIOUS hop's block when it exists: this hop's is written by the extraction kernel in the
  // SAME command buffer on the fused route, and a barrier between two dispatches of one encoder does
  // not deliver that write on this platform (commit 5.9.89). The first hop of the process has no
  // previous block and runs the standalone edge form instead, so its own block is ordered by a command
  // buffer boundary - which is what the fallback below relies on.
  device_sigma2_rel = sigma2_from_device
                          ? (gpu_ls_sigma2 + (sigma2_prev_valid_ ? sigma2_prev_base_ : sigma2_base_))
                          : nullptr;
  // OCUDU_CE_K0A_RATIO_CHECK=1: the two quotients, in bits, with every operand they were computed
  // from - the device's slot against the host's own two operations on the same two scalars. It is
  // what turned "same expression, same operands, so the same float" into the refutation above, and it
  // is the only way to see the device value at all (no host consumer reads it on the device route).
  if (device_sigma2_valid && device_sigma2_enabled && (nof_power_pilots != 0) &&
      (std::getenv("OCUDU_CE_K0A_RATIO_CHECK") != nullptr)) {
    static std::atomic<uint32_t> ratio_checked{0};
    static std::atomic<uint32_t> ratio_mismatch{0};
    const float                  dev = gpu_ls_sigma2[sigma2_base_ + kRatioSlot];
    const uint32_t               n   = ratio_checked.fetch_add(1, std::memory_order_relaxed) + 1U;
    if (dev != sigma2_rel) {
      ratio_mismatch.fetch_add(1, std::memory_order_relaxed);
    }
    // The first hop and then one line per 1000, so a short replay is not silent. Every operand is
    // printed: the HOST's final pilots_power and the two scalars it derives the ratio from, next to
    // the device's own mean and ratio - so a mismatch is attributed to an operand or to the quotient,
    // never guessed at. (A probe that recomputed the host's expression from out[1] instead of reading
    // pilots_power got this wrong once: OCUDU_CE_PP_CHECK above makes them differ on purpose.)
    if ((n == 1U) || ((n % 1000U) == 0U)) {
      const float host_ratio = sigma2 / std::max(pilots_power, 1e-30F);
      const auto  bits       = [](float v) {
        uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        return u;
      };
      std::fprintf(stderr,
                   "[k0a_ratio] hops=%u mismatch=%u npow=%zu | sum %08x | power host %08x | mean dev "
                   "%08x | sigma2 %08x | ratio host %08x dev %08x (%s)\n",
                   n,
                   ratio_mismatch.load(std::memory_order_relaxed),
                   nof_power_pilots,
                   bits(gpu_ls_sigma2[sigma2_base_ + kPowerSum]),
                   bits(pilots_power),
                   bits(gpu_ls_sigma2[sigma2_base_ + kPowerMean]),
                   bits(gpu_ls_sigma2[sigma2_base_ + kSigma2]),
                   bits(host_ratio),
                   bits(dev),
                   (host_ratio == dev) ? "same" : "DIFF");
    }
  }
  // Rate-limited diagnostic (OCUDU_CE_DEBUG=1): an absolute sigma2 makes the MMSE weights - and
  // with them the channel estimates and the equalizer's noise variance that scales the soft bits -
  // follow the input level instead of the SNR. One line every 1000 hops.
  if (std::getenv("OCUDU_CE_DEBUG") != nullptr) {
    static std::atomic<uint32_t> debug_counter{0};
    if ((debug_counter.fetch_add(1, std::memory_order_relaxed) % 1000U) == 0U) {
      std::fprintf(stderr, "[ce_debug] pilots_power=%.6e sigma2=%.6e sigma2_rel=%.6e\n",
                   static_cast<double>(pilots_power),
                   static_cast<double>(sigma2),
                   static_cast<double>(sigma2_rel));
    }
  }
#if defined(OCUDU_CE_TIME)
  const auto t_sigma2 = steady_clock::now();
#endif

  // Estimated full grid and classical frequency-response buffers.
  grid_est.resize(nof_layers * MAX_NSYMB_PER_SLOT, nof_prb * NOF_SUBCARRIERS_PER_RB);
  args.freq_response.resize(
      {.nof_subc = static_cast<unsigned>(nof_prb * NOF_SUBCARRIERS_PER_RB),
       .nof_symbols = args.nof_dmrs_symbols,
       .nof_slices = nof_layers});

  const unsigned n_std_blocks = nof_prb / block_prb;
  const unsigned rem_prb      = nof_prb - n_std_blocks * block_prb;

  // ---- WHO builds the weight matrices of the standard blocks (S-7f-5v) ---------------------------
  // These flags are computed HERE, before the host build they control, because the answer decides
  // whether that build happens at all. They used to be derived after it, which is why the host kept
  // building the standard block's A / R_hp (measured on air: 11.0 us of the 35.3 us per hop) on
  // routes where the DEVICE builds those very slots and the host never reads its own arrays:
  //   - the non-merged batch (a hop without a remainder, or the split form): run_engine_blocks()
  //     hands the slots to the device build and skips its own staging when the strides match;
  //   - the MERGED batch (the default on air, 74% of the hops in the S-7f-5u leg): the device builds
  //     the standard group as a PREFIX of the engine's own command buffer while the host stages only
  //     the edge group. That is new here - see the corr_stage::nof_systems note for why the earlier
  //     attempt at it corrupted the edge block's slots.
  // The host's arrays stay the fallback: they are what stage_engine_group() copies from whenever the
  // slots are NOT device-filled, and the CPU block path rebuilds its own.
  const unsigned comb_std      = args.dmrs_patterns.front().re_pattern.count();
  const unsigned L_std_geom    = npt * block_prb * comb_std;
  const unsigned nout_std_geom = block_prb * NOF_SUBCARRIERS_PER_RB * MAX_NSYMB_PER_SLOT;
  const bool     matrix_on     = engine_ready && use_matrix_engine && matrix_ready;
  const bool     defer         = !matrix_on;
  // Largest tail block order (L = pilots per block) the CPU reference path is known to be fast for
  // (a 36x36 Gauss-Jordan is ~23k FLOPs). Only consulted by the OCUDU_CE_TAIL_CPU A/B knob.
  static constexpr unsigned MAX_CPU_TAIL_ORDER = 36;
  const unsigned            tail_L_est         = rem_prb * 6U * npt;
  const bool                tail_on_cpu        = (rem_prb != 0) && (tail_L_est <= MAX_CPU_TAIL_ORDER) &&
                                 (std::getenv("OCUDU_CE_TAIL_CPU") != nullptr);
  const bool merge_tail = (rem_prb != 0) && (n_std_blocks != 0) && !matrix_on && !tail_on_cpu &&
                          (2 * nof_layers <= MAX_LAYERS) && (std::getenv("OCUDU_CE_SPLIT_TAIL") == nullptr);
  // (device_corr_enabled() is a file-scope helper: the refusal counter in run_engine_blocks() asks
  // the same question, and two copies of a knob could drift.)
  // The device fills the standard group's slots on the non-merged routes through run_engine_blocks()
  // (prefix when the device also inverts, standalone build otherwise). Unchanged.
  const bool std_slots_filled = device_corr_enabled() && !merge_tail && (n_std_blocks != 0);
  // ... and on the merged route, which needs the device to invert for the same reason every prefix
  // does: with a host inversion the host has to READ the device's A before K1, so the build cannot
  // ride the engine's command buffer.
  const bool gpu_invert_std = !matrix_on && device_inverts(L_std_geom);
  const bool dev_corr_std_merged = device_corr_enabled() && merge_tail && gpu_invert_std;
  // Whether the host still builds the standard matrices: only when it also stages them. The matrix
  // flavor always does (its slots are ceil8-padded, so the device's packed block is not the whole
  // slot), and any route without the device build does.
  const bool host_builds_std = !((std_slots_filled && !matrix_on) || dev_corr_std_merged);

  // Assemble the statistics input (v1: the same statistics for every layer; per-layer
  // statistics arrive with the v2 estimation-backed provider).
  channel_statistics_input stats_in{};
  stats_in.sigma2            = sigma2_rel;
  stats_in.nof_symbol_pilots = args.nof_symbol_pilots;
  stats_in.nof_dmrs_symbols  = args.nof_dmrs_symbols;
  stats_in.scs               = args.scs;
  stats_in.dmrs_symbol_0     = npt > 0 ? dmrs_sym[0] : 0;
  stats_in.dmrs_symbol_1     = npt > 1 ? dmrs_sym[1] : 0;
  span<cf_t> pilots_span(stats_pilots.data(), args.nof_dmrs_symbols * args.nof_symbol_pilots);
  // Only for a provider that reads them: the v1 fixed-constants estimator takes the noise variance
  // and nothing else (see channel_statistics_estimator::consumes_pilots()), and these pilots are the
  // device's, so filling them is a per-hop readback that nobody would look at. Measured on air
  // before this guard: layer 0 of every DM-RS symbol copied, for a reader that ignores it.
  if (!stats_estimator->consumes_pilots()) {
    stats_in.pilots_lse = {}; // explicitly "not provided", not "provided and empty"
  } else {
    for (unsigned i_symbol = 0; i_symbol != args.nof_dmrs_symbols; ++i_symbol) {
      // Layer 0 only, in the DATA domain: the correlation model is built from the pilot estimates the
      // estimator publishes, and this is where they were copied from when the device result was
      // published into pilots_lse_view (see ls_pilot()).
      span<cf_t> dst = pilots_span.subspan(i_symbol * args.nof_symbol_pilots, args.nof_symbol_pilots);
      for (unsigned j = 0; j != dst.size(); ++j) {
        dst[j] = ls_pilot(args, i_symbol, 0, j, /*scaled=*/true);
      }
    }
    stats_in.pilots_lse = pilots_span;
  }
  // \note \c stats_in.sigma2 carries the noise-to-pilot-power ratio, not an absolute power: see
  // build_correlation_matrices().
  const channel_statistics stats = stats_estimator->estimate(stats_in);

  // Weight matrices of the standard blocks (shared by all layers in v1). They are built ON THE
  // DEVICE when the routes above say so - the product is analytic, so the host only hands the
  // geometry over and the slots are filled where the inversion and the weights read them (K0-d).
  // Only when the host is the one that will stage these slots does it also build them.
  unsigned                                      L_std    = 0;
  unsigned                                      nout_std = 0;
  std::optional<metal::mmse_engine::corr_stage> std_corr_prefix;
  if (n_std_blocks != 0) {
    if (host_builds_std) {
      build_correlation_matrices(stats,
                                 args.dmrs_patterns.front().re_pattern,
                                 block_prb,
                                 span<const unsigned>(dmrs_sym.begin(), npt),
                                 scs_khz,
                                 span<float>(w_r_pp.data(), MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS),
                                 span<float>(w_r_hp.data(), MAX_BLOCK_OUT * MAX_BLOCK_PILOTS),
                                 nout_std,
                                 L_std);
    } else if (dev_corr_std_merged) {
      // Merged batch: the device builds the standard group as a prefix of the engine's own command
      // buffer (encoded by engine_run() below), and its geometry comes back from the same helper the
      // non-merged device build uses. The two derivations must agree - the host's arithmetic above
      // against correlation_stage()'s - and an assert is enough here because the k0d gate compares
      // the device-built matrices against the host-built ones byte for byte on every capture.
      unsigned nout_c = 0;
      unsigned L_c    = 0;
      std_corr_prefix = correlation_stage(stats,
                                          args.dmrs_patterns.front().re_pattern,
                                          block_prb,
                                          span<const unsigned>(dmrs_sym.begin(), npt),
                                          scs_khz,
                                          0,
                                          nout_c,
                                          L_c,
                                          L_std_geom,
                                          nout_std_geom);
      // Only THIS group's systems: the edge block occupies the systems after it, in the same slots
      // but as a different geometry (corr_stage::nof_systems).
      std_corr_prefix->nof_systems = nof_layers;
      ocudu_assert((L_c == L_std_geom) && (nout_c == nout_std_geom),
                   "The block geometry must not depend on who derives it.");
      // The build rides the engine's command buffer, so its slot comparison is DEFERRED to the hop's
      // completion (see pending_corr_check): doing it here would read memory the GPU has not written.
      if (corr_check_enabled()) {
        pending_corr_check check;
        check.which       = "standard";
        check.stats       = stats;
        check.re_pattern  = args.dmrs_patterns.front().re_pattern;
        check.b_prb       = block_prb;
        check.scs_khz     = scs_khz;
        check.nout        = nout_c;
        check.l           = L_c;
        check.sys_offset  = 0;
        check.nof_systems = nof_layers;
        check.a_stride    = L_std_geom;
        check.r_stride    = nout_std_geom;
        check.nof_blocks  = n_std_blocks;
        // The MERGED standard group is built by the device and inverted by the device (this branch is
        // only reached when gpu_invert_std), so the slot holds A^-1 and the host's rebuild has to be
        // inverted before the comparison. Leaving this false made every merged hop report "every
        // element differs", which is how a whole route looked corrupted when it was the probe that was
        // comparing two different matrices (measured: 1872 of 2806 hops "differing" in a clean run).
        check.device_inverted = true;
        for (unsigned sym : dmrs_sym) {
          check.dmrs_slots.push_back(sym);
        }
        pending_corr_checks_.push_back(check);
      }
      // The same build in a command buffer of its OWN, ordered by
      // the shared back-end fence instead of riding this one (see corr_fenced_enabled()). The
      // MERGED batch is where the air interface spends 74% of its hops, so a fix that only covered the
      // non-merged route would leave the landmine - and would leave an air leg measuring almost
      // nothing: it would understate both the benefit and the price. The pending_corr_check above stays
      // valid either way (it compares the slots at the hop's completion, whoever wrote them).
      if (corr_fenced_enabled() && (engine != nullptr)) {
        engine->queue_correlation_fenced(std_corr_prefix.value());
      }
      L_std    = L_c;
      nout_std = nout_c;
    } else {
      // Non-merged device build: run_engine_blocks() owns it, the host only needs the geometry.
      L_std    = L_std_geom;
      nout_std = nout_std_geom;
    }
  }
  // Whether the standard blocks' slots are filled by the device. It is decided after
  // merge_tail: a merged batch carries the TAIL block as an extra system whose geometry differs, and
  // the device build only knows the standard one (see below).
#if defined(OCUDU_CE_TIME)
  const auto t_corr_std = steady_clock::now();
#endif
#if defined(OCUDU_CE_TIME)
  // Time spent copying the precomputed coefficient matrices and pilot vectors into the engine slots: this is what a
  // device-side build of the correlation matrices (the K0-d step of the fused-lane work) removes.
  double stage_us_local  = 0.0;
  double submit_us_local = 0.0;
  double unpack_us_local = 0.0;
#endif

  // ---- Engine (GPU) stage ---------------------------------------------------------------
  // metal_nn_mmse: when the flavor is enabled and the simdgroup 8x8 pipelines are compiled,
  // the matrix kernels ALWAYS process the hop; metal_mmse: the legacy kernels do. Both engines
  // now cover EVERY block of the hop - the standard block_prb-wide batch plus the tail/edge
  // block (a whole hop narrower than block_prb runs as its own single-block batch) - so with
  // the engine ready there is no CPU fallback per hop. Matrix dims that are not multiples of 8
  // are zero-padded to ceil8 in the staging buffers (Lp/Np row strides); the kernels truncate
  // the outputs back to the real geometry. nn=0 therefore only means the matrix engine itself
  // is unavailable (stale metallib): the legacy kernels (metal_mmse) or the CPU loop
  // then take over.
  // S-5c: the tail block no longer costs a second engine call - it is merged into the standard
  // batch as an extra padded system (see merge_tail above), so a hop is one command buffer.
  // \note matrix_on / defer / tail_on_cpu / merge_tail / device_corr_enabled() / std_slots_filled are
  //       computed further up: the standard block's host build is skipped when the device fills
  //       those slots, so those decisions have to exist before the build (S-7f-5v).
  nof_pending_unpacks = 0;
  stage_pending       = false;
  bool     hop_gpu = false; // engine processed this hop (any block)
  bool     hop_nn  = false; // the simdgroup 8x8 (matrix) kernels were the ones used
  unsigned hop_pad = 0;     // ceil8(L) - L of the last matrix batch (A/B pad overhead)
  // Written on the data path, read only by the timing report below (hence maybe_unused).
  [[maybe_unused]] unsigned tail_L = 0; // block L of the tail batch (log aid for std-less hops)
  bool       std_blocks_ok = true; // standard-block engine batch succeeded (CPU fallback otherwise)
  bool       tail_ok       = true; // tail/edge-block engine batch succeeded
  if (engine_ready) {
    // Merged batch (S-5c): the standard blocks AND the tail block in ONE engine call, i.e. one
    // command buffer and one wait per hop instead of two. The tail rides as an extra SYSTEM of the
    // batch, not as an extra block: the engine takes one A / R_hp per system and one block count
    // per batch, so the tail's narrower geometry is padded to the standard one - A becomes
    // blockdiag(A_e, I) and R_hp becomes [R_hp_e | 0] - which leaves W = [R_hp_e . A_e^-1 | 0] and
    // h = W . y the very same computation on the tail's own entries (the pad columns of W are
    // exactly zero). It therefore estimates what the split path estimates, at the cost of a few us
    // of extra GPU work (each tail system carries n_std_blocks block slots, of which one is real)
    // against the ~100 us of host round trip it removes.
    //
    // The device build fills the slots of ONE geometry, and a merged batch holds TWO (the standard
    // blocks in the layer systems and the tail block in the extra ones), so it is a PREFIX that
    // covers the standard systems only (corr_stage::nof_systems) - the edge group keeps the host
    // build and staging. See dev_corr_std_merged above.
    //
    // device_corr_enabled() is ON by default since the equivalence defect was found and fixed: the
    // host batch stages A^-1 itself, so K1 must NOT run on it, and run_engine_blocks() keys that
    // decision on this stage's presence instead of on the order (see the gpu_invert note there).
    // OCUDU_CE_CORR_DEV=0 keeps the host build for A/B.
    // The matrices are built by the DEVICE and then inverted by the HOST in the slots they were
    // written to, so no order limit applies here: the correlation kernels
    // take whatever geometry the estimator hands them, and the host Gauss-Jordan has no limit either,
    // which is what lets the OTA geometry (order 72) use this path.
    //
    // S-7f-5v: the MERGED batch is covered now, but by a DIFFERENT mechanism - the device builds the
    // standard group as a prefix of the engine's own command buffer (dev_corr_std_merged, decided
    // above the host build) and the edge group keeps the host build. The two-geometry problem that
    // defeated the first attempt is handled by corr_stage::nof_systems: the prefix covers the
    // standard systems only, so it cannot write the edge block's slots. std_slots_filled therefore
    // still means "the non-merged batch's slots are the device's", exactly as before.
    // K3 (S-6a): the equalizer's per-symbol estimates, built on the GPU inside the engine call. The
    // destination can only be filled by a call that covers the WHOLE allocation with the legacy
    // kernels - the merged batch, or a hop whose single batch is everything - otherwise the blocks
    // the call did not compute would keep stale entries. The masks are the demodulator's data-RE
    // layout, so a consumer must check the RE count before using them.
    gpu_ce_ready          = false;
    unsigned nof_re_total = 0;
    if (device_ce_enabled && (nof_prb != 0) && !matrix_on) {
      nof_re_total = stage_re_masks(args, nof_prb, hop_rb_mask.find_lowest());
    }
    // WHY the equalizer does not read this hop's estimates from the device (batch S13-P1): the knob,
    // or a hop the legacy kernels do not cover (no allocation, the matrix flavor, or an RE layout the
    // demodulator's masks cannot describe). Per hop.
    if (nof_re_total == 0) {
      mmse_refusals::count(!device_ce_enabled ? mmse_refusal::k3_disabled : mmse_refusal::k3_geometry);
    }
    // The DC subcarrier carries no data: the equalizer erases that resource element, so the
    // device buffer must hold a zero there (K3 writes it - the host path zeroes the value it
    // gathers instead).
    unsigned dc_sc = ~0u;
    if (args.dc_position.has_value()) {
      const unsigned first_sc = hop_rb_mask.find_lowest() * NOF_SUBCARRIERS_PER_RB;
      if ((*args.dc_position >= first_sc) &&
          (*args.dc_position < first_sc + nof_prb * NOF_SUBCARRIERS_PER_RB)) {
        dc_sc = *args.dc_position - first_sc;
      }
    }
    // K4 (S-6c-0): the equalizer's noise variance is reduced on the device out of the same h, from
    // the estimates at the pilot positions and the transmitted/received pilots. The latter two are
    // inputs the host already holds, copied into the staging buffers in the [npt][slices][npf]
    // layout the kernel indexes by.
    gpu_nv_ready          = false;
    unsigned nof_cdm_groups = 0;
    if (nof_re_total != 0) {
      const unsigned npf = args.nof_symbol_pilots;
      // The received pilots were staged before the extraction (S-7f-5w); use that answer rather than
      // re-deriving it, or a geometry the staging refused would leave K4 reading unstaged pilots.
      nof_cdm_groups     = staged_cdm_groups;
      if ((npf != 0) && (nof_cdm_groups != 0) && (npt <= MAX_DMRS_SYMBOLS)) {
        // Only the TRANSMITTED pilots here: the received ones and the epochs were staged before the
        // extraction (S-7f-5w), which is what the device noise variance reads.
        for (unsigned i_dmrs = 0; i_dmrs != npt; ++i_dmrs) {
          for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
            span<const cf_t> src = args.pilots.get_symbol(args.hop_offset + i_dmrs, i_layer);
            float* dst = gpu_pilots + ((static_cast<std::size_t>(i_dmrs) * nof_layers + i_layer) * npf) * 2;
            // The kernel reads the reference as interleaved re/im floats, which is bit for bit the
            // layout of a contiguous array of cf_t (the standard guarantees it), so the staging is one
            // bulk copy per (symbol, layer) instead of a copy per element: measured 0.129 -> 0.081 us
            // per hop for this cell's largest allocation (14 PRB, 3 DM-RS symbols, one layer). Same
            // bytes, so nothing downstream can change.
            ocudu_assert(src.size() >= npf, "The hop's pilot list is shorter than the symbol's pilots.");
            std::memcpy(dst, src.data(), npf * sizeof(cf_t));
          }
        }
      } else {
        nof_cdm_groups = 0;
      }
    }

    metal::mmse_engine::reformat_stage reformat{};
    reformat.dst         = gpu_ce;
    // K5 (batch 5a): this hop's rsrp block on the device. The pilot combs are the LAYER's own, not
    // the union reformat.dmrs_re_bits carries - that union exists so K3 can skip every pilot RE; a
    // layer's power must be reduced over its own pilots only.
    device_rsrp_valid = false;
    // Per-layer pilot combs for K5, built HERE and not inside device_estimate_offsets(): that
    // function returns early for a non-contiguous hop, and a comb does not depend on the allocation
    // being contiguous - it is a property of the DM-RS pattern. (The first K5 run reduced over an
    // empty mask for exactly that reason.)
    //
    // dmrs_re_bits in the reformat is the UNION over the layers, which is right for K3 ("is this RE
    // a pilot, so data must skip it") and wrong here: a layer's power must be reduced over its OWN
    // pilots, or a two-layer hop adds the other layer's pilots to it.
    for (unsigned l = 0; l != gpu_ce_pilot_re_bits.size(); ++l) {
      unsigned bits = 0;
      if (l < args.dmrs_patterns.size()) {
        args.dmrs_patterns[l].re_pattern.for_each(0, args.dmrs_patterns[l].re_pattern.size(), [&](unsigned pos) {
          bits |= 1u << (pos % NOF_SUBCARRIERS_PER_RB);
        });
      }
      gpu_ce_pilot_re_bits[l] = bits;
      static bool comb_once = false;
      if (!comb_once && (std::getenv("OCUDU_CE_RSRP_CHECK") != nullptr)) {
        comb_once = true;
        std::fprintf(stderr,
                     "[comb] layer=%u npat=%u size=%u bits=%#x syms=%u npt=%u\n",
                     l,
                     static_cast<unsigned>(args.dmrs_patterns.size()),
                     static_cast<unsigned>(args.dmrs_patterns[l].re_pattern.size()),
                     bits,
                     static_cast<unsigned>(args.dmrs_patterns[l].symbols.count()),
                     npt);
      }
      if (l < last_stage_layer_re_pattern.size()) {
        last_stage_layer_re_pattern[l] = args.dmrs_patterns[l].re_pattern;
      }
    }
    last_stage_nof_prb = nof_prb;
    // K5's pilot combs are a property of the DM-RS pattern and every path needs them, so they are
    // published here; the ring REGION is reserved inside reformat_for(), the first point that knows
    // the batch's block geometry (see rsrp_attach_stage()).
    for (unsigned l = 0; l != reformat.rsrp.max_layers; ++l) {
      reformat.rsrp.pilot_re_bits[l] = gpu_ce_pilot_re_bits[l];
    }
    reformat.offsets     = re_offsets.data();
    reformat.nof_symbols = MAX_NSYMB_PER_SLOT;
    reformat.drpp          = gpu_ce_drpp;
    reformat.drpp_dmrs     = gpu_ce_drpp_dmrs;
    reformat.dmrs_re_bits  = gpu_ce_dmrs_re_bits;
    reformat.dmrs_sym_bits = gpu_ce_dmrs_sym_bits;

    // K4 is attached only when the whole hop is covered (same rule as K3) and the pilot inputs were
    // staged: it reads the estimates at the pilot positions out of the same h.
    if ((nof_cdm_groups != 0) && (nof_re_total != 0)) {
      reformat.noise.nv         = gpu_nv;
      reformat.noise.pilots     = gpu_pilots;
      reformat.noise.rx_pilots  = gpu_rx_pilots;
      // Batch 5g: the start epoch of each of the hop's DM-RS symbols, out of the host array this port
      // has always held - the array the device used to be fed through a buffer, and the one
      // epoch_geometry_of() checks the device's own derivation against. K4 takes the values rather
      // than deriving them because its answer is a reduction (see noise_stage_t::dmrs_epochs).
      for (unsigned i = 0; i != 4; ++i) {
        reformat.noise.dmrs_epochs[i] =
            ((i < npt) && (dmrs_sym[i] < args.symbol_start_epochs.size()))
                ? args.symbol_start_epochs[dmrs_sym[i]]
                : 0.0F;
      }
      reformat.noise.npt                 = npt;
      reformat.noise.nof_cdm_groups      = nof_cdm_groups;
      reformat.noise.npf                 = args.nof_symbol_pilots;
      reformat.noise.nof_prb             = nof_prb;
      reformat.noise.comb_size           = static_cast<unsigned>(__builtin_popcount(gpu_ce_dmrs_re_bits));
      reformat.noise.dmrs_re_bits        = gpu_ce_dmrs_re_bits;
      reformat.noise.beta                = args.beta_scaling;
      reformat.noise.compensate_cfo      = args.compensate_cfo_flag;
      // Where K4's rotation takes its CFO from (see noise_stage_t). The extraction wrote this hop's
      // own estimate into the slot reserved for it, and the kernel reads it there - which is what
      // keeps the scalar out of the host's hands and lets the weights command buffer be encoded
      // without waiting for the extraction first. When the device did not build the pilots (the cold
      // path, or a route without the device extraction) the host pre-stage's answer is the matching
      // one and travels as a parameter.
      reformat.noise.cfo_dev         = &gpu_ls_cfo[cfo_slot_];
      reformat.noise.cfo_from_device = device_ls_valid;
      // The same normalization and SINR ceiling the host applies to the variance it reports.
      reformat.noise.nof_dmrs_pilots     = args.nof_symbol_pilots * npt;
      reformat.noise.nof_cdm             = divide_ceil(nof_layers, 2);
      reformat.noise.min_snr_power       = convert_dB_to_power(MAX_SINR_DB);
      if (args.cfo_hop.has_value() && args.compensate_cfo_flag) {
        reformat.noise.cfo = *args.cfo_hop;
      }
      for (unsigned i_dmrs = 0; i_dmrs != npt; ++i_dmrs) {
        reformat.noise.dmrs_slots[i_dmrs] = dmrs_sym[i_dmrs];
      }
      // The reduction needs the comb geometry, which stage_re_masks() has just published.
      if (reformat.noise.comb_size == 0) {
        reformat.noise.nv = nullptr;
      }
    }
    reformat.total_re       = nof_re_total;
    reformat.dc_sc          = dc_sc;
    // Standard blocks cover subcarriers [0, nf_std * nof_blocks) of the batch; the edge block, when
    // the batch carries one, sits in the systems [sys_tail, ...) at block 0.
    const auto reformat_for = [&](unsigned nf_std, unsigned nf_tail, unsigned sys_tail) {
      reformat.nf_std   = nf_std;
      reformat.nf_tail  = nf_tail;
      reformat.sys_tail = sys_tail;
      reformat.has_tail = (nf_tail != 0);
      reformat.nof_layers = nof_layers;
      // K5 reduces over the batch's block slots, the same count the apply kernel strides by: the
      // merged tail group carries the standard count with one real block, and its pad slots reduce to
      // zero (the kernel detects them and writes 0 rather than summing another block's rows).
      reformat.rsrp.n_blk   = n_std_blocks;
      reformat_blocks_last  = n_std_blocks;
      // K5's ring region: one block slot per standard block plus the edge block's own run, so the
      // two geometries of a merged batch cannot land in the same slot (see ocudu_mmse_rsrp.metal
      // and rsrp_region_slots()). Reserved HERE because this is the first point that knows the
      // batch's geometry; the kernel parameters are derived from the same fields.
      device_rsrp_valid = false;
      reformat.rsrp     = rsrp_attach_stage(n_std_blocks, nf_std, nf_tail, nof_layers);
      // Same rule for the device time alignment: the flag describes THIS hop, so it is cleared before
      // the stage that may set it - a hop the kernel does not cover must not inherit its predecessor's
      // value (the mistake would be a published alignment from another hop, which no counter sees).
      device_ta_valid   = false;
      device_ta_s_      = std::nullopt;
      // K7+K6 (batch 5b): the hop's time alignment, produced in this same command buffer out of the
      // same h K5 reads. Attached here, next to the rsrp stage, because this is the one place that
      // knows the batch geometry the kernel indexes h with.
      reformat.ta       = ta_attach_stage(args);
      for (unsigned i_dmrs = 0; (i_dmrs != npt) && (i_dmrs != reformat.ta.max_dmrs_symbols); ++i_dmrs) {
        reformat.ta.dmrs_slots[i_dmrs] = dmrs_sym[i_dmrs];
      }
      reformat.ta.nof_dmrs_symbols = (npt <= reformat.ta.max_dmrs_symbols) ? npt : 0u;
      if (reformat.ta.nof_dmrs_symbols == 0) {
        // A hop with no DM-RS symbol of its own has no slice to transform. The stage would be refused
        // by the engine anyway, but the READ-BACK is what has to know: a slot the device never wrote
        // holds the previous hop's value, and publishing that would be a wrong number nothing counts.
        reformat.ta.dst = nullptr;
        device_ta_valid = false;
      }
      return (nof_re_total != 0) ? &reformat : nullptr;
    };
    if (merge_tail) {
      // Both groups share the standard block's slot geometry.
      const engine_strides st{L_std, nout_std, n_std_blocks};
      // K1 inverts the padded (L_std x L_std) systems, so the kernel's order limit applies to the
      // The gate is device_inverts(): default ON, bounded by the kernel's own MAX_N. See its comment
      // for why the earlier performance-based retreat to the host was reversed (S-7f-3s).
      const bool gpu_invert = device_inverts(L_std);
      // A batch of the previous hop may still be outstanding: it reads the very staging slots this hop is
      // about to overwrite (the split-tail path runs two batches per hop, and a deferred hop keeps its last
      // batch alive until its consumer collects it), so complete it before touching them. Only ever the last
      // batch of a hop stays outstanding, which is what the caller's completion then unpacks.
      if (nof_pending_unpacks != 0) {
        (void)complete_fd_td_estimation_stage();
      }
      // 1) Stage the standard group while w_r_pp / w_r_hp still hold the standard matrices.
#if defined(OCUDU_CE_TIME)
      const auto t_stage_begin = steady_clock::now();
#endif
      // K0-d: the DEVICE builds A and R_hp of the standard group; the host then inverts what it
      // wrote. The edge block is built separately below, into these same slots.
      {
        // The standard group's A/R_hp must be staged with the SAME inversion decision as the tail
        // below and as run_engine_blocks(): when the device inverts, both must leave A in the slots
        // for K1. A hardcoded false here wrote A^-1 into the very slots the tail filled with A
        // (S-7f-4a), which is what "one geometry written with two semantics" looked like.
        //
        // S-7f-5v: slots_filled = dev_corr_std_merged. When the device builds this group as a
        // prefix of the engine's own command buffer (below), the host must not touch these slots at
        // all - not even to stage them - or the write would land on the device's matrices. The y
        // descriptors are recorded either way: they are not part of that gate.
        stage_engine_group(args,
                           0,
                           n_std_blocks,
                           block_prb,
                           npt,
                           nout_std,
                           L_std,
                           0,
                           st,
                           matrix_on,
                           gpu_invert,
                           dev_corr_std_merged);
      }
#if defined(OCUDU_CE_TIME)
      stage_us_local += std::chrono::duration<double, std::micro>(steady_clock::now() - t_stage_begin).count();
#endif
      // 2) Only NOW build the tail matrices: they overwrite w_r_pp / w_r_hp, so the reverse order
      //    silently stages the tail's matrices for the standard blocks.
      unsigned nout_e = 0;
      unsigned L_e    = 0;
      // K0-d does not cover this branch yet. The edge block rides as EXTRA SYSTEMS of the standard
      // batch, so its slots are the standard ones - slot stride L_std / nout_std while its own block
      // order is L_e / nout_e, which is what the correlation kernels' system stride was added for.
      // What defeated the first attempt at covering this branch was that the device prefix built the
      // standard geometry for the WHOLE batch and so wrote over the edge block's slots; the prefix
      // now covers the standard systems only (corr_stage::nof_systems), and the edge group keeps the
      // host build and staging below - one geometry per writer.
      // Who builds the edge block's matrices. On the default route it is the host, as it always has
      // been; with OCUDU_CE_TAIL_DEV=1 the device builds them in its own command buffer and the host
      // writes only the pads of the oversized slot (see build_slots_on_device) - which is what takes
      // the host out of the matrix business for good, and with it the reason it reads the extraction's
      // scalars (see edge_build_on_device()).
      bool edge_on_device = false;
      // The edge group's correlation, to be encoded into the MERGED batch's own command buffer
      // (see build_slots_on_device). Only filled on the gpu_invert route; the merged engine call
      // below is handed it as the second prefix.
      std::optional<metal::mmse_engine::corr_stage> edge_corr;
      if (edge_build_on_device()) {
        static_vector<unsigned, MAX_NOF_DMRS_SYMBOLS> edge_dmrs;
        args.pattern_symbols.for_each(args.first_symbol, args.last_symbol,
                                      [&](unsigned s) { edge_dmrs.push_back(s); });
        // Geometry first: correlation_stage() is pure packing, and nout_e / L_e are needed for the
        // staging and the unpack whether the device builds or the host does. The stride assert inside
        // it is also the cheapest way to refuse a geometry the slots cannot hold.
        (void)correlation_stage(stats,
                                args.dmrs_patterns.front().re_pattern,
                                rem_prb,
                                span<const unsigned>(edge_dmrs.begin(), edge_dmrs.size()),
                                scs_khz,
                                nof_layers,
                                nout_e,
                                L_e,
                                st.L,
                                st.nout);
        // The place in the merged command buffer this group's correlation will be encoded into, when
        // the device is the one that inverts it (see build_slots_on_device and corr_stage::nof_systems).
        // The fused form needs a device sigma2 whose write is already ordered against this hop's
        // correlation: the PREVIOUS hop's block. A hop without one - the first hop of a process - takes
        // the standalone form instead, whose second command buffer is the boundary that orders this
        // hop's own block. One extra commit, once per process (dev doc 6.107).
        const bool fused_edge_ordered = sigma2_prev_valid_ || !(device_sigma2_valid && device_sigma2_enabled);
        metal::mmse_engine::corr_stage* fused_edge =
            (gpu_invert && edge_fuse_enabled() && fused_edge_ordered) ? &edge_corr.emplace() : nullptr;
        // See pending_corr_check: the fused edge build is dispatched inside the engine's command
        // buffer, so its comparison waits for the hop's completion. This is the route that had NO
        // instrument at all before (the older edge check ran before the prefix was dispatched).
        // ANY device-built edge group is recorded, fused or not: the comparison must happen at ONE
        // moment (the hop's completion) for both routes, otherwise "the fused one differs" can be an
        // artefact of checking it after the inversion and the standalone one before it.
        const bool check_edge_fused = edge_slot_check_enabled();
        edge_on_device = build_slots_on_device(stats,
                                               args.dmrs_patterns.front().re_pattern,
                                               rem_prb,
                                               span<const unsigned>(edge_dmrs.begin(), edge_dmrs.size()),
                                               scs_khz,
                                               nof_layers,
                                               nof_layers,
                                               st.L,
                                               st.nout,
                                               L_e,
                                               gpu_invert,
                                               fused_edge);
        if (check_edge_fused) {
          pending_corr_check check;
          check.which       = "edge";
          check.stats       = stats;
          check.re_pattern = args.dmrs_patterns.front().re_pattern;
          check.b_prb      = rem_prb;
          check.scs_khz    = scs_khz;
          check.nout       = nout_e;
          check.l          = L_e;
          check.sys_offset = nof_layers;
          check.nof_systems = nof_layers;
          check.a_stride   = st.L;
          check.r_stride   = st.nout;
          check.nof_blocks = n_std_blocks;
          // Same reason as the merged standard group above: this route leaves A^-1 in the slot.
          check.device_inverted = gpu_invert;
          for (unsigned sym : edge_dmrs) {
            check.dmrs_slots.push_back(sym);
          }
          pending_corr_checks_.push_back(check);
        }
      }
      if (!edge_on_device) {
        // Host construction and staging for the tail systems (the route that has always run).
        build_correlation_matrices(stats,
                                   args.dmrs_patterns.front().re_pattern,
                                   rem_prb,
                                   span<const unsigned>(dmrs_sym.begin(), npt),
                                   scs_khz,
                                   span<float>(w_r_pp.data(), MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS),
                                   span<float>(w_r_hp.data(), MAX_BLOCK_OUT * MAX_BLOCK_PILOTS),
                                   nout_e,
                                   L_e);
      }
      // The SECOND correlation group of a merged batch, fenced the same way and for the same reason:
      // its slots are read by K1 as the extra systems of this batch, so the hazard and the fix are
      // identical. It is a separate fenced build, hence a separate generation - two command buffers of
      // one queue have their STARTS alone ordered, which is why encode_corr_fence_waits() keeps a list.
      if (corr_fenced_enabled() && (engine != nullptr) && edge_corr.has_value()) {
        engine->queue_correlation_fenced(edge_corr.value());
      }
      tail_L = L_e;
      // 3) The tail systems carry n_std_blocks block slots but only block 0 is real: their pad slots
      //    must hold zeros instead of a previous hop's pilots.
      //
      // CROSSING (host -> device): gpu_y is the engine's zero-copy y staging buffer, which the apply
      // kernel reads. Clearing the tail group's pad blocks is geometry rather than matrix data, but it
      // is still the host writing memory the GPU consumes.
      //
      // \note The base is nof_layers * n_std_blocks * 2 * L_std, which is one layer-vs-system stride
      //       past the tail group's own start (sys_offset * st.n_blk * 2 * st.L with sys_offset =
      //       nof_layers, n_blk = n_std_blocks, L = L_std). It therefore clears the tail's first slot
      //       AND the standard group's slots for the next layer, and stage_engine_group() re-stages
      //       the latter right after. Kept as it is on purpose: this expression is the one the on-air
      //       legs ran with, and narrowing it is a change to a proven memory state, not a cleanup.
      //
      // OCUDU_CE_HOST_Y_PADS=1 restores it; the DEFAULT is now that the device's pilot scatter zeroes the pad
      // slots it believes it owns, so this write may be dead. The 27-capture corpus is byte-identical
      // either way, which is exactly why it is an experiment and not the default - the corpus does not
      // establish that the scatter's slot count and the apply kernel's slot stride agree for the
      // merged tail group. See the branch in stage_engine_group().
      if (host_clears_y_pads()) {
        phy_pipeline_crossings::count_host_write_site(
            "ce: y pad slots cleared (host)",
            static_cast<uint64_t>(nof_layers) * n_std_blocks * 2 * L_std * sizeof(float));
        std::memset(gpu_y + static_cast<std::size_t>(nof_layers) * n_std_blocks * 2 * L_std,
                    0,
                    static_cast<std::size_t>(nof_layers) * n_std_blocks * 2 * L_std * sizeof(float));
        stage_engine_group(args,
                           n_std_blocks * block_prb,
                           1,
                           rem_prb,
                           npt,
                           nout_e,
                           L_e,
                           nof_layers,
                           st,
                           matrix_on,
                           gpu_invert,
                           /*slots_filled=*/edge_on_device);
      } else {
        stage_engine_group(args,
                           n_std_blocks * block_prb,
                           1,
                           rem_prb,
                           npt,
                           nout_e,
                           L_e,
                           nof_layers,
                           st,
                           matrix_on,
                           gpu_invert,
                           /*slots_filled=*/edge_on_device,
                           /*pad_y_slots=*/true);
      }
      // 3b) OCUDU_CE_EDGE_CHECK=1: compare the edge group's slots against the host's build of the same
      //     geometry, at the LAST moment before the engine consumes them. Same hop, same inputs, one
      //     process - so a disagreement is a property of the build, not of the harness. Only meaningful
      //     when the DEVICE built them (with edge_on_device false the slots hold the host's own
      //     staging). It reads the slots, so it must run after every writer: for the device route that
      //     is build_slots_on_device() above (whose standalone command buffer has already completed),
      //     and for the staged route stage_engine_group() just below - hence the placement here.
      //     It does NOT wait for anything and does not touch the published output.
      // The edge group's slot comparison is NOT done here any more: a standalone device build has been
      // submitted but not necessarily completed, and a fused one has not even been dispatched. Both are
      // compared at the hop's completion instead (see pending_corr_check), which is also what makes the
      // two routes comparable at all.

      // 4) ONE engine call over both groups, then unpack both. The call is submitted without
      //    waiting when the kernels allow it, so the unpack moves to the completion of the stage
      //    (see complete_fd_td_estimation_stage()).
      // Both inversion flavors defer now: the weights-only pipeline (block order above the inversion kernel's
      // limit, which is the OTA geometry) used to be synchronous, and waiting for its batch inside the stage
      // cost ~150-230us per hop of pure host time.
      // NOTE: merged_defer has to be PASSED here. engine_run()'s defer argument used to have a
      // defaulted false, so this call - the merged standard+tail path, which is what every wide hop
      // (the air interface's 13 PRB among them) takes - was submitted synchronously while the unpack
      // right below already used merged_defer: the wait showed up as submit=~280us per hop on the
      // air, and every deferred-batch probe (cpl_wait, defer_wait) stayed at zero for it.
      // The hop's correlation groups, in ONE fenced command buffer committed before this one and
      // ordered against it by the shared back-end fence (see flush_correlations_fenced()). Both are
      // dropped from the prefix arguments only when the flush succeeded: otherwise they ride THIS
      // buffer exactly as they always did, which is correct and merely slower.
      if (corr_fenced_enabled() && (engine != nullptr) && engine->correlation_queue_armed()) {
        if (engine->flush_correlations_fenced(nof_layers) != 0) {
          std_corr_prefix.reset();
          edge_corr.reset();
        } else {
          engine->clear_correlation_queue();
        }
      }
      const bool merged_defer = defer;
#if defined(OCUDU_CE_TIME)
      const auto t_submit_begin = steady_clock::now();
#endif
      const bool merged_ok = engine_run(std_corr_prefix.has_value() ? &std_corr_prefix.value() : nullptr,
                                        nout_std,
                                        L_std,
                                        2 * nof_layers,
                                        n_std_blocks,
                                        false,
                                        gpu_invert,
                                        reformat_for(block_prb * NOF_SUBCARRIERS_PER_RB,
                                                     rem_prb * NOF_SUBCARRIERS_PER_RB,
                                                     nof_layers),
                                        merged_defer,
                                        st,
                                        0,
                                        edge_corr.has_value() ? &edge_corr.value() : nullptr);
#if defined(OCUDU_CE_TIME)
      submit_us_local += std::chrono::duration<double, std::micro>(steady_clock::now() - t_submit_begin).count();
#endif
      std_blocks_ok        = merged_ok;
      tail_ok              = merged_ok;
      hop_gpu              = merged_ok;
      hop_nn               = false;
      gpu_ce_ready         = merged_ok && (nof_re_total != 0);
      gpu_ce_layers        = nof_layers;
      gpu_ce_total_re      = nof_re_total;
      gpu_nv_ready         = gpu_ce_ready && (reformat.noise.nv != nullptr);
      if (merged_ok) {
#if defined(OCUDU_CE_TIME)
        const auto t_unpack_begin = steady_clock::now();
#endif
        if (merged_defer) {
          // Both unpacks describe ONE merged staging, so both name its one reduction slot. The tail
          // batch shares the merged command buffer and the same reformat stage.
          defer_unpack(0, n_std_blocks, block_prb, nout_std, nof_layers, 0, st, rsrp_stage_, rsrp_stage_slots_);
          defer_unpack(n_std_blocks * block_prb, 1, rem_prb, nout_e, nof_layers, nof_layers, st, rsrp_stage_, rsrp_stage_slots_);
        } else {
          // Inline (non-deferred) route: this is the synchronous fallback, where the caller wants
          // the results now and the host consumers are the point - so the whole grid is unpacked,
          // exactly as before S-7f-6a. Only the deferred completion below is lazy.
          unpack_engine_group(0, n_std_blocks, block_prb, nout_std, nof_layers, 0, st, /*all_symbols=*/true);
          unpack_engine_group(n_std_blocks * block_prb, 1, rem_prb, nout_e, nof_layers, nof_layers, st, /*all_symbols=*/true);
        }
#if defined(OCUDU_CE_TIME)
        unpack_us_local += std::chrono::duration<double, std::micro>(steady_clock::now() - t_unpack_begin).count();
#endif
      }
    } else {
      if (n_std_blocks != 0) {
        // Standard blocks: correlation matrices already built above (w_r_pp/w_r_hp, L_std/nout_std).
        // A hop without an edge block (or with its tail on the CPU) is covered by this single
        // batch, so K3 can be attached to it.
        const bool covers_hop = (rem_prb == 0);
        // K0-d: the correlation matrices of this group were built by the DEVICE before this call
        // (see the standard-group branch of the merged path above, and the device build in
        // run_engine_blocks() for a hop narrower than the block size), and the host then inverted
        // them in place. So this call carries no correlation stage: the slots already hold A^-1 and
        // the weights read exactly that.
        std_blocks_ok         = run_engine_blocks(args,
                                         0,
                                         n_std_blocks,
                                         block_prb,
                                         nout_std,
                                         L_std,
                                         npt,
                                         matrix_on,
                                         covers_hop ? reformat_for(block_prb * NOF_SUBCARRIERS_PER_RB, 0, 0)
                                                    : nullptr,
                                         defer,
                                         std_slots_filled ? &stats : nullptr);
        hop_gpu               = std_blocks_ok;
        hop_nn                = std_blocks_ok && matrix_on;
        hop_pad               = (std_blocks_ok && matrix_on) ? static_cast<unsigned>(((L_std + 7u) & ~7u) - L_std) : 0;
        gpu_ce_ready          = std_blocks_ok && covers_hop && (nof_re_total != 0);
        gpu_ce_layers         = nof_layers;
        gpu_ce_total_re       = nof_re_total;
        gpu_nv_ready          = gpu_ce_ready && (reformat.noise.nv != nullptr);
       }
      if (rem_prb != 0) {
        // Tail/edge block - and when nof_prb < block_prb this is the WHOLE hop (single block).
        //
        // The tail block runs on the ENGINE, like every other block of the hop: PHY compute
        // belongs to the Metal path as a whole. The second commit+wait the chain used to pay for
        // it is what the merged batch above removes; OCUDU_CE_SPLIT_TAIL=1 keeps the split form
        // for the A/B of that merge.
        if (!tail_on_cpu) {
          // K0-d: the edge/tail block is a batch of ONE geometry, so the device can build its
          // matrices like the standard group's. Its slots start at nof_layers (the standard group
          // owns [0, nof_layers) in the split form), which is why run_engine_blocks() takes
          // sys_offset.
          //
          // NOTE: this is the SPLIT form only (OCUDU_CE_SPLIT_TAIL, or a whole hop narrower than a
          // standard block). Hops with a remainder take the MERGED branch instead, where the tail
          // rides as extra systems sharing the standard slots - a different geometry in the same
          // buffer, which one correlation build cannot describe. That is why the device build
          // covered 37.5% of the hops on the air (device_corr_builds=26761 of 71384 in the b22
          // leg): the rest had a remainder and merged.
          // WHO builds the tail block's matrices. \c std_slots_filled answers for the STANDARD group's
          // slots, and a hop NARROWER than one block (n_std_blocks == 0) has no standard group at all -
          // so this reads false for it and every allocation below block_prb takes the host build and its
          // A/R_hp staging. MEASURED (S13-P1's site and refusal counter, air leg s13p1b_0919_2322): 368
          // of 3748 hops, exactly the 1-2 PRB allocations, 0.10 host writes per hop, 16.6 MB.
          //
          // \warning Letting the device build the narrow group too (`tail_slots_on_device =
          //          std_slots_filled || (device_corr_enabled() && (n_std_blocks == 0))`) removes the
          //          crossing - 0.00 writes, refusals=<none> - but CHANGES the published estimates on
          //          that geometry (_h.bin and _llr.bin differ; measured on the synthetic 1-2 PRB
          //          captures, and NOT a rounding difference on the diagonal of A: see below).
          //
          // \warning And the two builds DO differ, on every geometry - which is why the byte-identity
          //          criterion cannot decide this one. The host's A is built from \c stats.sigma2, and
          //          on a DEVICE route that value is 0 (OCUDU_CE_HOST_SCALARS=0 takes neither the device
          //          scalar nor estimate_sigma2()), so the host's diagonal is R_pp + 1e-6 I while the
          //          device's carries the ratio the kernels use (measured with OCUDU_CE_CORR_CHECK on
          //          the STANDARD 3 PRB geometry: host 1.00000095 against device 1.86681008, R_hp
          //          bit-identical). OCUDU_CE_CORR_DEV=0 therefore is NOT the exact A/B it is documented
          //          to be: on a real capture its h differs from the default route's by 1974 bytes.
          //          Which of the two is right for a narrow hop is the OPEN question, and the 2 PRB rows
          //          of every air leg (0.0% CRC in all of them) are the population it concerns; the
          //          corpus that can answer it is a real 1-2 PRB reception (ul_capture::capture_grid),
          //          not the cropped captures - cropping a 3 PRB grid changes the DM-RS sequence the
          //          demodulator regenerates, so the CPU reference fails on them too (-11.6 dB, all KO).
          const bool tail_slots_on_device = std_slots_filled || (device_corr_enabled() && (n_std_blocks == 0));
          unsigned nout_e = 0;
          unsigned L_e    = 0;
          build_correlation_matrices(stats,
                                     args.dmrs_patterns.front().re_pattern,
                                     rem_prb,
                                     span<const unsigned>(dmrs_sym.begin(), npt),
                                     scs_khz,
                                     span<float>(w_r_pp.data(), MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS),
                                     span<float>(w_r_hp.data(), MAX_BLOCK_OUT * MAX_BLOCK_PILOTS),
                                     nout_e,
                                     L_e);
          tail_L  = L_e;
          // A hop narrower than block_prb is this single narrow-block batch, so it covers the whole
          // allocation too (see the standard-block batch above).
          const bool covers_hop = (n_std_blocks == 0);
          tail_ok               = run_engine_blocks(args,
                                      n_std_blocks * block_prb,
                                      1,
                                      rem_prb,
                                      nout_e,
                                      L_e,
                                      npt,
                                      matrix_on,
                                      covers_hop ? reformat_for(rem_prb * NOF_SUBCARRIERS_PER_RB, 0, 0) : nullptr,
                                      defer,
                                      tail_slots_on_device ? &stats : nullptr,
                                      nof_layers);
          hop_gpu               = hop_gpu || tail_ok;
          hop_nn                = hop_nn || (tail_ok && matrix_on);
          hop_pad               = (tail_ok && matrix_on) ? static_cast<unsigned>(((L_e + 7u) & ~7u) - L_e) : hop_pad;
          if (covers_hop) {
            gpu_ce_ready    = tail_ok && (nof_re_total != 0);
            gpu_ce_layers   = nof_layers;
            gpu_ce_total_re = nof_re_total;
            gpu_nv_ready    = gpu_ce_ready && (reformat.noise.nv != nullptr);
          }
        } else {
          // Route the block to the CPU fallback loop below. tail_ok MUST be cleared: leaving it
          // true while skipping the engine batch makes block_gpu_done() report the block as done
          // and keeps the stale grid content there (it cost 7 dB of NMSE while chasing S-4d).
          tail_ok = false;
        }
      }
    }
    // A/B observability: whether the last stage engaged the matrix kernels (nn=1) - or the
    // legacy kernels (nn=0, only when the matrix pipelines are unavailable/stale).
    last_stage_nn     = matrix_on;
    last_stage_merged = merge_tail;
    last_estimate_hopping = (args.hop != 0);
    // The batches have been submitted: if any of them was not waited for, the stage is pending and
    // complete_fd_td_estimation_stage() must unpack it before its results are read.
    stage_pending = (nof_pending_unpacks != 0);
    // Diagnostic (OCUDU_CE_Y_CHECK=1): did the DEVICE write the y slot values the host staging
    // would have written? See probe_device_y_stage(). Costs a completion of the batch, so it is
    // debug-only; the gate for this path is the byte-identical A/B (OCUDU_CE_DEV_Y=0).
    static const bool y_check = (std::getenv("OCUDU_CE_Y_CHECK") != nullptr);
    if (y_check) {
      (void)probe_device_y_stage(args);
    }
#if defined(OCUDU_CE_TIME)
    if (gpu_ce_ready) {
      mmse_stats_device_hop();
    }
#endif
  } else {
    // Engine unavailable (init failure / stale metallib): the CPU loop below handles the
    // whole hop (standard blocks included).
    last_stage_nn     = false;
    last_stage_merged = false;
  }

  // Every writer has completed for a hop that was not deferred (the engine's command buffer was waited
  // for above): this is where a fused correlation gets its slot comparison. A deferred hop runs it in
  // complete_fd_td_estimation_stage(), where its command buffer completes.
  if (!stage_pending) {
    run_pending_corr_checks();
  }

#if defined(OCUDU_CE_TIME)
  const auto t_gpu_end = steady_clock::now();
#endif

  // CPU reference path: blocks whose engine batch failed (or the whole hop when the engine is
  // unavailable). The per-batch fallback is the S-1 audit fix: an engine failure must never
  // leave stale estimates in the grid while hop_gpu=1 is reported.
  const unsigned n_blocks = n_std_blocks + (rem_prb == 0 ? 0U : 1U);
  const auto     block_gpu_done = [&](unsigned b) {
    if (!engine_ready) {
      return false;
    }
    return (b < n_std_blocks) ? std_blocks_ok : tail_ok;
  };
  // Written on the data path, read only by the timing report below (hence maybe_unused).
  [[maybe_unused]] unsigned cpu_fallback_blocks = 0;

  for (unsigned b = 0; b != n_blocks; ++b) {
    if (block_gpu_done(b)) {
      continue;
    }
    ++cpu_fallback_blocks;
    const unsigned b_prb       = (b < n_std_blocks) ? block_prb : rem_prb;
    const unsigned b_start_prb = (b < n_std_blocks) ? b * block_prb : n_std_blocks * block_prb;
    unsigned       nout        = 0;
    unsigned       L           = 0;
    build_correlation_matrices(stats,
                               args.dmrs_patterns.front().re_pattern,
                               b_prb,
                               span<const unsigned>(dmrs_sym.begin(), npt),
                               scs_khz,
                               span<float>(w_r_pp.data(), MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS),
                               span<float>(w_r_hp.data(), MAX_BLOCK_OUT * MAX_BLOCK_PILOTS),
                               nout,
                               L);
    // A^-1 via CPU Gauss-Jordan.
    {
      std::array<float, 2 * MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS> gj;
      std::fill(gj.begin(), gj.end(), 0.0F);
      for (unsigned r = 0; r != L; ++r) {
        for (unsigned c = 0; c != L; ++c) {
          gj[r * 2 * L + c] = w_r_pp[r * L + c];
        }
        gj[r * 2 * L + L + r] = 1.0F;
      }
      const bool ok = gauss_jordan_invert(span<float>(gj.data(), 2 * L * L), L);
      for (unsigned r = 0; r != L; ++r) {
        for (unsigned c = 0; c != L; ++c) {
          w_a_inv[r * L + c] = ok ? gj[r * 2 * L + L + c] : ((r == c) ? 1.0F : 0.0F);
        }
      }
    }
    // W = R_hp . A^-1.
    for (unsigned o = 0; o != nout; ++o) {
      for (unsigned col = 0; col != L; ++col) {
        float acc = 0.0F;
        for (unsigned k = 0; k != L; ++k) {
          acc += w_r_hp[o * L + k] * w_a_inv[k * L + col];
        }
        w_mat[o * L + col] = acc;
      }
    }

    const unsigned b_npf = b_prb * args.dmrs_patterns.front().re_pattern.count();
    const unsigned b_nf  = b_prb * NOF_SUBCARRIERS_PER_RB;
    for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
      // Pack the block pilot vector (symbol-major, real/imag interleaved), in the DATA domain.
      for (unsigned i_symbol = 0; i_symbol != npt; ++i_symbol) {
        const unsigned base = b_start_prb * 6;
        for (unsigned j = 0; j != b_npf; ++j) {
          const cf_t v                            = ls_pilot(args, i_symbol, i_layer, base + j, /*scaled=*/true);
          y_block[2 * (i_symbol * b_npf + j)]     = v.real();
          y_block[2 * (i_symbol * b_npf + j) + 1] = v.imag();
        }
      }
      // h = W . y (real weights, complex vector): two real matrix-vector products.
      std::fill(h_block.begin(), h_block.begin() + 2 * nout, 0.0F);
      for (unsigned o = 0; o != nout; ++o) {
        float acc_re = 0.0F;
        float acc_im = 0.0F;
        for (unsigned j = 0; j != L; ++j) {
          const float wj = w_mat[o * L + j];
          acc_re += wj * y_block[2 * j];
          acc_im += wj * y_block[2 * j + 1];
        }
        h_block[2 * o]     = acc_re;
        h_block[2 * o + 1] = acc_im;
      }
      // Write the block into the full grid (symbol-major within the block).
      for (unsigned sym = 0; sym != MAX_NSYMB_PER_SLOT; ++sym) {
        span<cf_t> dst =
            grid_est.get_slice(i_layer * MAX_NSYMB_PER_SLOT + sym).subspan(b_start_prb * 12, b_nf);
        for (unsigned sc = 0; sc != b_nf; ++sc) {
          dst[sc] = {h_block[2 * (sym * b_nf + sc)], h_block[2 * (sym * b_nf + sc) + 1]};
        }
      }
    }
  }

#if defined(OCUDU_CE_TIME)
  const auto t_cpu_end = steady_clock::now();
#endif

  // Fill the pilot-derived buffers (the estimated pilot REs for RSrp / noise / TA, and the classical
  // frequency response) out of the estimated grid. The grid only holds the estimates once the batch
  // that produced them has completed, so a deferred stage records what to fill and lets its
  // completion do it.
  if (stage_pending) {
    deferred_fill.valid      = true;
    deferred_fill.nof_prb    = nof_prb;
    deferred_fill.npt        = npt;
    deferred_fill.nof_layers = nof_layers;
    for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
      deferred_fill.re_pattern[i_layer] = args.dmrs_patterns[i_layer].re_pattern;
    }
    for (unsigned i_symbol = 0; i_symbol != npt; ++i_symbol) {
      deferred_fill.dmrs_sym[i_symbol] = dmrs_sym[i_symbol];
    }
    for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
      for (unsigned i_symbol = 0; i_symbol != npt; ++i_symbol) {
        deferred_fill.filtered_dst[i_layer * MAX_NOF_DMRS_SYMBOLS + i_symbol] =
            args.filtered_pilots_lse_view.get_symbol(i_symbol, i_layer);
      }
    }
  } else {
    pending_fill fill;
    fill.nof_prb    = nof_prb;
    fill.npt        = npt;
    fill.nof_layers = nof_layers;
    for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
      fill.re_pattern[i_layer] = args.dmrs_patterns[i_layer].re_pattern;
      for (unsigned i_symbol = 0; i_symbol != npt; ++i_symbol) {
        fill.dmrs_sym[i_symbol]                                                       = dmrs_sym[i_symbol];
        fill.filtered_dst[i_layer * MAX_NOF_DMRS_SYMBOLS + i_symbol] =
            args.filtered_pilots_lse_view.get_symbol(i_symbol, i_layer);
      }
    }
    fill.fill(grid_est);
  }

#if defined(OCUDU_CE_TIME)
  {
    const auto t_finish = steady_clock::now();
    const auto us       = [](auto d) { return std::chrono::duration<double, std::micro>(d).count(); };
    logger.debug("[mmse_time] prb={} npt={} L={} n_std={} gpu={} nn={} pad={} fb={} | pre={:.1f}us stage={:.1f}us sigma2={:.1f}us corr_std={:.1f}us "
                 "gpu_path={:.1f}us (gpu_wait={:.1f}us) cpu_blocks={:.1f}us finish={:.1f}us | total={:.1f}us",
                 nof_prb,
                 npt,
                 (n_std_blocks != 0 || tail_L == 0) ? L_std : tail_L,
                 n_std_blocks,
                 hop_gpu ? 1 : 0,
                 hop_nn ? 1 : 0,
                 hop_pad,
                 cpu_fallback_blocks,
                 args.pre_stage_us,
                 stage_us_local,
                 submit_us_local,
                 unpack_us_local,
                 us(t_sigma2 - t_begin),
                 us(t_corr_std - t_sigma2),
                 us(t_gpu_end - t_corr_std),
                 engine_ready ? engine->last_gpu_wait_us() : 0.0,
                 us(t_cpu_end - t_gpu_end),
                 us(t_finish - t_cpu_end),
                 us(t_finish - t_begin));

    // Aggregated summary (printed once at exit, stderr) - the debug line above is only usable
    // interactively because it emits tens of lines per slot. A deferred batch is waited for outside
    // this call and its GPU busy time is only known then, so the accounting is finished by
    // complete_fd_td_estimation_stage(); until it runs, the measurements wait here.
    if (stage_pending) {
      deferred_stats = {true,
                        nof_prb,
                        npt,
                        hop_gpu,
                        hop_nn,
                        cpu_fallback_blocks,
                        args.pre_stage_us,
                        stage_us_local,
                        submit_us_local,
                        unpack_us_local,
                        us(t_sigma2 - t_begin),
                        us(t_corr_std - t_sigma2),
                        us(t_gpu_end - t_corr_std),
                        us(t_cpu_end - t_gpu_end),
                        us(t_finish - t_begin)};
      deferred_wait_begin = steady_clock::now();
    } else {
      mmse_stats_accumulate(nof_prb,
                            npt,
                            hop_gpu,
                            hop_nn,
                            cpu_fallback_blocks,
                            args.pre_stage_us,
                            stage_us_local,
                            submit_us_local,
                            unpack_us_local,
                            us(t_sigma2 - t_begin),
                            us(t_corr_std - t_sigma2),
                            us(t_gpu_end - t_corr_std),
                            engine_ready ? engine->last_gpu_wait_us() : 0.0,
                            us(t_cpu_end - t_gpu_end),
                            us(t_finish - t_begin));
    }
  }
#endif
}

bool port_channel_estimator_metal_mmse_impl::probe_device_y_stage(const fd_td_estimation_stage_args& args)
{
  if (nof_device_y_stage_last == 0) {
    return true;
  }
  // The scatter runs inside the engine's command buffer, which the deferred path has not waited
  // for: complete it before reading what it wrote.
  (void)complete_fd_td_estimation_stage();

  // Lever C (dev doc 6.61): on this route K2 reads the least-squares pilots itself and NOTHING wrote
  // the y slots, so comparing them against the host's staging would read the previous hop's leftovers
  // and report them as a defect. The probe's question ("is what K2 reads equal to what the host would
  // have staged?") is what the byte-identical dump A/B answers for this route, so say WHICH route ran
  // and stop rather than print a number that measures nothing.
  if ((engine != nullptr) && engine->last_apply_read_lse()) {
    std::fprintf(stderr,
                 "[y_check] groups=%u routes=lse_direct (the y slots are NOT the reader on this route; "
                 "see OCUDU_CE_Y_DIRECT / ab_dumps.sh)\n",
                 nof_device_y_stage_last);
    return true;
  }

  unsigned nof_bad  = 0;
  unsigned nof_slot = 0;
  double   max_err  = 0.0;
  for (unsigned g = 0; g != nof_device_y_stage_last; ++g) {
    const metal::mmse_engine::pilots_scatter& s = device_y_stage_last[g];
    for (unsigned i_layer = 0; i_layer != s.nof_layers; ++i_layer) {
      for (unsigned b = 0; b != s.n_blk_slots; ++b) {
        const float* d = s.y + (static_cast<std::size_t>(i_layer) * s.n_blk_slots + b) * 2 * s.Ls;
        for (unsigned k = 0; k != s.Ls; ++k) {
          float er = 0.0F;
          float ei = 0.0F;
          if ((b < s.n_blk_real) && (k < s.nof_symb * s.npf)) {
            const unsigned i_symb = k / s.npf;
            const unsigned j      = k - i_symb * s.npf;
            // The device's y slots carry the DATA domain (it applies 1 / beta itself, see
            // pilots_stage::inv_beta), so the expectation is the scaled LS pilot.
            const cf_t v = ls_pilot(args, i_symb, i_layer, s.pilot_base + b * s.npf + j, /*scaled=*/true);
            er           = v.real();
            ei           = v.imag();
          }
          ++nof_slot;
          const double dr = static_cast<double>(d[2 * k]) - er;
          const double di = static_cast<double>(d[2 * k + 1]) - ei;
          const double e  = std::max(std::abs(dr), std::abs(di));
          if (e != 0.0) {
            if (nof_bad < 12) {
              std::fprintf(stderr,
                           "[y_check] group=%u layer=%u block=%u row=%u dev=(%g,%g) host=(%g,%g)\n",
                           g,
                           i_layer,
                           b,
                           k,
                           static_cast<double>(d[2 * k]),
                           static_cast<double>(d[2 * k + 1]),
                           static_cast<double>(er),
                           static_cast<double>(ei));
            }
            ++nof_bad;
          }
          max_err = std::max(max_err, e);
        }
      }
    }
  }
  std::fprintf(stderr,
               "[y_check] groups=%u slots=%u mismatched=%u max_abs=%.3e\n",
               nof_device_y_stage_last,
               nof_slot,
               nof_bad,
               max_err);
  return nof_bad == 0;
}

bool port_channel_estimator_metal_mmse_impl::record_device_y_stage(const fd_td_estimation_stage_args& args,
                                                                   unsigned                           gb_start,
                                                                   unsigned                           n_blk,
                                                                   unsigned                           b_prb,
                                                                   unsigned                           npt,
                                                                   unsigned                           L,
                                                                   unsigned                           sys_offset,
                                                                   const engine_strides&              st)
{
  // The gates, in the order in which they can fail. Every one of them falls back to the host
  // staging, which is the pre-glue-#2 behaviour and stays bit-for-bit equivalent, so a false here
  // is never a correctness risk - only a missed removal. Each one NAMES itself (batch S13-P1): this
  // is the stage the host then pays a read of the device's pilots and a write of gpu_y for, so
  // "the host staged y" has to say which gate sent it there.
  if (!device_y_enabled) {
    mmse_refusals::count(mmse_refusal::y_disabled);
    return false;
  }
  if (!device_ls_valid) {
    mmse_refusals::count(mmse_refusal::y_no_ls);
    return false;
  }
  if (!engine_ready || (engine == nullptr) || !engine->scatter_available()) {
    mmse_refusals::count(mmse_refusal::y_no_kernel);
    return false;
  }
  const unsigned nof_layers = args.dmrs_patterns.size();
  const auto&    hop_rb_mask =
      (args.hop == 0) ? args.dmrs_patterns.front().rb_mask : args.dmrs_patterns.front().rb_mask2;
  const unsigned comb = args.dmrs_patterns.front().re_pattern.count();
  // The HOP layout of gpu_ls_out, as K0-a built it: nof_prb * comb pilots per (symbol, layer).
  // K0-a refuses a geometry whose pilot count disagrees with the caller's, so this is the same
  // number it produced - but it is checked again rather than assumed, because a mismatch here
  // would read past the hop's pilots instead of failing.
  const unsigned nof_hop_pilots = hop_rb_mask.count() * comb;
  const unsigned npf            = b_prb * comb;
  if ((comb == 0) || (nof_hop_pilots == 0) || (nof_hop_pilots != args.nof_symbol_pilots) || (npf == 0) ||
      (npt == 0) || (npt > MAX_DMRS_SYMBOLS) || (nof_layers == 0) || (nof_layers > MAX_LAYERS) ||
      (n_blk == 0) || (st.n_blk == 0) || (st.L == 0) || (L == 0) || (L > MAX_BLOCK_PILOTS) ||
      (st.L > MAX_BLOCK_PILOTS) || (npt * npf > st.L)) {
    mmse_refusals::count(mmse_refusal::y_geometry);
    return false;
  }
  if (nof_device_y_stage >= device_y_stage.size()) {
    mmse_refusals::count(mmse_refusal::y_capacity);
    return false;
  }
  // The destination must fit the buffer the engine call binds: the group's systems start at
  // sys_offset and each carries st.n_blk block slots of 2 * st.L floats.
  const std::size_t y_floats =
      static_cast<std::size_t>(MAX_LAYERS) * max_blocks * 2 * MAX_BLOCK_PILOTS;
  if ((static_cast<std::size_t>(sys_offset) + nof_layers) * st.n_blk * 2 * st.L > y_floats) {
    mmse_refusals::count(mmse_refusal::y_capacity);
    return false;
  }

  metal::mmse_engine::pilots_scatter& s = device_y_stage[nof_device_y_stage];
  s                                     = {};
  s.lse                                 = gpu_ls_out;
  s.lse_bytes                           = k_ls_floats * sizeof(float);
  // The group's system offset goes into the POINTER, derived from the same (sys_offset, st) the
  // engine call derives its own y base from - so the writer and the reader cannot disagree about
  // which system they mean (the split-tail defect of S-7f-5l was exactly that, in the other
  // direction). run_async() binds this pointer as given and adds no offset of its own.
  s.y          = gpu_y + static_cast<std::size_t>(sys_offset) * st.n_blk * 2 * st.L;
  s.nof_layers = nof_layers;
  s.nof_symb   = npt;
  s.nof_pilots = nof_hop_pilots;
  s.npf        = npf;
  s.pilot_base = gb_start * comb;
  // The SLOT count and the FILLED count differ in exactly one place: a merged batch puts the edge
  // block into the standard group's slots, so its tail group has st.n_blk slots of which one is
  // real (n_blk == 1 there). The kernel zeroes the rest, which is what the host's memset of the
  // tail's y region does before staging it.
  s.n_blk_slots = st.n_blk;
  s.n_blk_real  = n_blk;
  s.Ls          = st.L;
  // The DM-RS to data scaling the host applies to the pilots it stages. The device reads
  // gpu_ls_out, which does NOT carry it (that is the received domain K0-a produces), so the kernel
  // applies it - one multiply per component, the same one the host's staging loop applies through
  // ls_pilot(..., /*scaled=*/true).
  s.inv_beta = 1.0F / args.beta_scaling;
  ++nof_device_y_stage;
  return true;
}

// TEMPORARY DIAGNOSTIC (OCUDU_CE_Y_HASH): the checksum of the y slots as the HOST staged them, kept
// from stage_engine_group() to the hop's completion so the same region can be summed again as the GPU
// left it. File scope rather than a member because it is a probe, not estimator state.
static double   ocudu_ce_y_hash_staged = 0.0;
static unsigned ocudu_ce_y_hash_len    = 0;

void port_channel_estimator_metal_mmse_impl::stage_engine_group(const fd_td_estimation_stage_args& args,
                                                                unsigned                           gb_start,
                                                                unsigned                           n_blk,
                                                                unsigned                           b_prb,
                                                                unsigned                           npt,
                                                                unsigned                           nout,
                                                                unsigned                           L,
                                                                unsigned                           sys_offset,
                                                                const engine_strides&              st,
                                                                bool                               matrix,
                                                                bool                               gpu_invert,
                                                                bool                               slots_filled,
                                                                bool                               pad_y_slots)
{
  const unsigned nof_layers = args.dmrs_patterns.size();
  // Pilots of one PRB, and the pilots this group carries per DM-RS symbol. The pilot view of a
  // (symbol, layer) is [prb][comb], one PRB after another, so the slice of block b starts at
  // (gb_start + b * b_prb) * comb: gb_start counts PRBs while b counts blocks of b_prb PRBs. Using
  // gb_start * npf instead (npf being the block's pilot count) reads the wrong pilots whenever the
  // group starts past PRB 0 AND carries more than one PRB - the edge block of a hop whose
  // allocation is not a multiple of the block size, which is where the air interface spent most of
  // its failed grants.
  const unsigned comb       = args.dmrs_patterns.front().re_pattern.count();
  const unsigned npf        = b_prb * comb;
  const unsigned Ls         = st.L;
  const unsigned Ns         = st.nout;
  ocudu_assert((L <= Ls) && (nout <= Ns), "Engine slot strides must cover the block geometry.");

  // A per system: K1 inverts it in place (gpu_invert), otherwise the CPU inverse is staged.
  //
  // There is exactly ONE gate here, and it means one thing: \c slots_filled - the device already
  // wrote A AND R_hp into these slots (K0-d), so the host has nothing left to write. It is NOT a
  // per-flag decision: A and R_hp are written TOGETHER or not at all. K1 only ever touches A, so a
  // "skip A but not R_hp" flag (the \c a_rhp_filled this used to take, driven by dev_inv_now) left
  // R_hp holding the previous hop's residue on the device-inversion path - 2916 of 27216 entries
  // valid, h 1440 of 8064, SINR -23 dB. The historical (working) shape is exactly this one: the
  // if/else selects A or A^-1, and everything else is unconditional.
  //
  // The pilot staging below is outside the gate: y/qy is the host's either way (the device build
  // knows the matrices, not the received pilots).
  // CROSSING (host -> device): the two buffers below are the engine's zero-copy staging slots for A
  // and R_hp, which the weights and K1 kernels read. When the device built them (K0-d) this loop does
  // not run at all; when it does - a knob, or a geometry K0-d refused - the host hands its own
  // matrices back into device memory, which is the write half of a `dev -> host -> dev` round trip and
  // was the last write site with no count (S13-P1 blind spot 1). Counted per system, with the bytes
  // the two copies actually move.
  uint64_t arhp_bytes = 0;
  for (unsigned sys = 0; !slots_filled && (sys != nof_layers); ++sys) {
    float* a_slot = gpu_a + static_cast<std::size_t>(sys_offset + sys) * Ls * Ls;
    arhp_bytes += (static_cast<uint64_t>(Ls) * Ls + static_cast<uint64_t>(Ns) * Ls) * sizeof(float);
    if (gpu_invert) {
      if (Ls == L) {
        std::memcpy(a_slot, w_r_pp.data(), static_cast<std::size_t>(L) * L * sizeof(float));
      } else {
        // Oversized slot: pad A to blockdiag(A, I). K1 then inverts one invertible Ls x Ls system
        // and W = [R_hp | 0] . blockdiag(A^-1, I) = [R_hp . A^-1 | 0]: the pad columns of W are
        // exactly zero, so h = W . y keeps the values of the unpadded system.
        std::memset(a_slot, 0, static_cast<std::size_t>(Ls) * Ls * sizeof(float));
        for (unsigned r = 0; r != L; ++r) {
          std::memcpy(a_slot + static_cast<std::size_t>(r) * Ls,
                      w_r_pp.data() + static_cast<std::size_t>(r) * L,
                      static_cast<std::size_t>(L) * sizeof(float));
        }
        for (unsigned k = L; k != Ls; ++k) {
          a_slot[static_cast<std::size_t>(k) * Ls + k] = 1.0F;
        }
      }
    } else {
      std::array<float, 2 * MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS> gj;
      std::fill(gj.begin(), gj.end(), 0.0F);
      for (unsigned r = 0; r != L; ++r) {
        for (unsigned c = 0; c != L; ++c) {
          gj[r * 2 * L + c] = w_r_pp[r * L + c];
        }
        gj[r * 2 * L + L + r] = 1.0F;
      }
      gauss_jordan_invert(span<float>(gj.data(), 2 * L * L), L);
      // The pad region stays zero: the pad columns of W are R_hp_pad . A^-1 = 0 either way, and
      // the nn kernels require exact zeros there.
      std::memset(a_slot, 0, static_cast<std::size_t>(Ls) * Ls * sizeof(float));
      for (unsigned r = 0; r != L; ++r) {
        std::memcpy(a_slot + static_cast<std::size_t>(r) * Ls,
                    &gj[static_cast<std::size_t>(r) * 2 * L + L],
                    static_cast<std::size_t>(L) * sizeof(float));
      }
    }

    // R_hp: real values in rows o < nout and columns k < L, zero everywhere else (the pad rows and
    // columns of an oversized slot are what keeps the pad columns of W zero).
    float* rp_slot = gpu_r_hp + static_cast<std::size_t>(sys_offset + sys) * Ns * Ls;
    for (unsigned o = 0; o != Ns; ++o) {
      float* row = rp_slot + static_cast<std::size_t>(o) * Ls;
      if (o < nout) {
        std::memcpy(row,
                    w_r_hp.data() + static_cast<std::size_t>(o) * L,
                    static_cast<std::size_t>(L) * sizeof(float));
        if (Ls > L) {
          std::memset(row + L, 0, static_cast<std::size_t>(Ls - L) * sizeof(float));
        }
      } else {
        std::memset(row, 0, static_cast<std::size_t>(Ls) * sizeof(float));
      }
    }
  }
  if (arhp_bytes != 0) {
    // Only counted when this really is a device lane: on a host-built grid (a unit test, or a CPU
    // pipeline that happens to run the Metal backend) the grid and these buffers are the host's own
    // memory and no data crosses - the same rule the received-pilot staging site follows.
    if (args.grid.get_device_view().is_valid()) {
      phy_pipeline_crossings::count_host_write_site("ce: A/R_hp staged (host)", arhp_bytes);
    }
  }

  // Pilot vectors of all layers and blocks [gb_start, gb_start + n_blk).
  // Matrix flavor: quad-interleaved qy [layer][nquads][Ls][8] (cols = 2*(b%4)+{re,im}; pad rows
  // k >= L and the tail-quad columns of non-existent blocks zeroed). Legacy: per-block
  // real/imag interleaved y [layer][n_blk][2*Ls].
  if (matrix) {
    const unsigned nquads = (n_blk + 3u) / 4u;
    const unsigned n_tail = n_blk & 3u;
    for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
      for (unsigned quad = 0; quad != nquads; ++quad) {
        float* qbase = gpu_qy + ((static_cast<std::size_t>(sys_offset + i_layer) * nquads + quad) * Ls) * 8;
        if (quad + 1 == nquads && n_tail != 0) {
          // Tail quad: full clear (missing-block columns and pad rows in one memset).
          std::memset(qbase, 0, static_cast<std::size_t>(Ls) * 8 * sizeof(float));
        } else if (Ls > L) {
          // Full quad: only the pad rows k in [L, Ls) are not written by the pack.
          std::memset(qbase + static_cast<std::size_t>(L) * 8,
                      0,
                      static_cast<std::size_t>(Ls - L) * 8 * sizeof(float));
        }
      }
      for (unsigned b = 0; b != n_blk; ++b) {
        const unsigned quad = b / 4u;
        const unsigned bl   = b % 4u;
        float* qp = gpu_qy + ((static_cast<std::size_t>(sys_offset + i_layer) * nquads + quad) * Ls) * 8 + 2 * bl;
        for (unsigned i_symbol = 0; i_symbol != npt; ++i_symbol) {
          const unsigned base = (gb_start + b * b_prb) * comb;
          for (unsigned j = 0; j != npf; ++j) {
            const cf_t v                     = ls_pilot(args, i_symbol, i_layer, base + j, /*scaled=*/true);
            qp[(i_symbol * npf + j) * 8]     = v.real();
            qp[(i_symbol * npf + j) * 8 + 1] = v.imag();
          }
        }
      }
    }
    // The matrix flavor's qy packing is the same crossing as the legacy y staging above (it is the
    // same loop, into a quad-interleaved layout): only the metal_nn_mmse backend takes it, so it is
    // counted with its own site rather than folded into the other one.
    if (device_ls_valid && args.grid.get_device_view().is_valid()) {
      phy_pipeline_crossings::count_host_read_site(
          "ce: qy staged from the device LSE", static_cast<uint64_t>(nof_layers) * n_blk * L * sizeof(cf_t));
      phy_pipeline_crossings::count_host_write_site(
          "ce: qy staged (host)", static_cast<uint64_t>(nof_layers) * n_blk * L * sizeof(cf_t));
    }
  } else {
    // Glue #2 (S-7f-5u): the DEVICE is the writer of these slots whenever it can be - it re-indexes
    // the pilots K0-a already produced into exactly this layout, inside the command buffer whose
    // weights read them, so nothing is copied through the host at all. record_device_y_stage()
    // answers for the whole decision (device LSE valid, kernel present, knob, geometry) and is the
    // reason the loop below is skipped; the loop itself is the fallback and must keep producing
    // byte-identical values, because OCUDU_CE_DEV_Y=0 selects it as the A/B.
    if (record_device_y_stage(args, gb_start, n_blk, b_prb, npt, L, sys_offset, st)) {
      // Glue #2 took this group's y: the device's pilot scatter writes it, and that kernel also
      // zeroes every slot above n_blk_real and every row above nof_symb * npf. This group's pad
      // region is therefore the device's to clear, and the host clears nothing.
      //
      // \warning THE CLAIM ABOVE IS NOT ESTABLISHED, and the default does not rely on it. The scatter
      //          kernel zeroes slot b for b in [n_blk_real, n_blk_slots), where n_blk_slots is the
      //          descriptor's field (st.n_blk) - NOT necessarily the slot count the APPLY kernel
      //          strides over, which is also st.n_blk but derived through the caller's own n_blk
      //          argument. If the two ever disagree for the merged tail group, the scatter leaves
      //          exactly the region the host's memset used to clear, and nothing zeroes it. The
      //          27-capture corpus cannot see the difference (measured: byte-identical either way),
      //          which means it does not cover the shape where the two can differ - so "the gate
      //          passed" is NOT evidence for this branch. See host_clears_y_pads() below.
    } else {
      if (pad_y_slots) {
        // CROSSING (host -> device): gpu_y is the engine's zero-copy y staging buffer, which the
        // apply kernel reads. Clearing this group's pad slots is geometry rather than matrix data,
        // but it is still the host writing memory the GPU consumes. Only reached when the host
        // stages y itself (record_device_y_stage() above returned false).
        //
        // The extent is derived HERE, from the same st.n_blk / st.L the staging loop and the apply
        // kernel use - not passed in. The caller's equivalent expression is written in the other
        // convention (n_std_blocks / L_std) and the two are only equal while st.n_blk == n_std_blocks
        // and st.L == L_std; taking the caller's number would leave this write and its own base
        // pointer measuring the region in different units if that ever stopped holding.
        const std::size_t pad_floats = static_cast<std::size_t>(nof_layers) * (st.n_blk - n_blk) *
                                       2 * st.L;
        if (pad_floats != 0) {
          phy_pipeline_crossings::count_host_write_site("ce: y pad rows cleared (host)", pad_floats * sizeof(float));
          std::memset(gpu_y + static_cast<std::size_t>(nof_layers) * st.n_blk * 2 * st.L,
                      0,
                      pad_floats * sizeof(float));
        }
      }
      // CROSSING (device -> host -> device): this loop is the host's y fallback (S13-P1 blind spot 3).
      // Every pilot comes out of ls_pilot(), i.e. out of the DEVICE's least-squares buffer when the
      // device built them, and goes straight into gpu_y, which the apply kernel reads. Neither leg had
      // a count: the read is a "host TAKING device-produced data away" and the write is "handing
      // device-derived data back". Counted only when the source really is the device (device_ls_valid)
      // and the destination really is a device lane (the grid's device view), so the CPU pipelines and
      // the unit tests keep reading their own memory at no cost to the contract.
      const bool y_from_device = device_ls_valid && args.grid.get_device_view().is_valid();
      uint64_t   y_read_bytes  = 0;
      uint64_t   y_write_bytes = 0;
      for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
        for (unsigned b = 0; b != n_blk; ++b) {
          float* yp = gpu_y + (static_cast<std::size_t>(sys_offset + i_layer) * st.n_blk + b) * 2 * Ls;
          // Pad rows k in [L, Ls) stay zero: their weights are exactly zero, but a non-finite value
          // left there would reach h through 0 * inf = NaN.
          if (Ls > L) {
            y_write_bytes += static_cast<uint64_t>(Ls - L) * 2 * sizeof(float);
            std::memset(yp + 2 * L, 0, static_cast<std::size_t>(Ls - L) * 2 * sizeof(float));
          }
          for (unsigned i_symbol = 0; i_symbol != npt; ++i_symbol) {
            const unsigned base = (gb_start + b * b_prb) * comb;
            for (unsigned j = 0; j != npf; ++j) {
              const cf_t v                     = ls_pilot(args, i_symbol, i_layer, base + j, /*scaled=*/true);
              yp[2 * (i_symbol * npf + j)]     = v.real();
              yp[2 * (i_symbol * npf + j) + 1] = v.imag();
            }
          }
          y_read_bytes += static_cast<uint64_t>(npt) * npf * sizeof(cf_t);
          y_write_bytes += static_cast<uint64_t>(npt) * npf * sizeof(cf_t);
        }
      }
      if (y_from_device) {
        phy_pipeline_crossings::count_host_read_site("ce: y staged from the device LSE", y_read_bytes);
        phy_pipeline_crossings::count_host_write_site("ce: y staged (host)", y_write_bytes);
      }
      // TEMPORARY DIAGNOSTIC (OCUDU_CE_Y_HASH): a checksum of the y slots as the HOST left them, kept
      // until the hop's completion and compared there with the same region as the GPU left it. y is
      // the one input of h = W . y whose producer is the host, so it is the one that can be checked
      // against a known value; A^-1, R_hp and W have all been compared already and agree, and the
      // published h still moves on the polluted realization, so "something rewrote y between the
      // staging and the apply kernel" is the last hypothesis the comparison set leaves open.
      {
        const unsigned len = nof_layers * st.n_blk * 2 * st.L;
        double         acc = 0.0;
        for (unsigned i = 0; i != len; ++i) {
          acc += static_cast<double>(gpu_y[i]) * static_cast<double>(i + 1);
        }
        ocudu_ce_y_hash_staged = acc;
        ocudu_ce_y_hash_len    = len;
      }
    }
  }
}

bool port_channel_estimator_metal_mmse_impl::engine_run(const metal::mmse_engine::corr_stage* corr,
                                                        unsigned nout,
                                                        unsigned L,
                                                        unsigned nof_systems,
                                                        unsigned nof_blocks,
                                                        bool     matrix,
                                                        bool     gpu_invert,
                                                        const metal::mmse_engine::reformat_stage* reformat,
                                                        bool     defer,
                                                        const engine_strides& st,
                                                        unsigned sys_offset,
                                                        const metal::mmse_engine::corr_stage* corr_edge)
{
  // The engine addresses the systems of a batch from the BASE of each staging buffer, while the
  // caller stages them (stage_engine_group()) and unpacks them (unpack_engine_group()) at
  // `sys_offset` - a batch tucked into the slots AFTER another one, which is what the split form's
  // tail block is (sys_offset = nof_layers). Handing the engine the base pointers made it read and
  // write systems [0, nof_systems) instead of [sys_offset, sys_offset + nof_systems): the tail was
  // computed from the standard group's slots, its results landed in the wrong h slots, and the
  // unpack then read stale data. That is the defect the channel-estimator unit test's Test 11
  // (merged vs split) has been reporting all along.
  float* a_slot = gpu_a + static_cast<std::size_t>(sys_offset) * st.L * st.L;
  float* r_slot = gpu_r_hp + static_cast<std::size_t>(sys_offset) * st.nout * st.L;
  float* w_slot = gpu_w + static_cast<std::size_t>(sys_offset) * st.nout * st.L;
  float* y_slot = gpu_y + static_cast<std::size_t>(sys_offset) * st.n_blk * 2 * st.L;
  float* h_slot = gpu_h + static_cast<std::size_t>(sys_offset) * st.n_blk * 2 * st.nout;
  float* q_slot = gpu_qy + static_cast<std::size_t>(sys_offset) * ((nof_blocks + 3u) / 4u) * st.L * 8;
  // Weight (W = R_hp . A^-1) + apply (h = W . y) in ONE engine command buffer, with the inversion
  // (K1) prepended in the same buffer when the A slots hold A itself, and the equalizer's
  // per-symbol estimates (K3) appended to the same buffer when the caller asked for them. The
  // engine return value is checked (S-1 audit fix): on failure the caller falls back to the CPU
  // reference math for these blocks instead of unpacking stale gpu_h contents.
  // Safety net (run_engine_blocks() has to do this before its staging): a batch may not be left
  // outstanding while another one is submitted, because they share the gpu_h staging buffer.
  if (nof_pending_unpacks != 0) {
    (void)complete_fd_td_estimation_stage();
  }

  // Glue #2: the y descriptors stage_engine_group() recorded while staging this batch. They are
  // CONSUMED here - the count is cleared before the call, so a failure cannot leave them to be
  // encoded into a later batch (whose slots they do not describe), and a hop that stages nothing
  // cannot inherit them. The matrix flavor never records any (qy is still host-packed, by design).
  const metal::mmse_engine::pilots_scatter* y_scatter   = device_y_stage.data();
  const unsigned                            nof_y_scatter = nof_device_y_stage;
  nof_device_y_stage                                    = 0;
  // Keep a copy for the OCUDU_CE_Y_CHECK probe (see probe_device_y_stage()): the descriptors are
  // the only record of what the device was told to write, and the batch may be deferred.
  device_y_stage_last      = device_y_stage;
  nof_device_y_stage_last  = nof_y_scatter;

  // Two flavors, selected by WHERE A IS INVERTED - not by which entry point happens to exist:
  //   gpu_invert: the slots hold A, and K1 (plus the correlation prefix, when corr is given) runs in
  //               THIS command buffer, before the weights. This is the form the full-GPU-path goal
  //               asks for, and it is the default.
  //   otherwise:  the caller already staged A^-1 (host Gauss-Jordan), so the weights read it as is.
  // The matrix (nn) flavor is the only structurally different one.
  // TEMPORARY experiment: OCUDU_CE_INVERT_FIRST=1 inverts A with the ENGINE'S OWN standalone
  // entry point (mmse_engine::invert(), its own command buffer - the path k1_check has always
  // used successfully) right before the weights call, instead of leaving K1 inside that call's
  // buffer. Isolates "K1 does not work" from "K1 does not work INSIDE run_async()'s buffer".
  if (gpu_invert && (std::getenv("OCUDU_CE_INVERT_FIRST") != nullptr)) {
    if (!engine->invert(gpu_a, L, nof_systems)) {
      logger.error("[mmse_ce] standalone invert() failed (L={}, systems={})", L, nof_systems);
    }
  }
  const bool k1_inline = gpu_invert && (std::getenv("OCUDU_CE_INVERT_FIRST") == nullptr);
  // A1 (dev doc 6.169): when the matrices for THIS geometry are already in the persistent slots, the whole
  // correlation + inversion + weights prefix is skipped and only the apply step runs - h = W . y with the W
  // the previous hop's kernels left in gpu_w. The hit path uses mmse_engine::apply(), which had no caller
  // until now: it is exactly "K2 alone", the third stage of the fused pipeline.
  //
  // The key is the GEOMETRY plus the two statistics that shape the correlations. sigma2 is deliberately NOT
  // in the key: it is the noise LEVEL, a slow variable, and it enters only A's diagonal - reusing it is the
  // trade this change is (its spread is printed by [ce_sigma2] so the cost is a reading, not an assumption).
  bool cache_hit = false;
  {
    mmse_matrix_cache& mc = matrix_cache();
    // Sampled in correlation_stage(), where the real loading is known (see the note there).
    const float sigma2_now = (corr != nullptr) ? corr->sigma2 : 0.0F;
    const bool usable = matrix_cache_enabled() && !matrix && (corr != nullptr) && (nof_y_scatter == 0);
    const bool same =
        mc.valid && (mc.L == L) && (mc.nout == nout) && (mc.nof_systems == nof_systems) &&
        (mc.nof_blocks == nof_blocks) && (mc.l_key == corr->l) && (mc.npf == corr->npf) &&
        (mc.ncomb == corr->ncomb) && (mc.nf == corr->nf) && (mc.a_stride == corr->a_l_stride) &&
        (mc.r_stride == corr->r_stride) && (mc.fd_hz == corr->fd_hz) && (mc.tau_rms_s == corr->tau_rms_s) &&
        (mc.ts == corr->ts) && (mc.scs_hz == corr->scs_hz);
    // OCUDU_CE_CACHE_DEBUG prints the key comparison once per hop. It earned its place: it is how the
    // offline test showed that the geometry is CONSTANT across hops (L/nout/systems/blocks identical) while
    // `usable` was false - i.e. that the cache was not missing, it was NOT APPLICABLE on that route, because
    // the unit test reaches the engine through run_weights_only()/run(), which carry no corr_stage at all
    // (dev doc 6.170). The air route is the one this cache is for.
    if (std::getenv("OCUDU_CE_CACHE_DEBUG") != nullptr) {
      std::fprintf(stderr,
                   "[ce_cache_dbg] usable=%d valid=%d same=%d | L=%u/%u nout=%u/%u sys=%u/%u blk=%u/%u "
                   "y_scatter=%u matrix=%d\n",
                   usable ? 1 : 0,
                   mc.valid ? 1 : 0,
                   same ? 1 : 0,
                   L,
                   mc.L,
                   nout,
                   mc.nout,
                   nof_systems,
                   mc.nof_systems,
                   nof_blocks,
                   mc.nof_blocks,
                   nof_y_scatter,
                   matrix ? 1 : 0);
    }
    if (usable && same) {
      cache_hit = true;
      ++mc.hits;
    } else if (usable) {
      ++mc.misses;
      mc.valid      = true;
      mc.L          = L;
      mc.nout       = nout;
      mc.nof_systems = nof_systems;
      mc.nof_blocks = nof_blocks;
      mc.l_key      = corr->l;
      mc.npf        = corr->npf;
      mc.ncomb      = corr->ncomb;
      mc.nf         = corr->nf;
      mc.a_stride   = corr->a_l_stride;
      mc.r_stride   = corr->r_stride;
      mc.fd_hz      = corr->fd_hz;
      mc.tau_rms_s  = corr->tau_rms_s;
      mc.ts         = corr->ts;
      mc.scs_hz     = corr->scs_hz;
      mc.sigma2     = sigma2_now;
    }
  }
  const bool engine_ok = cache_hit
                             ? engine->apply(w_slot, y_slot, h_slot, nout, L, nof_systems, nof_blocks)
                             :
      matrix ? engine->run_nn(a_slot, r_slot, w_slot, q_slot, h_slot, nout, L, nof_systems, nof_blocks)
             : (k1_inline
                    ? (defer ? engine->run_async(a_slot,
                                                 r_slot,
                                                 w_slot,
                                                 y_slot,
                                                 h_slot,
                                                 nout,
                                                 L,
                                                 nof_systems,
                                                 nof_blocks,
                                                 reformat,
                                                 corr,
                                                 y_scatter,
                                                 nof_y_scatter,
                                                 corr_edge)
                             : engine->run(a_slot,
                                           r_slot,
                                           w_slot,
                                           y_slot,
                                           h_slot,
                                           nout,
                                           L,
                                           nof_systems,
                                           nof_blocks,
                                           reformat,
                                           y_scatter,
                                           nof_y_scatter))
                    : (defer ? engine->run_weights_only_async(a_slot,
                                                              r_slot,
                                                              w_slot,
                                                              y_slot,
                                                              h_slot,
                                                              nout,
                                                              L,
                                                              nof_systems,
                                                              nof_blocks,
                                                              reformat,
                                                              corr,
                                                              y_scatter,
                                                              nof_y_scatter)
                             : engine->run_weights_only(a_slot,
                                                        r_slot,
                                                        w_slot,
                                                        y_slot,
                                                        h_slot,
                                                        nout,
                                                        L,
                                                        nof_systems,
                                                        nof_blocks,
                                                        reformat,
                                                        corr,
                                                        y_scatter,
                                                        nof_y_scatter)));
  if (!engine_ok) {
    logger.error("[mmse_ce] engine call failed (systems={} blocks={} nout={} L={} matrix={}): falling back to the "
                 "CPU path for these blocks",
                 nof_systems,
                 nof_blocks,
                 nout,
                 L,
                 matrix ? 1 : 0);
  }
  return engine_ok;
}

unsigned port_channel_estimator_metal_mmse_impl::stage_re_masks(const fd_td_estimation_stage_args& args,
                                                                unsigned                           nof_prb,
                                                                unsigned                           first_prb)
{
  const auto& hop_rb_mask = (args.hop == 0) ? args.dmrs_patterns.front().rb_mask : args.dmrs_patterns.front().rb_mask2;

  // The destination index is arithmetic (see ocudu_mmse_reformat.metal), which requires a
  // contiguous allocation: every PRB then contributes the same data REs. A non-contiguous
  // allocation simply does not get device estimates - the consumer falls back to the host gather.
  if ((hop_rb_mask.find_highest() + 1 - first_prb) != nof_prb) {
    return 0;
  }

  // DM-RS resource elements of one PRB: the union over the layers' RE patterns. For the type-1
  // pattern these are the per-layer combs, so the union is exactly the comb set that the
  // demodulator's CDM group count selects for the DM-RS symbols.
  unsigned dmrs_re_bits = 0;
  for (const auto& pattern : args.dmrs_patterns) {
    pattern.re_pattern.for_each(0, pattern.re_pattern.size(), [&](unsigned pos) {
      dmrs_re_bits |= 1u << (pos % NOF_SUBCARRIERS_PER_RB);
    });
  }
  const unsigned dmrs_per_prb = static_cast<unsigned>(__builtin_popcount(dmrs_re_bits));

  // DM-RS symbols of the slot (all layers of a PUSCH share them).
  const auto& slot_dmrs = args.dmrs_patterns.front().symbols;
  unsigned    dmrs_sym_bits = 0;
  for (unsigned sym = 0; sym != MAX_NSYMB_PER_SLOT; ++sym) {
    dmrs_sym_bits |= (slot_dmrs.test(sym) ? 1u : 0u) << sym;
  }

  // Size and per-symbol offsets: a DM-RS symbol contributes the data REs of its comb, the others
  // all twelve.
  unsigned total = 0;
  for (unsigned sym = 0; sym != MAX_NSYMB_PER_SLOT; ++sym) {
    re_offsets[sym] = total;
    const unsigned drpp = slot_dmrs.test(sym) ? (NOF_SUBCARRIERS_PER_RB - dmrs_per_prb) : NOF_SUBCARRIERS_PER_RB;
    total += nof_prb * drpp;
  }
  re_offsets[MAX_NSYMB_PER_SLOT] = total;

  gpu_ce_drpp          = NOF_SUBCARRIERS_PER_RB;
  gpu_ce_drpp_dmrs     = NOF_SUBCARRIERS_PER_RB - dmrs_per_prb;
  gpu_ce_dmrs_re_bits  = dmrs_re_bits;
  gpu_ce_dmrs_sym_bits = dmrs_sym_bits;

  // \note The per-layer pilot combs K5 needs are NOT built here. This function early-returns 0 for a
  //       hop whose allocation is not contiguous, and the combs do not depend on that geometry at
  //       all - they are a property of the DM-RS pattern. Building them on this path is exactly the
  //       mistake that made the first K5 run reduce over an empty mask; they are derived in
  //       apply_fd_td_estimation_stage() instead, on every path.

  return total;
}

void port_channel_estimator_metal_mmse_impl::unpack_engine_group(unsigned              gb_start,
                                                                 unsigned              n_blk,
                                                                 unsigned              b_prb,
                                                                 unsigned              nout,
                                                                 unsigned              nof_layers,
                                                                 unsigned              sys_offset,
                                                                 const engine_strides& st,
                                                                 bool                  all_symbols) const
{
  const unsigned nf = b_prb * NOF_SUBCARRIERS_PER_RB;
  // gb_start counts PRBs while b counts blocks of b_prb PRBs, so block b starts at subcarrier
  // (gb_start + b * b_prb) * 12. Using (gb_start + b) * nf instead (nf being the block's
  // subcarriers) is right only while gb_start is zero or a block is one PRB wide, and it lands
  // past the end of the grid for the edge block of a hop that is not a multiple of the block
  // size - the same mistake the pilot staging had, in the host half of the estimator.
  // Only the symbols a consumer asked for: the hop statistics read the DM-RS ones, and the rest of
  // the grid is materialized on demand by materialize_host_grid(). Unpacking all fourteen symbols
  // eagerly was most of this function's cost, for a host copy the air path never reads.
  const unsigned nof_unpack_symbols = all_symbols ? MAX_NSYMB_PER_SLOT : unpack_npt;
  // CROSSING (device -> host): gpu_h is what the ENGINE produced on the device, and the two loops
  // below read it back through that mapping to fill the host grid. It is the estimator's own output,
  // not a scalar, so it was never one of host_reads_device_scalars()' four sites - and it happens on
  // EVERY hop of the lane route, because the hop statistics are computed on the host from these
  // estimates. Counted once per call with the element count: a caller that narrows all_symbols()
  // narrows the count with it.
  //
  // \note This is why the contract's crossing line is NOT a statement about the whole estimator, let
  //       alone the whole lane: it is a statement about the sites that call count_host_read(), and
  //       this one reaches further than any of them.
  // NAMED since S13-P1 (it was the one unnamed read left in the estimator): the replay tool forces
  // the host grid to dump it, and a hop with OCUDU_CE_HOST_GRID=1 pays it on air too.
  phy_pipeline_crossings::count_host_read_site("ce: host grid materialized from the device",
                                               static_cast<uint64_t>(nof_layers) * n_blk *
                                                   nof_unpack_symbols * nf * 2 * sizeof(float));
  for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
    for (unsigned b = 0; b != n_blk; ++b) {
      // Slot addressing uses the BATCH strides: they may exceed the block geometry (the merged
      // tail system keeps the standard Ls/Ns/n_blk slots while its own block is narrower), and
      // reading it with the block geometry silently unpacks the wrong rows.
      const float* hp = gpu_h + (static_cast<std::size_t>(sys_offset + i_layer) * st.n_blk + b) * 2 * st.nout;
      for (unsigned i = 0; i != nof_unpack_symbols; ++i) {
        const unsigned sym = all_symbols ? i : unpack_dmrs_sym[i];
        span<cf_t>     dst = grid_est.get_slice(i_layer * MAX_NSYMB_PER_SLOT + sym)
                             .subspan(static_cast<std::size_t>(gb_start + b * b_prb) * NOF_SUBCARRIERS_PER_RB, nf);
        for (unsigned sc = 0; sc != nf; ++sc) {
          dst[sc] = {hp[2 * (sym * nf + sc)], hp[2 * (sym * nf + sc) + 1]};
        }
      }
    }
  }
}

void port_channel_estimator_metal_mmse_impl::materialize_host_grid() const
{
  if (!host_grid_pending) {
    return;
  }
  host_grid_pending = false;
  for (unsigned i = 0; i != nof_host_unpacks; ++i) {
    const pending_unpack& u = host_unpacks[i];
    unpack_engine_group(
        u.gb_start, u.n_blk, u.b_prb, u.nout, u.nof_layers, u.sys_offset, u.st, /*all_symbols=*/true);
  }

  // Depth-3 neural refinement, when the AI arm bound a model (see set_ai_refinement). This is the one place the
  // host grid is completed,
  // and get_symbol_ch_estimate() serves out of it, so refining here reaches the equaliser and the
  // hop statistics with nothing else in the receive path having to know about the network.
  //
  // It is deliberately AFTER the unpacks and BEFORE any consumer runs: refining a partial grid
  // would mix refined and unrefined symbols, and the callers that reach this through
  // materialize_host_grid() all read the grid afterwards.
  refine_host_grid();
}

// ---- Neural refinement of the host grid (bound by the AI depth-3 arm) ---------------------------
//
// DEPTH-1 VARIANT, NOT DEPTH 3. The depth-3 contract this workstream designs is ONE network from the
// time-frequency grid to pre-descrambling LLRs, with channel estimation, equalisation and demapping all inside
// it (llr_ai_detection_design_and_implementation.md sections 1.0 and 0/I4). The refinement below instead
// consumes this estimator's own estimate and rewrites it, leaving the classical equaliser and demapper in
// place - so an intermediate channel estimate sits on the path, which is the lossy bottleneck I4 warns about.
// Kept as the ablation arm that measures what the joint network buys over refining the classical estimate;
// section 12 of that document carries the deviation and the re-plan.
//
// The model and every number below come from the training run in
// doc_chinese/llr_ai_detection/work_tmp/data/final/, and the conventions are the ones the training
// pipeline established. Each of them is a way the integration can silently produce garbage, so
// they are stated rather than left to the reader:
//
//   * LAYOUT. The window is [subcarrier][symbol][re,im] fp32 - the layout
//     `ocudu_coreml_nn_engine` wraps zero-copy and the layout the deployed model was trained in.
//     The dataset's own on-disk layout is the transpose of this, and reading one as the other
//     mixes real and imaginary parts.
//   * SCALE. Training divided BOTH sides by the target's per-sample RMS, so the model expects an
//     input whose RMS over the active region is kRefinerInputRms (measured on the training set:
//     0.7105). The chain's estimate is not at that scale, and HELENA's record is explicit that
//     skipping this step broke the attach (the model amplified a weak input 2.2x and 45 of 45
//     decodes failed). The factor is applied before the prediction and undone after.
//   * WINDOW. The model is 612 subcarriers wide (51 PRB) while an allocation can be narrower. The
//     active region is placed at the START of the window rather than at its true frequency offset,
//     because that is the only part of the window the model ever saw populated during training;
//     placing it at an offset would put real data where the model saw zeros. The output is written
//     back to the same slots it was read from.

namespace {

/// RMS the model expects over the active region (measured, see above).
constexpr float kRefinerInputRms = 0.7105F;

/// Window width in subcarriers: the model's trained width.
constexpr unsigned kRefinerWidth = 612;

/// rief Whether to print a line per refined hop (OCUDU_CE_REFINER_VERBOSE).
///
/// Off by default: a line per hop would flood a live run. The per-hop COUNTERS are always kept, so
/// an offline harness can assert the feature ran without turning logging on.
bool refiner_verbose()
{
  static const bool on = (std::getenv("OCUDU_CE_REFINER_VERBOSE") != nullptr);
  return on;
}

/// \brief Prints \p message once per process, with this path's tag.
///
/// The processor builds one estimator per concurrent dependency (seven on this machine), so a line reported
/// unconditionally would appear seven times and read as seven problems. Reporting ONCE is what makes it
/// something an operator can act on, and its content is what says whether the AI arm will compute.
void refiner_report_once(const std::string& message)
{
  static std::mutex            once_mutex;
  static std::set<std::string> reported;
  std::lock_guard<std::mutex>  lock(once_mutex);
  if (!reported.insert(message).second) {
    return;
  }
  std::fprintf(stderr, "[ce_refiner] %s\n", message.c_str());
}

/// Symbols in the window: a normal-CP slot.
constexpr unsigned kRefinerSymbols = MAX_NSYMB_PER_SLOT;

} // namespace

std::atomic<uint64_t>& port_channel_estimator_metal_mmse_impl::refiner_hops()
{
  static std::atomic<uint64_t> v{0};
  return v;
}

std::atomic<uint64_t>& port_channel_estimator_metal_mmse_impl::refiner_skips()
{
  static std::atomic<uint64_t> v{0};
  return v;
}

bool port_channel_estimator_metal_mmse_impl::set_ai_refinement(bool claimed, const std::string& model)
{
  // The arm owns the DECISION, the estimator owns the REFINEMENT. That split is deliberate: the unit's output
  // contract is dmrs_pusch_estimator_results, which only the estimator implements, so nothing but "you are on
  // the AI arm" can cross the seam. See port_channel_estimator::set_ai_refinement.
  refiner_engine.reset();
  refiner_active     = false;
  refiner_model_path = claimed ? model : std::string();

  if (!claimed) {
    return false;
  }
  if (model.empty()) {
    // Once, not once per estimator: the processor builds one estimator per concurrent dependency, and the same
    // reason printed seven times reads as seven problems.
    refiner_report_once("ai arm selected but NO MODEL is bound (expert_phy --pusch_receiver_backend ai needs a "
                        "compiled model path); falling back to the classical estimate");
    return false;
  }

  auto nn = std::make_shared<metal::coreml_nn_engine>();
  if (!nn->init(model.c_str())) {
    // Reported here rather than by the caller, because the caller would otherwise have to distinguish "the file
    // is missing" from "the arm was never selected" with less information than this has.
    refiner_report_once("model '" + model +
                        "' failed to load (a COMPILED .mlmodelc is required, not .mlpackage); falling back to "
                        "the classical estimate");
    return false;
  }

  refiner_in.assign(kRefinerWidth * kRefinerSymbols * 2, 0.0F);
  refiner_out.assign(kRefinerWidth * kRefinerSymbols * 2, 0.0F);

  // The FIRST Core ML prediction compiles the program (~15 ms). Done here, at construction, so it is off the
  // first hop's critical path -- the same reason HELENA warms up in its constructor.
  if (!nn->predict(refiner_in.data(), refiner_out.data(), kRefinerWidth)) {
    refiner_report_once("warm-up prediction failed; falling back to the classical estimate");
    return false;
  }

  refiner_engine = std::move(nn);
  refiner_active = true;
  refiner_report_once("AI arm BOUND: model " + model + ", " + std::to_string(kRefinerWidth) +
                      " subcarriers, warm-up done. The refinement runs on the HOST grid; a reception whose "
                      "equaliser reads the DEVICE estimate does not consume it.");
  return true;
}

void port_channel_estimator_metal_mmse_impl::refine_host_grid() const
{
  if (!refiner_active || (refiner_engine == nullptr)) {
    return;
  }
  metal::coreml_nn_engine* nn = refiner_engine.get();

  // The window is fixed; a wider allocation than the model was trained for is not supported, and
  // saying so once is better than refining half of it.
  const unsigned nof_subc = grid_est.get_slice(0).size();
  if ((nof_subc == 0) || (nof_subc > kRefinerWidth)) {
    refiner_verbose() &&
        std::fprintf(stderr, "[ce_refiner] skipped: width %u outside (0, %u]\n", nof_subc, kRefinerWidth);
    refiner_skips().fetch_add(1, std::memory_order_relaxed);
    return;
  }

  const unsigned nof_layers = grid_est.get_nof_slices() / MAX_NSYMB_PER_SLOT;
  const unsigned active_len = nof_subc * kRefinerSymbols * 2;


  for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
    // --- input: active region at the start of the window, zero elsewhere
    std::fill(refiner_in.begin(), refiner_in.end(), 0.0F);
    float rms2 = 0.0F;
    for (unsigned i_sym = 0; i_sym != kRefinerSymbols; ++i_sym) {
      span<const cf_t> src = grid_est.get_slice(i_layer * MAX_NSYMB_PER_SLOT + i_sym);
      for (unsigned k = 0; k != nof_subc; ++k) {
        const cf_t v = src[k];
        refiner_in[2 * (k * kRefinerSymbols + i_sym)]     = v.real();
        refiner_in[2 * (k * kRefinerSymbols + i_sym) + 1] = v.imag();
        rms2 += v.real() * v.real() + v.imag() * v.imag();
      }
    }

    // --- normalise to the scale the model was trained at (see the note above)
    const float rms  = std::sqrt(rms2 / static_cast<float>(active_len));
    const float gain = (rms > 1e-9F) ? (kRefinerInputRms / rms) : 1.0F;
    for (unsigned i = 0; i != active_len; ++i) {
      refiner_in[i] *= gain;
    }

    if (!nn->predict(refiner_in.data(), refiner_out.data(), kRefinerWidth)) {
      // A failed prediction leaves the classical estimate in place. Returning here rather than
      // half-writing the grid is deliberate: a partly refined grid is worse than either.
      refiner_skips().fetch_add(1, std::memory_order_relaxed);
      return;
    }

    const float inv_gain = 1.0F / gain;
    for (unsigned i_sym = 0; i_sym != kRefinerSymbols; ++i_sym) {
      span<cf_t> dst = grid_est.get_slice(i_layer * MAX_NSYMB_PER_SLOT + i_sym);
      for (unsigned k = 0; k != nof_subc; ++k) {
        dst[k] = cf_t{refiner_out[2 * (k * kRefinerSymbols + i_sym)] * inv_gain,
                      refiner_out[2 * (k * kRefinerSymbols + i_sym) + 1] * inv_gain};
      }
    }
  }

  refiner_hops().fetch_add(1, std::memory_order_relaxed);
  refiner_verbose() && std::fprintf(stderr,
                                    "[ce_refiner] refined %u layer(s) over %u subcarriers x %u "
                                    "symbols (hops=%llu skips=%llu)\n",
                                    nof_layers,
                                    nof_subc,
                                    kRefinerSymbols,
                                    static_cast<unsigned long long>(
                                        refiner_hops().load(std::memory_order_relaxed)),
                                    static_cast<unsigned long long>(
                                        refiner_skips().load(std::memory_order_relaxed)));
}

port_channel_estimator_metal_mmse_impl::epoch_geometry
port_channel_estimator_metal_mmse_impl::epoch_geometry_of(const fd_td_estimation_stage_args& args)
{
  epoch_geometry g;
  g.numerology = to_numerology_value(args.scs);
  // The CP type comes from the host array's own LENGTH, which is the slot's symbol count: the base
  // class builds one entry per symbol (initialize_symbol_start_epochs() takes first(get_nsymb_per_slot
  // (cp))), so extended CP is 12 entries and normal CP is 14. The comparison below is what turns that
  // inference into something that fails loudly instead of silently: an array of any other length makes
  // the device's tail disagree with the host's zeros.
  g.cp_extended = (args.symbol_start_epochs.size() == get_nsymb_per_slot(cyclic_prefix::EXTENDED));

  // One check per distinct geometry: within a cell the array is the same 14 floats on every hop, and
  // the comparison is host memory only, so repeating it per hop would buy nothing.
  if (checked_epoch_geometry_valid && (checked_epoch_geometry == g)) {
    return g;
  }
  checked_epoch_geometry       = g;
  checked_epoch_geometry_valid = true;

  // ---- The check: the DEVICE's derivation against the host array it used to be fed ----------------
  //
  // This is the whole criterion of batch 5g, and it is bit for bit rather than a tolerance because
  // the two sides are supposed to be the same number: the device used to READ this array, so every
  // CFO phasor in K4 and K0-a must rotate by exactly what it rotated by before. The device side here
  // is ocudu_mmse_epochs.h compiled by the host C++ compiler, and the kernels compile the same
  // function with `xcrun metal` - the unit test and the 27-capture byte comparison cover that half.
  const unsigned nof_slot_symbols = static_cast<unsigned>(args.symbol_start_epochs.size());
  const auto     bits             = [](float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    return u;
  };
  unsigned mismatches = 0;
  for (unsigned sym = 0; sym != MAX_NSYMB_PER_SLOT; ++sym) {
    // The retired upload's padding: an index past the array's end was written as zero, and the device
    // route still produces zero there (see ocudu_mmse_epochs.h), so the tails are compared too.
    const float host   = (sym < nof_slot_symbols) ? args.symbol_start_epochs[sym] : 0.0F;
    const float device = ocudu_mmse_symbol_start_epoch(g.numerology, g.cp_extended ? 1u : 0u, sym);
    if (std::memcmp(&host, &device, sizeof(float)) != 0) {
      ++mismatches;
      std::fprintf(stderr,
                   "[epoch_check] MISMATCH numerology=%u cp=%s sym=%u host=%.9g (0x%08x) device=%.9g (0x%08x)\n",
                   g.numerology,
                   g.cp_extended ? "extended" : "normal",
                   sym,
                   static_cast<double>(host),
                   bits(host),
                   static_cast<double>(device),
                   bits(device));
    }
  }
  std::fprintf(stderr,
               "[epoch_check] numerology=%u cp=%-8s %u of %u slot symbols bit-identical to the host array%s\n",
               g.numerology,
               g.cp_extended ? "extended" : "normal",
               MAX_NSYMB_PER_SLOT - mismatches,
               MAX_NSYMB_PER_SLOT,
               (mismatches == 0) ? "" : " - THE DEVICE AND THE HOST DO NOT AGREE");
  return g;
}

void port_channel_estimator_metal_mmse_impl::run_pending_corr_checks()
{
  // TEMPORARY DIAGNOSTIC (OCUDU_CE_CHAIN_MAP): where the NaNs are ALONG THE CHAIN a device-built group
  // feeds - A (as the inversion left it), W (the weights) and h (after the apply). Comparing the A
  // slot alone could not tell a symptom from a cause: with a clean A the edge block's h still came out
  // NaN, so the first NaN along this chain is what identifies the stage to look at.
  const bool chain_map = (std::getenv("OCUDU_CE_CHAIN_MAP") != nullptr);
  const auto scan      = [](const float* base, std::size_t n) {
    std::size_t nan_cnt = 0;
    std::size_t nz_cnt  = 0;
    for (std::size_t i = 0; i != n; ++i) {
      if (std::isnan(base[i])) {
        ++nan_cnt;
      }
      if (base[i] != 0.0F) {
        ++nz_cnt;
      }
    }
    std::fprintf(stderr, " nan=%zu nz=%zu", nan_cnt, nz_cnt);
  };

  for (const pending_corr_check& c : pending_corr_checks_) {
    if (chain_map) {
      for (unsigned sys = 0; sys != c.nof_systems; ++sys) {
        const std::size_t a_off = static_cast<std::size_t>(c.sys_offset + sys) * c.a_stride * c.a_stride;
        const std::size_t w_off = static_cast<std::size_t>(c.sys_offset + sys) * c.r_stride * c.a_stride;
        const std::size_t h_stride = static_cast<std::size_t>(c.nof_blocks) * 2 * c.r_stride;
        const std::size_t h_off    = static_cast<std::size_t>(c.sys_offset + sys) * h_stride;
        std::fprintf(stderr, "[chain_map] group=%s sys=%u | A:", c.which, sys);
        scan(gpu_a + a_off, static_cast<std::size_t>(c.a_stride) * c.a_stride);
        // WHERE the NaNs sit, not just how many (2026-11-01). A whole row points at that row's elimination or
        // write-back; a block at the tail points at the last block, where the order is thirty-six and the block
        // size eight, leaving a final block of only four rows. The count alone cannot tell those apart.
        {
          const float*      a_base = gpu_a + a_off;
          const std::size_t n_side = c.a_stride;
          unsigned          listed = 0;
          for (std::size_t idx = 0; (idx != n_side * n_side) && (listed != 12); ++idx) {
            if (std::isnan(a_base[idx])) {
              std::fprintf(stderr, "%s(%zu,%zu)", (listed == 0) ? " at" : ",", idx / n_side, idx % n_side);
              ++listed;
            }
          }
          if (listed != 0) {
            std::fprintf(stderr, " (n=%zu)", n_side);
          }
        }
        std::fprintf(stderr, " | W:");
        scan(gpu_w + w_off, static_cast<std::size_t>(c.r_stride) * c.a_stride);
        std::fprintf(stderr, " | h:");
        scan(gpu_h + h_off, h_stride);
        // y: the staged received pilots the apply reads (W . y). The engine offsets it by the system
        // stride 2 * n_blk * L (engine_run()'s y_slot).
        const std::size_t y_stride = static_cast<std::size_t>(c.nof_blocks) * 2 * c.a_stride;
        const std::size_t y_off    = static_cast<std::size_t>(c.sys_offset + sys) * y_stride;
        std::fprintf(stderr, " | y:");
        scan(gpu_y + y_off, y_stride);
        // The DECISIVE question for the weights stage: recompute a few W elements ON THE HOST from the
        // slots AS THEY ARE NOW (post-inversion A and R_hp) and print them next to what the device
        // wrote. A finite host value against a NaN device value means the kernel did not read THIS
        // data - the stage's inputs were different when it ran.
        {
          const std::size_t L      = c.a_stride;
          const std::size_t nout   = c.r_stride;
          const float*      a_inv  = gpu_a + a_off;
          const float*      r_hp   = gpu_r_hp + static_cast<std::size_t>(c.sys_offset + sys) * nout * L;
          const float*      w_dev  = gpu_w + w_off;
          for (unsigned row : {0u, 7u, static_cast<unsigned>(nout / 2)}) {
            for (unsigned col : {0u, 3u}) {
              double acc = 0.0;
              for (std::size_t k = 0; k != L; ++k) {
                acc += static_cast<double>(r_hp[static_cast<std::size_t>(row) * L + k]) *
                       static_cast<double>(a_inv[k * L + col]);
              }
              std::fprintf(stderr,
                           "\n[chain_map]   W[%u][%u]: host=%.6g dev=%.6g",
                           row,
                           col,
                           acc,
                           static_cast<double>(w_dev[static_cast<std::size_t>(row) * L + col]));
            }
          }
        }
        std::fprintf(stderr, "\n");
      }
    }
    std::fprintf(stderr,
                 "[corr_check] group=%s: the device built these slots elsewhere - comparing them with the "
                 "host's own build of the same geometry (L=%u nout=%u sys_offset=%u n_sys=%u strides=%u/%u)\n",
                 c.which,
                 c.l,
                 c.nout,
                 c.sys_offset,
                 c.nof_systems,
                 c.a_stride,
                 c.r_stride);
    // check_edge_slots() rebuilds the host's matrices and compares every element of every slot, pads
    // included; it keeps its own scratch so a deferred hop's next staging cannot be corrupted.
    (void)check_edge_slots(c.stats,
                           c.re_pattern,
                           c.b_prb,
                           span<const unsigned>(c.dmrs_slots.begin(), c.dmrs_slots.size()),
                           c.scs_khz,
                           c.nout,
                           c.l,
                           c.sys_offset,
                           c.nof_systems,
                           c.a_stride,
                           c.r_stride,
                           c.device_inverted);
  }
  pending_corr_checks_.clear();
}

bool port_channel_estimator_metal_mmse_impl::check_edge_slots(
    const channel_statistics&                     stats,
    const bounded_bitset<NOF_SUBCARRIERS_PER_RB>& re_pattern,
    unsigned                                       b_prb,
    span<const unsigned>                           dmrs_slots,
    unsigned                                       scs_khz,
    unsigned                                       nout_e,
    unsigned                                       L_e,
    unsigned                                       sys_offset,
    unsigned                                       nof_systems,
    unsigned                                       a_stride,
    unsigned                                       r_stride,
    bool                                           device_inverted)
{
  // The host's own build of THIS geometry, into scratch the device route does not use.
  unsigned    nout_h = 0;
  unsigned    L_h    = 0;
  // OWN scratch, not w_r_pp / w_r_hp: this comparison now runs at the hop's COMPLETION (see
  // pending_corr_check), where the next hop may already be staging into those - an instrument must not
  // corrupt the lane it is measuring. thread_local because a PUSCH worker owns its estimator.
  static thread_local std::array<float, MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS> a_host_scratch;
  static thread_local std::array<float, MAX_BLOCK_OUT * MAX_BLOCK_PILOTS>    r_host_scratch;
  const auto  a_host = span<float>(a_host_scratch.data(), a_host_scratch.size());
  const auto  r_host = span<float>(r_host_scratch.data(), r_host_scratch.size());
  build_correlation_matrices(stats, re_pattern, b_prb, dmrs_slots, scs_khz, a_host, r_host, nout_h, L_h);
  // TEMPORARY DIAGNOSTIC: keep the PREVIOUS hop's raw A (before the inversion below) and its shape,
  // so the polluted slot can be tested against it. The two mechanisms that produce a wrong A^-1 have
  // different fixes and look different here: "K1 read a half-written A" gives the inverse of *some*
  // matrix, while "the correlation prefix never ran" hands K1 the PREVIOUS hop's A^-1 to invert, so
  // the slot ends up holding the previous hop's RAW A - which is exactly what this comparison reads.
  static thread_local std::array<float, MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS> a_host_prev;
  static thread_local unsigned                                               L_prev    = 0;
  static thread_local unsigned                                               nout_prev = 0;
  if (device_inverted && (L_h != 0) && (L_prev == L_h) && (nout_prev == nout_h) && (gpu_a != nullptr)) {
    unsigned nof_p = 0, bad_p = 0;
    double   worst_p = 0.0;
    for (unsigned sys = 0; sys != nof_systems; ++sys) {
      const float* a_slot = gpu_a + static_cast<std::size_t>(sys_offset + sys) * a_stride * a_stride;
      for (unsigned r = 0; r != L_h; ++r) {
        for (unsigned c = 0; c != L_h; ++c) {
          const double d =
              std::fabs(static_cast<double>(a_slot[static_cast<std::size_t>(r) * a_stride + c]) -
                        static_cast<double>(a_host_prev[static_cast<std::size_t>(r) * L_h + c]));
          ++nof_p;
          if (d > 1e-3) {
            ++bad_p;
          }
          worst_p = std::max(worst_p, d);
        }
      }
    }
    std::fprintf(stderr,
                 "[edge_check] slot vs the PREVIOUS hop's raw A: %u of %u differ by more than 1e-3, "
                 "worst = %.6g%s\n",
                 bad_p,
                 nof_p,
                 worst_p,
                 (bad_p == 0) ? "  <- the slot IS the previous hop's A: the prefix never ran" : "");
  }
  if (device_inverted && (L_h != 0)) {
    for (unsigned r = 0; r != L_h; ++r) {
      for (unsigned c = 0; c != L_h; ++c) {
        a_host_prev[static_cast<std::size_t>(r) * L_h + c] = a_host[static_cast<std::size_t>(r) * L_h + c];
      }
    }
    L_prev    = L_h;
    nout_prev = nout_h;
  }
  // The device-inverted route leaves A^-1 in the slot (K1 runs inside the weights command buffer),
  // so the host's own A has to be inverted the same way before the two can be compared element by
  // element. Without this the probe reports every element as different - which is why this check used
  // to be refused on that route, and why the landmine had no instrument on the path it lives on.
  // \note gauss_jordan_invert() wants a row-major [A | I] of 2n COLUMNS, not the packed n x n block
  //       build_correlation_matrices() produces: handing it the packed block makes it read a
  //       non-matrix as a singular one and say so (measured - the first version of this probe
  //       reported "the host's own A is singular" for every hop of every run).
  if (device_inverted && (L_h != 0)) {
    static thread_local std::array<float, MAX_BLOCK_PILOTS * 2 * MAX_BLOCK_PILOTS> aug_scratch;
    const std::size_t n2 = 2u * L_h;
    for (unsigned r = 0; r != L_h; ++r) {
      for (unsigned c = 0; c != L_h; ++c) {
        aug_scratch[r * n2 + c]           = a_host[static_cast<std::size_t>(r) * L_h + c];
        aug_scratch[r * n2 + L_h + c]     = (r == c) ? 1.0F : 0.0F;
      }
    }
    if (!gauss_jordan_invert(span<float>(aug_scratch.data(), static_cast<std::size_t>(L_h) * n2), L_h)) {
      std::fprintf(stderr,
                   "[edge_check] the host's own A (L=%u) is SINGULAR below the inverter's pivot floor "
                   "- there is no inverse to compare the device's against\n",
                   L_h);
      return false;
    }
    for (unsigned r = 0; r != L_h; ++r) {
      for (unsigned c = 0; c != L_h; ++c) {
        a_host[static_cast<std::size_t>(r) * L_h + c] = aug_scratch[r * n2 + L_h + c];
      }
    }
  }

  const auto  bits = [](float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    return u;
  };
  // Read the device's slots EXACTLY as the kernels wrote them: the slot footprint is the whole
  // [a_stride][a_stride] / [r_stride][a_stride] region, pads included, so a pad that the host and
  // the device disagree about is a difference like any other.
  std::fprintf(stderr,
               "[edge_check] geometry: L_e=%u (host %u) nout_e=%u (host %u) a_stride=%u r_stride=%u "
               "sys_offset=%u n_sys=%u\n",
               L_e, L_h, nout_e, nout_h, a_stride, r_stride, sys_offset, nof_systems);
  if ((L_e != L_h) || (nout_e != nout_h)) {
    std::fprintf(stderr, "[edge_check] GEOMETRY MISMATCH - the two builds do not even describe the same block\n");
    return false;
  }

  unsigned nof_a = 0, nof_r = 0, bad_a = 0, bad_r = 0, shown = 0;
  double   worst = 0.0;
  for (unsigned sys = 0; sys != nof_systems; ++sys) {
    const float* a_slot = gpu_a + static_cast<std::size_t>(sys_offset + sys) * a_stride * a_stride;
    const float* r_slot = gpu_r_hp + static_cast<std::size_t>(sys_offset + sys) * r_stride * a_stride;
    for (unsigned r = 0; r != a_stride; ++r) {
      for (unsigned c = 0; c != a_stride; ++c) {
        const float dev = a_slot[static_cast<std::size_t>(r) * a_stride + c];
        // Outside [0,L_e) x [0,L_e) the host's scratch has no value (it is packed L_e x L_e), so the
        // device's pad is compared against what the contract says it must BE instead: zero, or one on
        // the diagonal of the [L_e, a_stride) block. Anything else is a real disagreement and is
        // reported as one.
        float host = 0.0F;
        if ((r < L_e) && (c < L_e)) {
          host = a_host[static_cast<std::size_t>(r) * L_e + c];
        } else if (r == c) {
          host = 1.0F;
        }
        ++nof_a;
        if (bits(dev) != bits(host)) {
          ++bad_a;
          worst = std::max(worst, std::fabs(static_cast<double>(dev) - static_cast<double>(host)));
          if (shown < 12) {
            ++shown;
            std::fprintf(stderr,
                         "[edge_check] A   sys=%u r=%u c=%u host=%08x (%.9g) dev=%08x (%.9g)%s\n",
                         sys, r, c, bits(host), host, bits(dev), dev,
                         ((r < L_e) && (c < L_e)) ? "" : "  <- PAD");
          }
        }
      }
    }
    for (unsigned o = 0; o != r_stride; ++o) {
      for (unsigned j = 0; j != a_stride; ++j) {
        const float dev  = r_slot[static_cast<std::size_t>(o) * a_stride + j];
        const float host = ((o < nout_e) && (j < L_e)) ? r_host[static_cast<std::size_t>(o) * L_e + j] : 0.0F;
        ++nof_r;
        if (bits(dev) != bits(host)) {
          ++bad_r;
          worst = std::max(worst, std::fabs(static_cast<double>(dev) - static_cast<double>(host)));
          if (shown < 12) {
            ++shown;
            std::fprintf(stderr,
                         "[edge_check] R   sys=%u o=%u j=%u host=%08x (%.9g) dev=%08x (%.9g)%s\n",
                         sys, o, j, bits(host), host, bits(dev), dev,
                         ((o < nout_e) && (j < L_e)) ? "" : "  <- PAD");
          }
        }
      }
    }
  }
  // Where the device's data actually STOPS, over the whole slot: the highest non-zero float. A build
  // that wrote only part of the slot leaves the rest at zero, and this is the number that says how
  // much of it was written - which distinguishes "never dispatched" from "written elsewhere".
  long last_nonzero = -1;
  for (unsigned sys = 0; sys != nof_systems; ++sys) {
    const float* r_slot = gpu_r_hp + static_cast<std::size_t>(sys_offset + sys) * r_stride * a_stride;
    for (unsigned o = 0; o != r_stride; ++o) {
      for (unsigned j = 0; j != a_stride; ++j) {
        if (r_slot[static_cast<std::size_t>(o) * a_stride + j] != 0.0F) {
          last_nonzero = static_cast<long>(o) * a_stride + j;
        }
      }
    }
  }
  std::fprintf(stderr,
               "[edge_check] checked A=%u (%u differ) R=%u (%u differ) | worst |dev-host| = %.9g | %s\n",
               nof_a, bad_a, nof_r, bad_r, worst, ((bad_a == 0) && (bad_r == 0)) ? "IDENTICAL" : "DIFFERENT");
  // WHAT THE SLOT ACTUALLY HOLDS, and what the host's own inverse looks like, next to each other.
  // These two numbers separate the last two mechanisms: a hop whose A is genuinely ill-conditioned
  // has a HUGE host inverse too (and then K1, which has no pivot floor, is the thing that diverges),
  // while a slot holding the inverse of a half-written A is huge where the host's inverse is ordinary.
  {
    double max_dev = 0.0, max_host = 0.0;
    for (unsigned sys = 0; sys != nof_systems; ++sys) {
      const float* a_slot = gpu_a + static_cast<std::size_t>(sys_offset + sys) * a_stride * a_stride;
      for (unsigned r = 0; r != a_stride; ++r) {
        for (unsigned c = 0; c != a_stride; ++c) {
          max_dev = std::max(max_dev, std::fabs(static_cast<double>(a_slot[static_cast<std::size_t>(r) * a_stride + c])));
        }
      }
      for (unsigned r = 0; r != L_e; ++r) {
        for (unsigned c = 0; c != L_e; ++c) {
          max_host = std::max(max_host, std::fabs(static_cast<double>(a_host[static_cast<std::size_t>(r) * L_e + c])));
        }
      }
    }
    std::fprintf(stderr,
                 "[edge_check] magnitudes: max|slot| = %.6g, max|host A^-1| = %.6g | ratio = %.4g\n",
                 max_dev,
                 max_host,
                 (max_host > 0.0) ? max_dev / max_host : 0.0);
  }
  // W = R_hp . A^-1, recomputed on the host from the two host matrices the loops above already have.
  // This is the split the A/R comparison cannot make: A^-1 and R_hp can BOTH be right in the slots
  // while the weights the apply kernel reads are wrong, and the channel estimate is h = W . y - so
  // "the published h moved" (measured: rsrp x2.24, |h| x1.43 on a polluted realization) is a fact
  // about W, y, or the apply kernel, and nothing else. Only meaningful on the device-inverted route,
  // where the slot really holds A^-1 (the host's A was inverted above for exactly that reason).
  if (device_inverted && (L_e != 0) && (nout_e != 0) && (gpu_w != nullptr)) {
    unsigned  nof_w = 0, bad_w = 0, shown_w = 0;
    double    worst_w = 0.0;
    long long first_bad = -1;
    for (unsigned sys = 0; sys != nof_systems; ++sys) {
      const float* w_dev = gpu_w + static_cast<std::size_t>(sys_offset + sys) * nout_e * L_e;
      for (unsigned o = 0; o != nout_e; ++o) {
        for (unsigned k = 0; k != L_e; ++k) {
          double acc = 0.0;
          for (unsigned j = 0; j != L_e; ++j) {
            acc += static_cast<double>(r_host[static_cast<std::size_t>(o) * L_e + j]) *
                   static_cast<double>(a_host[static_cast<std::size_t>(j) * L_e + k]);
          }
          const float  dev = w_dev[static_cast<std::size_t>(o) * L_e + k];
          const double d   = std::fabs(static_cast<double>(dev) - acc);
          ++nof_w;
          if (d > 1e-3) {
            ++bad_w;
            if (first_bad < 0) {
              first_bad = static_cast<long long>(o) * L_e + k;
            }
            if (shown_w < 6) {
              ++shown_w;
              std::fprintf(stderr, "[edge_check] W   sys=%u o=%u k=%u host=%.9g dev=%.9g\n", sys, o, k, acc, static_cast<double>(dev));
            }
          }
          worst_w = std::max(worst_w, d);
        }
      }
    }
    std::fprintf(stderr,
                 "[edge_check] W: %u elements, %u differ by more than 1e-3 | worst |dev-host| = %.9g | "
                 "first at %lld\n",
                 nof_w,
                 bad_w,
                 worst_w,
                 first_bad);
  }
  std::fprintf(stderr,
               "[edge_check] R slot: last non-zero element at offset %ld (= row %ld, col %ld) | slot is "
               "%u rows x %u cols; block wants %u rows x %u cols; packed block size = %u floats\n",
               last_nonzero,
               (last_nonzero < 0) ? -1L : last_nonzero / static_cast<long>(a_stride),
               (last_nonzero < 0) ? -1L : last_nonzero % static_cast<long>(a_stride),
               r_stride, a_stride, nout_e, L_e, nout_e * L_e);
  return (bad_a == 0) && (bad_r == 0);
}

bool port_channel_estimator_metal_mmse_impl::build_slots_on_device(
    const channel_statistics&                     stats,
    const bounded_bitset<NOF_SUBCARRIERS_PER_RB>& re_pattern,
    unsigned                                      b_prb,
    span<const unsigned>                          dmrs_slots,
    unsigned                                      scs_khz,
    unsigned                                      sys_offset,
    unsigned                                      nof_systems,
    unsigned                                      a_stride,
    unsigned                                      r_stride,
    unsigned                                      L,
    bool                                          gpu_invert,
    metal::mmse_engine::corr_stage*               fused_corr)
{
  unsigned nout_c = 0;
  unsigned L_c    = 0;
  const metal::mmse_engine::corr_stage corr_std =
      correlation_stage(stats, re_pattern, b_prb, dmrs_slots, scs_khz, sys_offset, nout_c, L_c, a_stride, r_stride);

  // Leaves A and R_hp (the L x L and nout x L blocks, slot strides a_stride / a_stride) in the
  // slots. The pads of an oversized slot are the CALLER's: stage_engine_group() writes them when it
  // stages the group, and a caller that skips it (device-inverted, unpadded slot) has no pad to
  // write.
  // K0-a fusion, the SECOND group of a merged batch: when the caller offers a place in its own
  // command buffer (fused_corr) AND the device is the one that inverts these slots, the correlation
  // does not need a command buffer of its own. Handing the stage back instead of submitting it here
  // keeps the merged hop in ONE engine command buffer - the standalone form paid a commit and a wait
  // on every hop that had an edge (measured on air: cbs/lane 3.00 -> 3.28). The pads below are still
  // written here: they are geometry, and the region they cover is disjoint from the one the kernels
  // write, so the host and the device never touch the same bytes.
  //
  // The device must NOT be left to invert what it has not built, so the fused form is taken only on
  // the gpu_invert route; a host inversion (below) needs the A slots to hold A BEFORE this function
  // returns, which is what the standalone build gives it.
  if (fused_corr != nullptr && gpu_invert) {
    *fused_corr = corr_std;
    // NOT optional: corr_stage::nof_systems is 0 here (correlation_stage() cannot know how many
    // systems its caller will build) and 0 means "the WHOLE batch" to encode_corr - which for a
    // merged batch is 2 * nof_layers systems of the EDGE geometry, written over the standard
    // group's slots. Measured: 51810 differing bytes instead of the host build's 6043, 36527 of
    // them in the LLR. build_correlation() takes the count as an ARGUMENT for this reason, and the
    // fused form has to carry it in the stage.
    fused_corr->nof_systems = nof_systems;
  } else if (!engine->build_correlation(corr_std, nof_systems)) {
    return false;
  }
  // The pads of an OVERSIZED slot are written here, not by stage_engine_group(): a caller that
  // reports the slots as filled skips that staging entirely, and the pad region would otherwise still
  // hold the previous hop. Geometry, not matrix data - which is why the host can write it without
  // being back in the matrix business. Both loops are no-ops when the slot is exact (a_stride == L,
  // r_stride == nout_c), which is every route that existed before this.
  //
  // A becomes blockdiag(A, I): K1 then inverts one invertible Ls x Ls system and
  // W = [R_hp | 0] . blockdiag(A^-1, I) = [R_hp . A^-1 | 0], so h = W . y keeps the values of the
  // unpadded system (the same construction stage_engine_group() makes).
  // TEMPORARY DIAGNOSTIC (OCUDU_CE_PAD_SENTINEL): fill the pad region with a recognisable value
  // instead of the blockdiag identity, so the completion-time check can tell three things apart:
  // "the kernels overwrote the pad" (NaN), "the kernels wrote the pad correctly" (0 / 1.0), and
  // "nobody wrote it" (the sentinel survives). It exists because the fused route's pads come out NaN
  // and the code claimed the host's pad writes and the kernels' writes do not overlap.
  static const bool pad_sentinel = (std::getenv("OCUDU_CE_PAD_SENTINEL") != nullptr);
  const float       pad_zero     = pad_sentinel ? 12345.0F : 0.0F;
  const float       pad_one      = pad_sentinel ? 12345.0F : 1.0F;
  const auto        fill_pad     = [](float* base, std::size_t n, float v) {
    if (v == 0.0F) {
      std::memset(base, 0, n * sizeof(float));
      return;
    }
    for (std::size_t i = 0; i != n; ++i) {
      base[i] = v;
    }
  };
  for (unsigned sys = 0; sys != nof_systems; ++sys) {
    float* a_slot = gpu_a + static_cast<std::size_t>(sys_offset + sys) * a_stride * a_stride;
    float* r_slot = gpu_r_hp + static_cast<std::size_t>(sys_offset + sys) * r_stride * a_stride;
    for (unsigned r = 0; r != L; ++r) {
      fill_pad(a_slot + static_cast<std::size_t>(r) * a_stride + L,
               static_cast<std::size_t>(a_stride - L),
               pad_zero);
    }
    for (unsigned k = L; k != a_stride; ++k) {
      fill_pad(a_slot + static_cast<std::size_t>(k) * a_stride, static_cast<std::size_t>(a_stride), pad_zero);
      a_slot[static_cast<std::size_t>(k) * a_stride + k] = pad_one;
    }
    // R_hp: real values in rows [0, nout) and columns [0, L), zero everywhere else - including the
    // pad ROWS, which is why the second loop clears whole rows.
    for (unsigned o = 0; o != nout_c; ++o) {
      std::memset(r_slot + static_cast<std::size_t>(o) * a_stride + L, 0,
                  static_cast<std::size_t>(a_stride - L) * sizeof(float));
    }
    for (unsigned o = nout_c; o != r_stride; ++o) {
      std::memset(r_slot + static_cast<std::size_t>(o) * a_stride, 0,
                  static_cast<std::size_t>(a_stride) * sizeof(float));
    }
  }

  if (gpu_invert) {
    // The device inverts these slots in the weights command buffer (K1), so this call must leave A
    // in them. Inverting here as well would have K1 invert an A^-1 - the S-7f-3i defect.
    return true;
  }

  // Finish what the weights read: A^-1 in place, row by row through a scratch buffer because the
  // source and the destination are the same memory. The inversion stays on the HOST on purpose: the
  // float32 device kernel's element-wise error on a real A is 9.7e-1 against this Gauss-Jordan's
  // 1.7e-1 (measured, k1_check), and Metal has no double type to close that gap - so a device
  // inversion puts the 256QAM capture at -18.7 dB of SINR instead of 24 dB (measured on air data).
  for (unsigned sys = 0; sys != nof_systems; ++sys) {
    float* a_slot = gpu_a + static_cast<std::size_t>(sys_offset + sys) * a_stride * a_stride;
    std::array<float, 2 * MAX_BLOCK_PILOTS * MAX_BLOCK_PILOTS> gj;
    std::fill(gj.begin(), gj.end(), 0.0F);
    for (unsigned r = 0; r != L; ++r) {
      for (unsigned c = 0; c != L; ++c) {
        gj[r * 2 * L + c] = a_slot[static_cast<std::size_t>(r) * a_stride + c];
      }
      gj[r * 2 * L + L + r] = 1.0F;
    }
    gauss_jordan_invert(span<float>(gj.data(), 2 * L * L), L);
    for (unsigned r = 0; r != L; ++r) {
      std::memcpy(a_slot + static_cast<std::size_t>(r) * a_stride,
                  &gj[static_cast<std::size_t>(r) * 2 * L + L],
                  static_cast<std::size_t>(L) * sizeof(float));
    }
    // The identity pad of an oversized slot: the correlation kernel wrote the L x L block only.
    for (unsigned k = L; k != a_stride; ++k) {
      a_slot[static_cast<std::size_t>(k) * a_stride + k] = 1.0F;
    }
  }
  return true;
}

bool port_channel_estimator_metal_mmse_impl::run_engine_blocks(const fd_td_estimation_stage_args& args,
                                                               unsigned                           gb_start,
                                                               unsigned                           n_blk,
                                                               unsigned                           b_prb,
                                                               unsigned                           nout,
                                                               unsigned                           L,
                                                               unsigned                           npt,
                                                               bool                               matrix,
                                                               const metal::mmse_engine::reformat_stage* reformat,
                                                               bool                               defer,
                                                               const channel_statistics*          device_stats,
                                                               unsigned                           sys_offset)
{
  const unsigned nof_layers = args.dmrs_patterns.size();

  // A batch of this hop may still be outstanding - the split-tail path runs two per hop. Its
  // estimates are in gpu_h and its kernels are still reading the staging slots this call is about
  // to overwrite, so complete it (wait and unpack) before touching them. Only ever the LAST batch
  // of a hop stays outstanding, which is what the caller's completion then unpacks.
  if (nof_pending_unpacks != 0) {
    (void)complete_fd_td_estimation_stage();
  }

  // Slot strides: the legacy kernels use the compact L / nout layout; the matrix kernels use the
  // zero-padded ceil8 strides (Lp/Np) - the staging zeroes the pad rows/columns below so the
  // kernels tile 8x8 seamlessly and the pad regions stay exactly zero.
  const engine_strides st{matrix ? ((L + 7u) & ~7u) : L, matrix ? ((nout + 7u) & ~7u) : nout, n_blk};

  // ---- Slots of this batch ---------------------------------------------------------------------
  // The legacy weights kernels read A^-1, so the slots must HOLD A^-1 when the engine call below
  // runs. Two ways to get there:
  //   (a) the host builds A and inverts it in place (stage_engine_group(), the fallback), or
  //   (b) the DEVICE builds A and R_hp (K0-d, this is the full-GPU-path form) and the host then
  //       inverts what the device wrote - the device build removes the host's construction of the
  //       matrices, which is the expensive half.
  // WHICH of the two inverts is decided by device_inverts(): when the device does it, (a)/(b) must
  // leave A in the slots and K1 inverts in the weights command buffer; otherwise the host writes
  // A^-1 here. Getting that backwards is the S-7f-3i defect (an inverse inverted again).
  //
  // NOTE the order: the device must write BEFORE the host reads. A device build that runs as a
  // command-buffer PREFIX of the weights call (the form run_weights_only() supports for the orders
  // K1 can handle) would land AFTER this host loop and leave the weights reading a raw A - which is
  // exactly the 1640x blow-up of S-7f-3g. Hence the standalone, synchronously completed
  // build_correlation() here.
  //
  // Whether THIS batch's inversion runs on the device (see device_inverts()): the slots must then
  // still hold A when K1 reads them, and the engine call routes to the K1 pipeline.
  const bool gpu_invert = !matrix && device_inverts(L);
  // K0-d: the device builds A and R_hp of this batch. The RETURN VALUE is the success flag (never a
  // descriptor, see the header).
  bool device_built = false;
  // K0-d as a prefix of the engine's own command buffer. From the truth table (S-7f-5j) that is
  // correct in exactly ONE cell: the device builds AND the device inverts, because that is the only
  // route on which the host neither reads nor writes A or R_hp between the two command buffers. The
  // other three keep the standalone build - with a host inversion the host must read the device's A
  // to invert it in place, so the build has to complete first.
  std::optional<metal::mmse_engine::corr_stage> corr_prefix;
  // WHY the device did not build this batch's A / R_hp (batch S13-P1). The host then builds and
  // stages them, which is a host -> device WRITE of matrices (see stage_engine_group(), which counts
  // it under "ce: A/R_hp staged (host)"), so the refusal has to be attributable: the knob, or a hop
  // without the device statistics the kernels reduce the matrices from.
  if (device_stats == nullptr) {
    mmse_refusals::count(device_corr_enabled() ? mmse_refusal::corr_geometry : mmse_refusal::corr_disabled);
  }
  if (device_stats != nullptr) {
    // DM-RS slot symbols, rebuilt from the stage's own pattern: this function works from the block
    // geometry (npt), while the descriptor needs the slot INDICES (the time correlation depends on
    // them, not only on their count).
    static_vector<unsigned, MAX_NOF_DMRS_SYMBOLS> dmrs_slots;
    args.pattern_symbols.for_each(args.first_symbol, args.last_symbol, [&](unsigned s) { dmrs_slots.push_back(s); });
    // The device build writes the L x L / nout x L blocks with the SLOT strides (st.L / st.nout), so
    // the batch's matrices land exactly where the host staging and every consumer expect them.
    if (gpu_invert && (std::getenv("OCUDU_CE_CORR_STANDALONE") == nullptr)) {
      unsigned nout_c = 0;
      unsigned L_c    = 0;
      corr_prefix     = correlation_stage(*device_stats,
                                      args.dmrs_patterns.front().re_pattern,
                                      b_prb,
                                      span<const unsigned>(dmrs_slots.begin(), dmrs_slots.size()),
                                      scs_to_khz(args.scs),
                                      sys_offset,
                                      nout_c,
                                      L_c,
                                      st.L,
                                      st.nout);
      // The slots WILL hold A and R_hp: the device writes them in this batch's command buffer, so
      // the host must not stage them (it would race the device).
      device_built = true;
      // The same build in a command buffer of its OWN, ordered against this batch by the shared
      // back-end fence instead of by a host wait - see corr_fenced_enabled() and
      // flush_correlations_fenced(). Falls back to the prefix when the fence could not be armed.
      if (corr_fenced_enabled() && (engine != nullptr)) {
        engine->queue_correlation_fenced(corr_prefix.value());
        if (engine->flush_correlations_fenced(nof_layers) != 0) {
          // The build has its own command buffer now: the host must NOT stage these slots.
          corr_prefix.reset();
        } else {
          engine->clear_correlation_queue();
        }
      }
      // The prefix's slot comparison CANNOT run here - the dispatches have not even been committed -
      // so it is deferred to the hop's completion, which is the mechanism the merged route already
      // uses. It is the only instrument this route has ever had, and this route is where the landmine
      // lives: A is a pure function of the host-supplied parameters, so a wrong A^-1 here can only be
      // the inverse of a stale or half-written A.
      if (corr_check_enabled()) {
        pending_corr_check check;
        check.which           = "standard";
        check.stats           = *device_stats;
        check.re_pattern      = args.dmrs_patterns.front().re_pattern;
        check.b_prb           = b_prb;
        check.scs_khz         = scs_to_khz(args.scs);
        check.nout            = nout_c;
        check.l               = L_c;
        check.sys_offset      = sys_offset;
        check.nof_systems     = nof_layers;
        check.a_stride        = st.L;
        check.r_stride        = st.nout;
        check.nof_blocks      = n_blk;
        check.device_inverted = gpu_invert;
        for (unsigned sym : dmrs_slots) {
          check.dmrs_slots.push_back(sym);
        }
        pending_corr_checks_.push_back(check);
      }
    } else {
      device_built = build_slots_on_device(*device_stats,
                                         args.dmrs_patterns.front().re_pattern,
                                         b_prb,
                                         span<const unsigned>(dmrs_slots.begin(), dmrs_slots.size()),
                                         scs_to_khz(args.scs),
                                         sys_offset,
                                         nof_layers,
                                         st.L,
                                           st.nout,
                                           L,
                                           gpu_invert);
    }
  }
  // The host staging runs EXACTLY when the device did not fill these slots: A and R_hp are written
  // together (see stage_engine_group()). The extra stride test is what makes the device build
  // equivalent when it fills them: the kernel writes the L x L / nout x L blocks only, so a slot
  // WIDER than the block (the matrix flavor's ceil8 pad) also needs the host's pad rows/columns in
  // their final state - and with st.L == L and st.nout == nout there is no pad to speak of.
  const bool slots_filled = device_built && (st.L == L) && (st.nout == nout);
  // OCUDU_CE_CORR_CHECK=1: the device's A / R_hp against the host's own build of the SAME geometry,
  // in the same process and on the same hop. It is the edge probe (OCUDU_CE_EDGE_CHECK, S-4d)
  // generalized to any batch: without it a geometry the device builds "successfully" AND differently
  // stays invisible until the published estimates move - which is how the 1-2 PRB case was found
  // (every h value differs, max |dev - host| ~ 1.5 on the synthetic narrow captures).
  // \note Only for the STANDALONE build (corr_prefix empty): a batch whose correlation is a prefix of
  //       the weights' command buffer has not been dispatched yet at this point, so reading its slots
  //       here would report zeros and look like a device that wrote nothing. Measured - that is exactly
  //       how the first version of this probe reported "everything differs" on the standard geometry.
  if (device_built && !corr_prefix.has_value() && (device_stats != nullptr) && corr_check_enabled()) {
    static_vector<unsigned, MAX_NOF_DMRS_SYMBOLS> check_slots;
    args.pattern_symbols.for_each(args.first_symbol, args.last_symbol, [&](unsigned sym) { check_slots.push_back(sym); });
    (void)check_edge_slots(*device_stats,
                           args.dmrs_patterns.front().re_pattern,
                           b_prb,
                           span<const unsigned>(check_slots.begin(), check_slots.size()),
                           scs_to_khz(args.scs),
                           nout,
                           L,
                           sys_offset,
                           nof_layers,
                           st.L,
                           st.nout,
                           // This immediate check is only reachable with gpu_invert == false, i.e. the
                           // route where build_slots_on_device() has the HOST write A^-1 over A in
                           // place (see its header). The slot therefore holds an inverse here too.
                           /*device_inverted=*/true);
  }
  if (device_stats != nullptr && !device_built && !matrix) {
    // S-7f-5v: on this route the caller did NOT build the host arrays - it skipped them precisely
    // because this call was going to fill those slots - so staging "what the host has" would copy
    // the PREVIOUS geometry's matrices, or nothing at all. Fail the batch instead: the caller's CPU
    // block path rebuilds its own matrices and computes these blocks itself.
    logger.warning("[mmse_ce] device correlation build failed (systems={} L={}): the blocks go to the CPU path",
                   nof_layers,
                   L);
    return false;
  }
  stage_engine_group(args,
                     gb_start,
                     n_blk,
                     b_prb,
                     npt,
                     nout,
                     L,
                     sys_offset,
                     st,
                     matrix,
                     gpu_invert,
                     slots_filled);
  const bool deferred = defer && !matrix;
  // gpu_invert is THE decision (device_inverts()); it must be passed through, not re-derived from
  // whether the device built the slots. Deriving it from `slots_filled` was a defect: the two are
  // independent (a device build happens whether or not the device also inverts), so the staging was
  // told to leave A in the slots while the engine call was told the slots held A^-1 - the weights
  // then read a raw A (SINR 24 -> 5.4 dB).
  if (!engine_run(corr_prefix.has_value() ? &corr_prefix.value() : nullptr,
                  nout,
                  L,
                  nof_layers,
                  n_blk,
                  matrix,
                  gpu_invert,
                  reformat,
                  deferred,
                  st,
                  sys_offset)) {
    return false;
  }
  if (deferred) {
    defer_unpack(gb_start, n_blk, b_prb, nout, nof_layers, sys_offset, st, rsrp_stage_, rsrp_stage_slots_);
  } else {
    // Inline route: see the note at the other inline unpack - the whole grid, as before S-7f-6a.
    unpack_engine_group(gb_start, n_blk, b_prb, nout, nof_layers, sys_offset, st, /*all_symbols=*/true);
  }
  return true;
}

metal::mmse_engine::reformat_stage::rsrp_stage_t
port_channel_estimator_metal_mmse_impl::rsrp_attach_stage(unsigned n_blk,
                                                         unsigned nf_std,
                                                         unsigned nf_tail,
                                                         unsigned nof_layers)
{
  metal::mmse_engine::reformat_stage::rsrp_stage_t stage{};
  if (!device_stats_enabled() || !engine->rsrp_available()) {
    return stage;
  }
  const unsigned rsrp_slots = rsrp_region_floats(n_blk, nf_tail != 0, nf_std, nf_tail, nof_layers);
  if (rsrp_base_ + rsrp_slots > kRsrpBlocks * kRsrpSlots) {
    rsrp_base_ = 0;
  }
  // The region THIS hop's reduction will write. The completion reads it from the batch that carried
  // it and not through rsrp_base_, which by then names a later hop (batch 5a's defect).
  rsrp_stage_       = rsrp_base_;
  rsrp_stage_slots_ = rsrp_slots;
  rsrp_base_        = (rsrp_base_ + rsrp_slots) % (kRsrpBlocks * kRsrpSlots);
  stage.dst         = gpu_rsrp + rsrp_stage_;
  stage.n_blk       = n_blk;
  for (unsigned l = 0; l != stage.max_layers; ++l) {
    stage.pilot_re_bits[l] = gpu_ce_pilot_re_bits[l];
  }
  device_rsrp_valid = true;
  if (std::getenv("OCUDU_CE_RSRP_CHECK") != nullptr) {
    // The region this batch reserved. Printed because a region that is one slot short is exactly
    // how the edge block's (correct) reduction read back as garbage: the write landed past the
    // mapping. See rsrp_region_floats() for the length the engine binds with.
    std::fprintf(stderr,
                 "[rsrp_stage] base=%u floats=%u n_blk=%u nf_std=%u nf_tail=%u layers=%u\n",
                 rsrp_stage_,
                 rsrp_slots,
                 n_blk,
                 nf_std,
                 nf_tail,
                 nof_layers);
  }
  return stage;
}

metal::mmse_engine::reformat_stage::ta_stage_t
port_channel_estimator_metal_mmse_impl::ta_attach_stage(const fd_td_estimation_stage_args& args)
{
  metal::mmse_engine::reformat_stage::ta_stage_t stage{};
  if (!device_stats_enabled() || (engine == nullptr) || !device_ta_enabled()) {
    mmse_refusals::count(mmse_refusal::ta_disabled);
    return stage;
  }
  // The host's own route, reproduced field by field (estimate_time_alignment() and
  // time_alignment_estimator_dft_impl): the device must transform the same number of points, place the
  // pilots at the same positions and divide by the same sampling rate, or the two answers would differ
  // by a scale and a resolution instead of by rounding.
  const port_channel_estimator::layer_dmrs_pattern& pattern = args.dmrs_patterns.front();
  const crb_bitmap& hop_rb_mask = (args.hop == 0) ? pattern.rb_mask : pattern.rb_mask2;

  // ---- which of the host's two routes this hop takes ------------------------------------------
  //
  // A CONTIGUOUS RB mask with a recognised comb: the pilots sit at every stride-th subcarrier of the
  // hop, the host hands its estimator the comb spacing as the stride, and this kernel places pilot j
  // at position j*stride + the comb's lowest bit - the same positions.
  //
  // The SPARSE route (a hop whose RB mask has a hole) places them at their subcarrier offsets instead
  // and passes stride 1, which this kernel also reproduces - but only while the hop's FIRST PRB
  // carries DM-RS, which is what makes the offset-from-the-lowest-mask-RE equal to the offset from the
  // comb's lowest bit. No production hop has needed it, and guessing there would be a silent wrong
  // answer rather than a missing one: the hop keeps the host route (and its grid read-back).
  unsigned stride = 0;
  if (hop_rb_mask.is_contiguous()) {
    if (pattern.re_pattern.all()) {
      stride = 1; // PUCCH formats 1, 3 and 4
    } else if ((pattern.re_pattern == ce_re_pattern_pusch_0) ||
               (pattern.re_pattern == ce_re_pattern_pusch_1)) {
      stride = 2; // PUSCH, comb-2
    } else if (pattern.re_pattern == ce_re_pattern_pucch_f2) {
      stride = 3; // PUCCH format 2, comb-4
    }
  }
  if (stride == 0) {
    // A hop the kernel does not reproduce: an RB mask with a hole, or a comb that is not one of the
    // three the host's estimator hands a stride for. Per hop, and the one HOST-side estimator that
    // then reads the grid back for a reported value.
    mmse_refusals::count(mmse_refusal::ta_stride);
    return stage;
  }

  // ---- the transform size, by the host's get_idft() --------------------------------------------
  //
  // time_alignment_estimator_dft_impl::get_idft(): scale the pilot count by max_nof_re, round up to a
  // power of two, and take at least min_dft_size. Using the constants the host's own class publishes
  // rather than repeating their values is what keeps the two from drifting apart - a different size
  // would resolve a different delay and, worse, would gate the parabolic refinement differently (the
  // host refines only when the size is not the maximum).
  unsigned dft_size = get_ta_estimator().get_idft_size(args.nof_symbol_pilots);
  if (dft_size == 0) {
    mmse_refusals::count(mmse_refusal::ta_geometry);
    return stage;
  }
  // The lane runs the FUSED chain (batch 5d): one dispatch instead of the three the port started
  // with, which is what the air measurement asked for (design doc 17.10.5). Its transform-size limit
  // - the profile it keeps in threadgroup memory - is 2048, exactly what get_idft() can ask for; a
  // wider size keeps the host's route (and its grid read-back, see host_grid_wanted).
  if (!engine->ta_chain_available(dft_size)) {
    // The transform the host estimator would use is wider than the fused chain keeps in threadgroup
    // memory (> 2048) - the applicability limit of section 3's G3b. Per hop.
    mmse_refusals::count(mmse_refusal::ta_dft_too_wide);
    return stage;
  }

  // The search window: the same expression estimate_ta_correlation() uses. A zero window would make
  // the kernel publish zero (a parameter error it refuses), so it is checked here as well.
  const double scs_hz    = scs_to_khz(args.scs) * 1000.0;
  const double rate_hz   = static_cast<double>(dft_size) * scs_hz * static_cast<double>(stride);
  const double half_cp_s = phy_time_unit::from_units_of_kappa(144).to_seconds() /
                           static_cast<double>(1U << (to_numerology_value(args.scs) + 1U));
  const unsigned max_ta_samples = static_cast<unsigned>(std::floor(half_cp_s * rate_hz));
  if (max_ta_samples == 0) {
    mmse_refusals::count(mmse_refusal::ta_geometry);
    return stage;
  }

  // The rotating slot: a pooled estimator instance may have later hops in flight, and the completion
  // of THIS hop reads the value after the wait (see the member's note).
  // The parameters the A/B probe below re-runs the HOST's estimator with, stashed here because the
  // completion no longer has them (it works off the grid).
  ta_probe_stride  = stride;
  ta_probe_scs     = args.scs;
  ta_probe_symbols = args.nof_dmrs_symbols;

  ta_slot_ = (ta_slot_ + 1U) % kTaSlots;
  stage.dst             = gpu_ta + static_cast<std::size_t>(ta_slot_) * kTaPageFloats;
  stage.dft_size        = dft_size;
  stage.stride          = stride;
  stage.scs_hz          = static_cast<float>(scs_hz);
  stage.max_ta_samples  = max_ta_samples;
  device_ta_valid       = true;
  if (std::getenv("OCUDU_CE_TA_CHECK") != nullptr) {
    std::fprintf(stderr,
                 "[ta_stage] slot=%u size=%u stride=%u scs=%.0f window=%u pilots=%u hop=%u\n",
                 ta_slot_,
                 dft_size,
                 stride,
                 scs_hz,
                 max_ta_samples,
                 args.nof_symbol_pilots,
                 args.hop);
  }
  return stage;
}

unsigned port_channel_estimator_metal_mmse_impl::device_ta_probe_failures()
{
  return ta_probe_bad().load(std::memory_order_relaxed);
}

unsigned port_channel_estimator_metal_mmse_impl::device_ta_probe_checks()
{
  return ta_probe_checks().load(std::memory_order_relaxed);
}

bool port_channel_estimator_metal_mmse_impl::engine_submission_pending() const
{
  return (engine != nullptr) && engine->has_pending();
}

std::optional<float> port_channel_estimator_metal_mmse_impl::get_device_ta_seconds() const
{
  // Nothing is computed here: the value was read out of the device slot in
  // complete_fd_td_estimation_stage(), which the base class calls before it asks for it (see
  // compute_hop_finish()). A hop the device did not cover answers nullopt and keeps the host route.
  return device_ta_s_;
}

void port_channel_estimator_metal_mmse_impl::defer_unpack(unsigned              gb_start,
                                                          unsigned              n_blk,
                                                          unsigned              b_prb,
                                                          unsigned              nout,
                                                          unsigned              nof_layers,
                                                          unsigned              sys_offset,
                                                          const engine_strides& st,
                                                          unsigned              rsrp_block,
                                                          unsigned              rsrp_slots)
{
  ocudu_assert(nof_pending_unpacks < max_pending_unpacks,
               "A hop has at most {} batches pending, this one already has {}.",
               max_pending_unpacks,
               nof_pending_unpacks);
  pending_unpacks[nof_pending_unpacks++] =
      pending_unpack{gb_start, n_blk, b_prb, nout, nof_layers, sys_offset, st, rsrp_block, rsrp_slots};
  // The stage is outstanding from this point (not only from the end of the stage call): a batch of
  // the same hop that is submitted later - the split-tail path - must complete this one first.
  stage_pending = true;
  // ... and WHICH command buffer it went into, so that the completion takes the matching route: the
  // batch is in the shared burst for a fused hop, in the engine's own command buffer otherwise
  // (fused_burst_hop is constant for the whole hop, see apply_fd_td_estimation_stage()).
  //
  // "Fused hop" is not enough to know where the dispatches went, and asking the ENGINE is what makes
  // this answer follow the code instead of the knob: in \c merged order (S13-P3) the weights ride the
  // lane's burst only when the extraction actually handed its command buffer over (see
  // pilots_stage::hold_for_weights - a hop the host reads earlier, or one whose geometry refused the
  // hold, keeps its own submission), and the engine is the one that knows: has_pending() is exactly
  // "there is a submission of my own to collect". A hop that committed its own buffer must take the
  // wait_pending() route below, or the host would read results nobody has waited for.
  pending_fused_burst = fused_burst_hop && (engine == nullptr || !engine->has_pending());
}

void port_channel_estimator_metal_mmse_impl::pending_fill::fill(
    const static_re_buffer<MAX_LAYERS * MAX_NSYMB_PER_SLOT, MAX_NOF_SUBCARRIERS>& grid) const
{
  // An extra 1 / beta in this path inflated RSrp by 1 / beta^2 and the noise variance by about
  // 1 / beta^4, i.e. 17 dB of missing soft bits with the 0.708 of a real cell, so the values are
  // taken as they are (the pilots were already scaled in the data domain).
  //
  // Only the DM-RS pilots are derived: freq_response used to be copied here as well, and it is dead
  // in this backend - the classical get_symbol_ch_estimate() that reads it is overridden by this
  // class (which serves its consumers out of grid_est), so the copy only wrote a buffer nobody
  // read (S-7f-6a).
  for (unsigned i_layer = 0; i_layer != nof_layers; ++i_layer) {
    const auto& pattern = re_pattern[i_layer];
    for (unsigned i_symbol = 0; i_symbol != npt; ++i_symbol) {
      const unsigned   slot_sym = dmrs_sym[i_symbol];
      span<const cf_t> src      = grid.get_slice(i_layer * MAX_NSYMB_PER_SLOT + slot_sym);
      span<cf_t>       dst      = filtered_dst[i_layer * MAX_NOF_DMRS_SYMBOLS + i_symbol];
      unsigned         j        = 0;
      for (unsigned prb = 0; prb != nof_prb; ++prb) {
        pattern.for_each(0, pattern.size(), [&](unsigned pos) { dst[j++] = src[prb * NOF_SUBCARRIERS_PER_RB + pos]; });
      }
    }
  }
}

bool port_channel_estimator_metal_mmse_impl::complete_fd_td_estimation_stage()
{
  if (!stage_pending) {
    return true;
  }
  stage_pending = false;

#if defined(OCUDU_CE_TIME)
  const auto t_wait_begin = std::chrono::steady_clock::now();
#endif
  const bool ok = [&] {
    if (engine == nullptr) {
      return true;
    }
    // Which of the two completion routes this hop takes (OCUDU_CE_WAIT_TRACE, see the engine's
    // ce_wait_trace): the fused orders complete the lane's burst, every other route collects the
    // engine's own pending submission. The two are the whole routing question, and the answer is not
    // readable off the knob - see the note in complete_fd_td_estimation_stage()'s body.
    static const bool wait_trace_on = (std::getenv("OCUDU_CE_WAIT_TRACE") != nullptr);
    if (wait_trace_on) {
      std::fprintf(stderr,
                   "[ce_wait] complete_fd_td_estimation_stage: pending_fused_burst=%d has_pending=%d\n",
                   pending_fused_burst ? 1 : 0,
                   engine->has_pending() ? 1 : 0);
    }
    // The route this hop's dispatches took decides what completes them (S-7g-19):
    //  * burst: they are in the command buffer the equalizer and the demapper share. Normally the lane
    //    committed it before the estimator is asked to complete the hop, and both calls below are then
    //    no-ops. A caller that reads the estimates on the HOST is the exception, and the reason this is
    //    not just a wait: the demodulator completes the estimation BEFORE it submits the equalization on
    //    its not-in-place route (OCUDU_CE_CPU_CE, a missing device view), and so does the debug capture -
    //    nobody has committed the burst yet, and completing it here is what makes the two scalars below
    //    (sigma2, pilots_power) come from memory the GPU has written instead of from the previous hop's.
    //    Those dispatches are this engine's own - no other stage has encoded into the burst at either
    //    call site - so the early commit costs the overlap, not the ordering;
    //  * event and host_wait: they are in the engine's OWN command buffer, committed as soon as they were
    //    encoded. wait_pending() collects it, and on the in-place route (the lane burst waited for it
    //    through the back-end stage fence) it has long completed: the two scalars are then read from
    //    memory the GPU wrote, without the host having waited for it in the middle of the lane.
    return pending_fused_burst ? engine->complete_fused_burst() : engine->wait_pending();
  }();
  // The writers have completed: compare the groups whose build rode another command buffer, before the
  // unpack below reads the results (see pending_corr_check).
  if (ok) {
    run_pending_corr_checks();
  }

  // DIAGNOSTIC (OCUDU_CE_NV_CHECK=<band>): the published noise variance against the
  // extraction's OWN sigma2 slot, on the same hop, after the same wait.
  //
  // READ THE COMPARISON CORRECTLY: these two are NOT the same quantity. This estimator's device
  // reduction agrees with this estimator's own host reduction to 0.00e+00 (Test 12), so anything
  // this check reports is NOT a device-versus-host disagreement - it is the difference between two
  // ESTIMATOR ALGORITHMS, because the extraction's sigma2 slot belongs to the average estimator.
  // Test 9 measures that difference at 0.78 to 0.92 dB and states that it is not the invariant; the
  // 0.7948 this check prints on C_1047_17921 of corpus aillr_cap002 is the same fact on real data.
  // It used to say here that the two agree to a fraction of a dB by construction, which was wrong
  // about which two quantities were being compared, and a warning was briefly added to
  // device_noise_variance() claiming a device-side defect on the strength of it. That warning was
  // wrong and has been removed.
  //
  // Printed only when the ratio leaves the band, so a clean hop costs one compare and the timing of
  // the hop is not disturbed by a per-hop write. The band IS the argument so the instrument can be
  // proved to fire (band 1.001 prints nearly every hop) - an instrument that never speaks has to be
  // shown able to speak before its silence means anything.
  if (const char* nv_check = std::getenv("OCUDU_CE_NV_CHECK");
      (nv_check != nullptr) && (gpu_nv != nullptr) && (gpu_ls_sigma2 != nullptr)) {
    const double band    = std::strtod(nv_check, nullptr);
    const float  nv_dev  = gpu_nv[0];
    const float  s2_dev  = gpu_ls_sigma2[sigma2_base_ + kSigma2];
    const double nv_rat  = (s2_dev > 0.0F) ? (static_cast<double>(nv_dev) / s2_dev) : 1.0;
    if ((band <= 0.0) || !((nv_rat > 1.0 / band) && (nv_rat < band))) {
      std::fprintf(stderr,
                   "[nv_check] prb=%u npt=%u layers=%u | nv=%g sigma2=%g ratio=%.4g | power_sum=%g "
                   "mean=%g | nv_ready=%d ce_ready=%d published=%d | cfo=%.9g | h=%.6g,%.6g,%.6g\n",
                   last_stage_nof_prb,
                   deferred_fill.npt,
                   deferred_fill.nof_layers,
                   static_cast<double>(nv_dev),
                   static_cast<double>(s2_dev),
                   nv_rat,
                   static_cast<double>(gpu_ls_sigma2[sigma2_base_ + kPowerSum]),
                   static_cast<double>(gpu_ls_sigma2[sigma2_base_ + kPowerMean]),
                   gpu_nv_ready ? 1 : 0,
                   gpu_ce_ready ? 1 : 0,
                   (device_noise_variance() != nullptr) ? 1 : 0,
                   static_cast<double>(gpu_ls_cfo[cfo_slot_]),
                   static_cast<double>(gpu_h[0]),
                   static_cast<double>(gpu_h[1]),
                   static_cast<double>(gpu_h[2]));
    }
  }

  // TEMPORARY DIAGNOSTIC (OCUDU_CE_Y_HASH): the y slots as the host left them against the same
  // region as the GPU left it. Every other input of h = W . y has been compared and agrees (A^-1 and
  // W against host recomputations, R_hp bit for bit), so if this one reports a difference, whatever
  // rewrote y is the defect - and if it reports none, y is exonerated too and the apply kernel's own
  // read is the only thing left.
  if (const char* y_hash = std::getenv("OCUDU_CE_Y_HASH");
      (y_hash != nullptr) && (gpu_y != nullptr) && (ocudu_ce_y_hash_len != 0)) {
    // The argument is a BIAS added to the staged value before the comparison, so the probe can be
    // shown able to speak: 0 is the measurement, any non-zero value makes it report every hop.
    const double bias = std::strtod(y_hash, nullptr);
    double       acc  = 0.0;
    for (unsigned i = 0; i != ocudu_ce_y_hash_len; ++i) {
      acc += static_cast<double>(gpu_y[i]) * static_cast<double>(i + 1);
    }
    if (acc != ocudu_ce_y_hash_staged + bias) {
      std::fprintf(stderr,
                   "[y_hash] prb=%u len=%u staged=%.12e now=%.12e | the y slots the host staged are "
                   "NOT what the GPU left\n",
                   last_stage_nof_prb,
                   ocudu_ce_y_hash_len,
                   ocudu_ce_y_hash_staged,
                   acc);
    }
  }

  // Temporary experiment (OCUDU_CE_NV_OVERRIDE): replace the device noise variance with a known
  // value, to tell "the estimates are wrong" apart from "only the noise scale is wrong".
  if (const char* nv_env = std::getenv("OCUDU_CE_NV_OVERRIDE"); (nv_env != nullptr) && (gpu_nv != nullptr)) {
    gpu_nv[0] = std::strtof(nv_env, nullptr);
  }
#if defined(OCUDU_CE_TIME)
  mmse_stats().completion_wait_ns.fetch_add(
      static_cast<uint64_t>(
          std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t_wait_begin).count() * 1e3),
      std::memory_order_relaxed);
#endif
#if defined(OCUDU_CE_TIME)
  // The wait above is the rest of the GPU phase of a deferred hop: count it with everything the
  // stage measured before returning (see mmse_stats_accumulate()).
  if (deferred_stats.valid) {
    const auto   now     = std::chrono::steady_clock::now();
    const double wait_us = std::chrono::duration<double, std::micro>(now - deferred_wait_begin).count();
    mmse_stats_accumulate(deferred_stats.nof_prb,
                          deferred_stats.npt,
                          deferred_stats.hop_gpu,
                          deferred_stats.hop_nn,
                          deferred_stats.fallback_blocks,
                          deferred_stats.pre_stage_us,
                          deferred_stats.stage_us,
                          deferred_stats.submit_us,
                          deferred_stats.unpack_us,
                          deferred_stats.sigma2_us,
                          deferred_stats.corr_us,
                          deferred_stats.gpu_path_us,
                          engine_ready ? engine->last_gpu_wait_us() : 0.0,
                          deferred_stats.cpu_blocks_us,
                          deferred_stats.total_us,
                          wait_us);
    deferred_stats.valid = false;
  }
#endif
  if (!ok) {
    // A command buffer that failed after a successful submission cannot be recomputed here: the CPU
    // reference math that backs up a failed engine call would need the hop state this stage no
    // longer holds. Report it instead of leaving the consumer with the previous hop's estimates.
    logger.error("[mmse_ce] the deferred engine batch of this hop failed: its estimates are not valid");
    nof_pending_unpacks = 0;
    deferred_fill.valid = false;
    return false;
  }
#if defined(OCUDU_CE_TIME)
  const auto t_unpack2_begin = std::chrono::steady_clock::now();
#endif
  // Which symbols have to be in the host grid NOW: all of them whenever a host consumer may read
  // it, which is exactly when the DEVICE estimates do not cover this hop - the same signal the
  // demodulator reads (device_results_cover_last_estimate()), and measured: the split-tail route
  // takes the host route for every estimate it binds (ch_est device=0 staged=11), while the merged
  // route binds the device's (device=10593 host=0). The slot hopping is the other case: hop 0's
  // estimates must be out before hop 1's batch overwrites the device buffers they would come from.
  //
  // Whether the grid has to be complete BEFORE this call returns: true whenever a host consumer may
  // read it, which is exactly when the DEVICE estimates do not cover this hop - the same signal the
  // demodulator reads (device_results_cover_last_estimate()), and measured: the split-tail route
  // takes the host route for every estimate it binds (ch_est device=0 staged=11), while the merged
  // route binds the device's (device=10593 host=0). The slot hopping is the other case: hop 0's
  // estimates must be out before hop 1's batch overwrites the device buffers they would come from.
  //
  // Otherwise only the DM-RS symbols are unpacked (the hop statistics read their pilots) and the
  // rest waits for the first get_symbol_ch_estimate() call.
  const bool publish_all_grid = unpack_hopping || !gpu_ce_ready;
  // ... and not even those when every REPORTING value this hop publishes came from the device
  // (OCUDU_CE_HOST_GRID=0, see host_grid_published()): the hop statistics are the only reason the
  // DM-RS pilots are unpacked, so with both of them on the device the read-back has no consumer left.
  // A hop the device did NOT cover for either value keeps it - that is what makes HOST_GRID=0 a
  // measurement of the covered route rather than a switch that silently stales a value.
  const bool device_reports  = device_rsrp_valid && device_ta_valid;
  const bool host_grid_wanted = host_grid_published() || !device_reports;
  // The device's time alignment, read out of this hop's slot now that the batch that wrote it has
  // completed (the wait above). The slot is the one ta_attach_stage() reserved for THIS hop, which is
  // why it is a member and not derived from the rotating index (batch 5a's defect, one value over).
  if (device_ta_valid && (gpu_ta != nullptr)) {
    device_ta_s_ = gpu_ta[static_cast<std::size_t>(ta_slot_) * kTaPageFloats];
  }
  if (host_grid_wanted) {
    for (unsigned i = 0; i != nof_pending_unpacks; ++i) {
      const pending_unpack& u = pending_unpacks[i];
      unpack_engine_group(
          u.gb_start, u.n_blk, u.b_prb, u.nout, u.nof_layers, u.sys_offset, u.st, /*all_symbols=*/publish_all_grid);
    }
  }
  nof_host_unpacks = nof_pending_unpacks;
  host_unpacks     = pending_unpacks;
  // "Nothing unpacked yet" - either because only the DM-RS symbols were (the state the others wait
  // in) or because the A/B skipped all of them. Both are served by the same deferred unpack.
  host_grid_pending = !host_grid_wanted || !publish_all_grid;
#if defined(OCUDU_CE_TIME)
  mmse_stats().completion_unpack_ns.fetch_add(
      static_cast<uint64_t>(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() -
                                                                     t_unpack2_begin)
                                .count() *
                            1e3),
      std::memory_order_relaxed);
#endif
  nof_pending_unpacks = 0;

  // The grid is complete now: derive the buffers the hop statistics are computed from. NOT when
  // nothing was unpacked (OCUDU_CE_HOST_GRID=0): those values would be sampled from the previous
  // hop's grid - the buffer is shared, and this call no longer materializes it - and a stale rsrp is
  // worse than a missing one. The hop the lane publishes (the LLR, the estimates the device keeps)
  // does not depend on them; see host_grid_published().
  if (deferred_fill.valid && host_grid_wanted) {
#if defined(OCUDU_CE_TIME)
    const auto t_fill_begin = std::chrono::steady_clock::now();
#endif
    deferred_fill.fill(grid_est);
    deferred_fill.valid = false;
#if defined(OCUDU_CE_TIME)
    mmse_stats().completion_fill_ns.fetch_add(
        static_cast<uint64_t>(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() -
                                                                       t_fill_begin)
                                  .count() *
                              1e3),
        std::memory_order_relaxed);
#endif
  }

  // ---- K7+K6 CHECK (OCUDU_CE_TA_CHECK): does the device's time alignment equal the host's? -------
  //
  // Batch 5b's criterion, and the only thing that can say it: the device transforms the pilots it finds
  // in h (K7 places them, the DFT kernel transforms them, K6 reduces the profile) and the HOST's
  // estimator transforms the pilots sampled out of the grid those same estimates were unpacked into.
  // Both read the SAME estimates at the SAME REs, so what is left between them is the two transforms
  // and the refinement applied to each - which is why the tolerance is the resolution the transform
  // size, the spacing and the pilot stride set, not an epsilon.
  //
  // It MUST run after the host grid has been filled (see the K5 probe below for the same ordering
  // lesson), and it is only meaningful while the grid IS filled: with OCUDU_CE_HOST_GRID=0 there are no
  // host pilots to compare against, which is exactly why the device route exists.
  if (device_ta_valid && device_ta_s_.has_value() && host_grid_wanted && (ta_probe_stride != 0) &&
      (std::getenv("OCUDU_CE_TA_CHECK") != nullptr)) {
    const unsigned nlay = (gpu_ce_layers <= 4) ? gpu_ce_layers : 0U;
    const unsigned npt_p = (ta_probe_symbols <= MAX_NOF_DMRS_SYMBOLS) ? ta_probe_symbols : 0U;
    if ((nlay != 0U) && (npt_p != 0U) && (last_stage_nof_prb != 0U)) {
      std::atomic<uint32_t>& checks   = ta_probe_checks();
      std::atomic<uint32_t>& bad      = ta_probe_bad();
      std::atomic<double>&   worst_ns = ta_probe_worst_ns();
      // The host's own input, in the order the estimator enumerates it: symbol-major slices, and
      // within a slice the pilots of one PRB ascending, one PRB after another - the order
      // pending_fill::fill() and estimate_time_alignment() both use.
      std::array<std::vector<cf_t>, 4 * MAX_NOF_DMRS_SYMBOLS> host_pilots;
      unsigned                                                nof_slices = 0;
      unsigned                                                nof_pilots = 0;
      for (unsigned i_layer = 0; i_layer != nlay; ++i_layer) {
        const auto& pattern = last_stage_layer_re_pattern[i_layer];
        for (unsigned i_sym = 0; i_sym != npt_p; ++i_sym) {
          span<const cf_t> row = grid_est.get_slice(i_layer * MAX_NSYMB_PER_SLOT + unpack_dmrs_sym[i_sym]);
          std::vector<cf_t>& dst = host_pilots[nof_slices++];
          dst.clear();
          for (unsigned prb = 0; prb != last_stage_nof_prb; ++prb) {
            pattern.for_each(0, pattern.size(), [&](unsigned pos) { dst.push_back(row[prb * NOF_SUBCARRIERS_PER_RB + pos]); });
          }
          nof_pilots = static_cast<unsigned>(dst.size());
        }
      }
      if ((nof_slices != 0U) && (nof_pilots != 0U)) {
        modular_re_buffer_reader<cf_t, 64> view(nof_slices, nof_pilots);
        for (unsigned i = 0; i != nof_slices; ++i) {
          view.set_slice(i, span<const cf_t>(host_pilots[i].data(), host_pilots[i].size()));
        }
        // The HOST's own estimator, on the host's own pilots: the estimate the port published before
        // batch 5b moved it, which is the only reference that says the device reproduces it.
        const time_alignment_measurement host_ta =
            get_ta_estimator().estimate(view, ta_probe_stride, ta_probe_scs);
        const double dev_s  = static_cast<double>(*device_ta_s_);
        const double diff_ns = (host_ta.time_alignment - dev_s) * 1e9;
        const double res_ns  = host_ta.resolution * 1e9;
        const double adiff = std::fabs(diff_ns);
        double       prev  = worst_ns.load(std::memory_order_relaxed);
        while ((adiff > prev) && !worst_ns.compare_exchange_weak(prev, adiff)) {
        }
        const unsigned n_check = checks.fetch_add(1, std::memory_order_relaxed);
        const bool     ta_ok = (adiff <= res_ns);
        if (!ta_ok) {
          bad.fetch_add(1, std::memory_order_relaxed);
        }
        if ((n_check < 4) || !ta_ok) {
          std::fprintf(stderr,
                       "[ta_check] hop %u: device %+9.2f ns host %+9.2f ns diff %+7.2f (res %.2f) slices=%u "
                       "pilots=%u stride=%u %s\n",
                       n_check,
                       dev_s * 1e9,
                       host_ta.time_alignment * 1e9,
                       diff_ns,
                       res_ns,
                       nof_slices,
                       nof_pilots,
                       ta_probe_stride,
                       ta_ok ? "OK" : "MISMATCH");
        }
        // The running verdict, after EVERY comparison: the offline A/B (wip/ab_ta.sh) reads the last
        // one of these lines, so "how many hops were judged and how many were wrong" does not have to
        // be reconstructed from a per-hop log that may have been truncated.
        std::fprintf(stderr,
                     "[ta_check] total: %u checks, %u outside one resolution, worst %.2f ns\n",
                     checks.load(std::memory_order_relaxed),
                     bad.load(std::memory_order_relaxed),
                     worst_ns.load(std::memory_order_relaxed));
      }
    }
  }

  // ---- K5 CHECK (OCUDU_CE_RSRP_CHECK, temporary): does the device's sum equal the host's? --------
  //
  // 5a's correctness criterion, and the only thing that can say it: the device reduces the SAME h the
  // host's grid comes from (K3's reformat and the host's unpack both read it), so the two sums must
  // agree up to summation order - the device reduces in a threadgroup tree, the host sequentially.
  // A constant ratio here would mean the two are not reducing the same quantity, which is the mistake
  // that made the first attempt at this (over gpu_ls_smoothed, the SMOOTHED pilots) useless.
  //
  // It MUST run after the host grid has been unpacked and filled - BEFORE that, grid_est is the
  // previous hop's contents and the host sum reads 0, which is how this probe first reported a
  // failure that was entirely its own (the same ordering mistake as the earlier gpu_ls_smoothed
  // probe, wip/S11_batch2_recon.md 8.2).
  // The ring slot of the hop being COMPLETED, taken from the batch that carried it. Reading through
  // rsrp_block_last instead is what made a correct device reduction read back as 0: that member names
  // the hop being staged, and by now the estimator has staged later ones.
  const unsigned rsrp_slot_completed =
      (nof_host_unpacks != 0) ? host_unpacks[nof_host_unpacks - 1].rsrp_block : kNoRsrpBlock;
  const unsigned rsrp_floats_completed =
      (nof_host_unpacks != 0) ? host_unpacks[nof_host_unpacks - 1].rsrp_slots : 0U;

  // The hop's per-layer sums the DEVICE reduced, read out of the region the batch that carried them
  // reserved. compute_hop_finish() publishes these instead of accumulating the read-back grid (see
  // get_device_rsrp_sum()), which is the whole point of K5: the reporting values stop depending on
  // the device -> host read of the estimated grid.
  //
  // The batch's own region, not rsrp_base_: that member names the hop being STAGED, and a deferred
  // hop is completed after later ones have been staged (the same defect that made an early probe
  // read zeros out of a correct reduction).
  device_rsrp_sums_.fill(0.0F);
  if (device_rsrp_valid && (rsrp_slot_completed != kNoRsrpBlock) && (gpu_rsrp != nullptr) &&
      (rsrp_floats_completed != 0U)) {
    const unsigned nlay = gpu_ce_layers;
    const unsigned blks = rsrp_floats_completed / (nlay * 2U);
    for (unsigned l = 0; l != nlay; ++l) {
      float sum = 0.0F;
      for (unsigned b = 0; b != blks; ++b) {
        sum += gpu_rsrp[rsrp_slot_completed + (b * nlay + l) * 2U];
      }
      device_rsrp_sums_[l] = sum;
    }
  }
  if (device_rsrp_valid && (rsrp_slot_completed != kNoRsrpBlock) && (gpu_rsrp != nullptr) &&
      host_grid_wanted && (std::getenv("OCUDU_CE_RSRP_CHECK") != nullptr)) {
    const unsigned nlay  = gpu_ce_layers;
    const unsigned npt_c = unpack_npt;
    static std::atomic<uint32_t> checks{0};
    static std::atomic<uint32_t> bad{0};
    static std::atomic<uint32_t> same{0};
    static std::atomic<double>   worst{0.0};
    static std::atomic<float>    worst_dev{0.0F};
    static std::atomic<float>    worst_host{0.0F};
    static std::atomic<double>   worst_nre{0.0};
    unsigned host_nre_last = 0;
    for (unsigned l = 0; l != nlay; ++l) {
      // The device's sum for this layer: every block slot of the batch, pad slots included (they
      // must have reduced to zero, which is itself part of what this checks).
      // Every block slot of this hop's region: the standard blocks and, when the batch carries
      // one, the edge block's own slot(s). The kernel writes {sum, count} per (block slot, layer)
      // at region + slot * kRsrpSlots + layer * 2 - see ocudu_mmse_rsrp.metal.
      double dev = 0.0;
      for (unsigned b = 0; b != rsrp_floats_completed / (nlay * 2U); ++b) {
        dev += static_cast<double>(gpu_rsrp[rsrp_slot_completed + (b * nlay + l) * 2U]);
      }
      // The host's: the same grid_est the statistics are derived from, at the layer's own pilots.
      const auto& pattern = last_stage_layer_re_pattern[l];
      double host = 0.0;
      unsigned host_nre = 0;
      for (unsigned s = 0; s != npt_c; ++s) {
        span<const cf_t> row = grid_est.get_slice(l * MAX_NSYMB_PER_SLOT + unpack_dmrs_sym[s]);
        for (unsigned prb = 0; prb != last_stage_nof_prb; ++prb) {
          pattern.for_each(0, pattern.size(), [&](unsigned pos) {
            host += std::norm(row[prb * NOF_SUBCARRIERS_PER_RB + pos]);
            ++host_nre;
          });
        }
      }
      host_nre_last = host_nre;
      double dev_nre = 0.0;
      for (unsigned b = 0; b != rsrp_floats_completed / (nlay * 2U); ++b) {
        dev_nre += static_cast<double>(gpu_rsrp[rsrp_slot_completed + (b * nlay + l) * 2U + 1U]);
      }

      const double rel = (host != 0.0) ? std::fabs(dev - host) / host : 0.0;
      if (dev == host) {
        same.fetch_add(1, std::memory_order_relaxed);
      } else {
        bad.fetch_add(1, std::memory_order_relaxed);
      }
      if (rel > worst.load(std::memory_order_relaxed)) {
        worst.store(rel, std::memory_order_relaxed);
        worst_dev.store(static_cast<float>(dev), std::memory_order_relaxed);
        worst_host.store(static_cast<float>(host), std::memory_order_relaxed);
        worst_nre.store(dev_nre, std::memory_order_relaxed);
      }
    }
    // One raw dump of the device block on the FIRST hop, so "the kernel did not run" and "the
    // kernel ran but indexed elsewhere" are told apart instead of guessed at.
    if (checks.load(std::memory_order_relaxed) == 0U) {
      std::fprintf(stderr,
                   "[rsrp_raw] region=%u slots=%u layers=%u |",
                   rsrp_slot_completed,
                   rsrp_floats_completed,
                   nlay);
      for (unsigned b = 0; b != rsrp_floats_completed / (nlay * 2U); ++b) {
        for (unsigned l = 0; l != nlay; ++l) {
          std::fprintf(stderr, " [%u][%u]=%.6e nre=%.0f", b, l,
                       static_cast<double>(gpu_rsrp[rsrp_slot_completed + (b * nlay + l) * 2U]),
                       static_cast<double>(gpu_rsrp[rsrp_slot_completed + (b * nlay + l) * 2U + 1U]));
        }
      }
      std::fprintf(stderr, "\n");
    }
    const uint32_t n = checks.fetch_add(1, std::memory_order_relaxed) + 1U;
    if ((n == 1U) || ((n % 500U) == 0U)) {
      std::fprintf(stderr,
                   "[rsrp_check] hops=%u layers=%u npt=%u blocks=%u | non-identical %u | bit-identical %u | "
                   "worst rel %.3e (dev %.9e host %.9e) | host_nre %u dev_nre %.0f\n",
                   n,
                   nlay,
                   npt_c,
                   reformat_blocks_last,
                   bad.load(std::memory_order_relaxed),
                   same.load(std::memory_order_relaxed),
                   worst.load(std::memory_order_relaxed),
                   static_cast<double>(worst_dev.load(std::memory_order_relaxed)),
                   static_cast<double>(worst_host.load(std::memory_order_relaxed)),
                   host_nre_last,
                   static_cast<double>(worst_nre.load(std::memory_order_relaxed)));
    }
  }

  return true;
}

std::optional<float> port_channel_estimator_metal_mmse_impl::get_device_rsrp_sum(unsigned i_layer) const
{
  // Only for the hop that just completed: device_rsrp_sums_ is written by
  // complete_fd_td_estimation_stage(), which compute_hop_finish() runs immediately before it asks.
  if (!device_rsrp_valid || (i_layer >= device_rsrp_sums_.size())) {
    return std::nullopt;
  }
  if (std::getenv("OCUDU_CE_RSRP_ROUTE") != nullptr) {
    // IS THE ESTIMATE ITSELF BROKEN, OR ONLY THE SUM OF IT? (2026-11-01.) The reduction kernel contains no
    // division, so a NaN sum means one of two things: the estimates it summed already held a NaN, or it read a
    // slot that was never written. Those have different repairs, and this scan separates them by looking at the
    // estimates the engine is about to hand on.
    unsigned       bad_re      = 0;
    unsigned       seen        = 0;
    const auto*    est         = reinterpret_cast<const cbf16_t*>(gpu_ce);
    const unsigned total_re    = gpu_ce_total_re;
    const unsigned layers      = gpu_ce_layers;
    for (unsigned i = 0; (i != total_re * layers) && (seen != 4096); ++i, ++seen) {
      // bfloat16 is the top half of a float32, so widening it is a shift and the finiteness test is exact.
      const uint32_t re_bits = static_cast<uint32_t>(est[i].real.value()) << 16;
      const uint32_t im_bits = static_cast<uint32_t>(est[i].imag.value()) << 16;
      float          re      = 0.0F;
      float          im      = 0.0F;
      std::memcpy(&re, &re_bits, sizeof(re));
      std::memcpy(&im, &im_bits, sizeof(im));
      if (!std::isfinite(re) || !std::isfinite(im)) {
        ++bad_re;
      }
    }
    std::fprintf(stderr, "[rsrp_route] h total_re=%u layers=%u scanned=%u non_finite=%u\n", total_re, layers, seen,
                 bad_re);
  }
  return device_rsrp_sums_[i_layer];
}

std::optional<ch_est_device_view> port_channel_estimator_metal_mmse_impl::get_device_ch_estimates(
    unsigned i_symbol,
    unsigned tx_layer) const
{
  if (!gpu_ce_ready || (i_symbol >= MAX_NSYMB_PER_SLOT) || (tx_layer >= gpu_ce_layers)) {
    return std::nullopt;
  }
  ch_est_device_view view;
  view.data       = reinterpret_cast<const cbf16_t*>(gpu_ce);
  view.offset     = re_offsets[i_symbol];
  view.nof_re     = re_offsets[i_symbol + 1] - re_offsets[i_symbol];
  view.total_re   = gpu_ce_total_re;
  view.nof_layers = gpu_ce_layers;
  return view;
}

void port_channel_estimator_metal_mmse_impl::get_symbol_ch_estimate(span<cbf16_t> symbol,
                                                                    unsigned      i_symbol,
                                                                    unsigned      tx_layer) const
{
  // A host consumer asked for the estimates: materialize the part of the grid the completion left
  // to whoever needed it (see materialize_host_grid()).
  materialize_host_grid();
  span<const cf_t> src = grid_est.get_slice(tx_layer * MAX_NSYMB_PER_SLOT + i_symbol);
  ocudu_assert(symbol.size() == src.size(), "Invalid symbol buffer size.");
  for (unsigned i = 0; i != src.size(); ++i) {
    symbol[i] = to_cbf16(src[i]);
  }
}

void port_channel_estimator_metal_mmse_impl::get_symbol_ch_estimate(
    span<cbf16_t>                              symbol,
    unsigned                                   i_symbol,
    unsigned                                   tx_layer,
    const bounded_bitset<MAX_NOF_SUBCARRIERS>& re_mask) const
{
  // See the other overload: this is a host consumer of the estimates.
  materialize_host_grid();
  span<const cf_t> src = grid_est.get_slice(tx_layer * MAX_NSYMB_PER_SLOT + i_symbol);
  unsigned         j   = 0;
  re_mask.for_each(0, re_mask.size(), [&](unsigned i_re) { symbol[j++] = to_cbf16(src[i_re]); });
}
