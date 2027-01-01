// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief Checks that a shared depth-3 engine keeps concurrent callers' work separate.
///
/// The shared-engine path in the PUSCH factory hands one Core ML engine to several receiver arms. The engine's
/// worker has one job slot, so its public prediction entry points must serialise callers. This tool loads one
/// engine through the same cache the factory uses, verifies that two cache lookups return the same object, and
/// then runs two threads with different inputs/outputs against it. Every thread's result is compared with a
/// serial baseline of its own input.
///
/// Usage: depth3_engine_concurrency_check <model.mlmodelc> [threads] [iterations]

#include "ocudu_coreml_nn_engine.h"
#include "pusch_depth3_engine_cache.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

using namespace ocudu;

namespace {

void fill_input(std::vector<__fp16>& plane, unsigned seed)
{
  std::mt19937                          generator(seed);
  std::uniform_real_distribution<float> distribution(-1.0F, 1.0F);
  for (__fp16& value : plane) {
    value = static_cast<__fp16>(distribution(generator));
  }
}

struct buffers {
  std::vector<__fp16>   plane;
  std::vector<uint16_t> llr;
  std::vector<uint16_t> noise;
  std::vector<uint16_t> ch;
  std::vector<uint16_t> dmrs;

  metal::coreml_nn_engine::depth3_input  in;
  metal::coreml_nn_engine::depth3_output out;

  /// Point the inputs/outputs at this object's own vectors. A move/copy of the surrounding buffers would
  /// otherwise leave the pointers attached to another allocation; callers rebind after moving.
  void bind()
  {
    in.plane          = reinterpret_cast<const uint16_t*>(plane.data());
    out.llr           = llr.data();
    out.post_eq_noise = noise.data();
    out.ch_est        = ch.empty() ? nullptr : ch.data();
    out.dmrs_noise    = dmrs.empty() ? nullptr : dmrs.data();
  }
};

buffers make_buffers(const metal::coreml_nn_engine& engine, unsigned seed)
{
  const unsigned nsc         = engine.depth3_nsc();
  const unsigned in_channels = engine.depth3_input_channels();
  const unsigned bits        = engine.depth3_bits_per_symbol();
  bool           has_ch      = false;
  bool           has_dmrs    = false;
  engine.depth3_has_reporting_heads(has_ch, has_dmrs);

  buffers b;
  b.plane.resize(static_cast<size_t>(nsc) * 14U * in_channels);
  b.llr.resize(static_cast<size_t>(nsc) * 14U * bits);
  b.noise.resize(static_cast<size_t>(nsc) * 14U);
  if (has_ch) {
    b.ch.resize(static_cast<size_t>(nsc) * 2U * 14U);
  }
  if (has_dmrs) {
    b.dmrs.resize(1);
  }
  fill_input(b.plane, seed);
  b.in.nof_subcarriers  = nsc;
  b.out.bits_per_symbol = bits;
  b.bind();
  return b;
}

bool same(const std::vector<uint16_t>& lhs, const std::vector<uint16_t>& rhs)
{
  if (lhs.size() != rhs.size()) {
    return false;
  }
  if (lhs.empty()) {
    return true;
  }
  return std::memcmp(lhs.data(), rhs.data(), lhs.size() * sizeof(uint16_t)) == 0;
}

bool same(const buffers& lhs, const buffers& rhs)
{
  return same(lhs.llr, rhs.llr) && same(lhs.noise, rhs.noise) && same(lhs.ch, rhs.ch) && same(lhs.dmrs, rhs.dmrs);
}

} // namespace

int main(int argc, char** argv)
{
  if (argc < 2) {
    std::printf("usage: depth3_engine_concurrency_check <model.mlmodelc> [threads] [iterations]\n");
    return 2;
  }
  const char*    model_path  = argv[1];
  const unsigned nof_threads = (argc > 2) ? static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10)) : 2;
  const unsigned iterations  = (argc > 3) ? static_cast<unsigned>(std::strtoul(argv[3], nullptr, 10)) : 4;
  if (nof_threads < 2 || nof_threads > 8 || iterations == 0) {
    std::printf("usage: threads must be 2..8 and iterations > 0\n");
    return 2;
  }

  // One cache lookup is the factory's model path; the second lookup must return the same engine.
  pusch_depth3_engine_cache cache;
  auto                      engine = cache.get(model_path);
  auto                      again  = cache.get(model_path);
  if (engine == nullptr || again != engine || cache.loaded_count() != 1) {
    std::printf("CACHE_FAIL model=%s first=%s second_same=%s loaded=%zu\n",
                model_path,
                engine != nullptr ? "ok" : "null",
                again == engine ? "yes" : "no",
                cache.loaded_count());
    return 1;
  }
  std::printf("cache ok: one engine for %s (input channels=%u, nsc=%u, bits=%u)\n",
              model_path,
              engine->depth3_input_channels(),
              engine->depth3_nsc(),
              engine->depth3_bits_per_symbol());

  // Serial baseline, one input at a time. The seed fixes each input; the concurrent set is rebased on the
  // same seed below so the outputs are comparable.
  std::vector<buffers> expected;
  expected.reserve(nof_threads);
  for (unsigned i = 0; i != nof_threads; ++i) {
    expected.push_back(make_buffers(*engine, 0x5EED0000U + i));
    expected.back().bind();
    if (!engine->predict_depth3(expected.back().in, expected.back().out)) {
      std::printf("BASELINE_FAIL thread=%u\n", i);
      return 1;
    }
  }

  // Concurrent calls into the same shared engine. The output buffers and inputs are per-thread.
  std::vector<buffers> actual;
  actual.reserve(nof_threads);
  for (unsigned i = 0; i != nof_threads; ++i) {
    actual.push_back(make_buffers(*engine, 0x5EED0000U + i));
    actual.back().bind();
  }
  std::atomic<unsigned>    failed{0};
  std::atomic<bool>        go{false};
  std::vector<std::thread> threads;
  for (unsigned i = 0; i != nof_threads; ++i) {
    threads.emplace_back([&, i]() {
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (unsigned run = 0; run != iterations; ++run) {
        if (!engine->predict_depth3(actual[i].in, actual[i].out)) {
          failed.fetch_add(1, std::memory_order_relaxed);
          return;
        }
      }
    });
  }
  go.store(true, std::memory_order_release);
  for (std::thread& thread : threads) {
    thread.join();
  }
  if (failed.load() != 0) {
    std::printf("CONCURRENT_FAIL count=%u\n", failed.load());
    return 1;
  }

  bool all_same = true;
  for (unsigned i = 0; i != nof_threads; ++i) {
    if (!same(actual[i], expected[i])) {
      std::printf("OUTPUT_MISMATCH thread=%u\n", i);
      all_same = false;
    }
  }
  std::printf("%s: %u threads x %u iterations, outputs%s\n",
              all_same ? "PASS" : "FAIL",
              nof_threads,
              iterations,
              all_same ? " match the serial baseline" : " differ");
  return all_same ? 0 : 1;
}
