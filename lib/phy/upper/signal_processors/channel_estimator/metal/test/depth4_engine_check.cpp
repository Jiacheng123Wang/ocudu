// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

/// \file
/// \brief Checks the depth-4 decode entry point against the contract and a reference.
///
/// Three questions, in the order that matters:
///   1. does the bundle carry the contract: one fp16 `soft` input [1, 68, Z] and the outputs
///      `soft_out` and `bits` (init_depth4 refuses anything else);
///   2. did the pass actually write the outputs, and are the bits consistent with the soft;
///   3. with a reference vector file, do the hard bits equal the NumPy reference's bits.
///
/// The vector file is produced by `make_depth4_engine_vectors.py`:
///   magic (uint32 0x44345631), ncols, z, count, then for each vector:
///   soft (uint16 little-endian, ncols*z), expected_bits (uint8, ncols*z).
///
/// Usage: depth4_engine_check <model.mlmodelc> [vectors.bin] [repeats]

#include "ocudu_coreml_nn_engine.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

using namespace ocudu;

namespace {

constexpr uint32_t VECTOR_MAGIC = 0x44345631U;

double percentile(std::vector<double> values, double fraction)
{
  if (values.empty()) {
    return 0.0;
  }
  std::sort(values.begin(), values.end());
  const auto index = static_cast<size_t>(fraction * static_cast<double>(values.size() - 1));
  return values[index];
}

} // namespace

int main(int argc, char** argv)
{
  if (argc < 2) {
    std::printf("usage: depth4_engine_check <model.mlmodelc> [vectors.bin|-] [repeats]\n");
    return 2;
  }
  const char*    model_path   = argv[1];
  const char*    vectors_path = (argc > 2 && std::strcmp(argv[2], "-") != 0) ? argv[2] : nullptr;
  const unsigned repeats      = (argc > 3) ? static_cast<unsigned>(std::strtoul(argv[3], nullptr, 10)) : 20;

  metal::coreml_nn_engine engine;
  if (!engine.init_depth4(model_path)) {
    std::printf("INIT_FAIL %s\n", model_path);
    return 1;
  }
  const unsigned ncols = engine.depth4_nof_columns();
  const unsigned z     = engine.depth4_z();
  std::printf("init ok: %s (%u columns, Z=%u)\n", model_path, ncols, z);

  // A deterministic input for the no-vector mode, so two runs of this check see the same soft.
  std::vector<__fp16>             soft(static_cast<size_t>(ncols) * z);
  std::mt19937                    generator(20261210);
  std::normal_distribution<float> distribution(0.0F, 1.5F);
  for (__fp16& value : soft) {
    value = static_cast<__fp16>(distribution(generator));
  }

  std::vector<__fp16>                    out_soft(static_cast<size_t>(ncols) * z);
  std::vector<__fp16>                    out_bits(static_cast<size_t>(ncols) * z);
  metal::coreml_nn_engine::depth4_input  input;
  metal::coreml_nn_engine::depth4_output output;
  input.soft  = reinterpret_cast<const uint16_t*>(soft.data());
  input.z     = z;
  output.soft = reinterpret_cast<uint16_t*>(out_soft.data());
  output.bits = reinterpret_cast<uint16_t*>(out_bits.data());

  // 1) One pass with sentinels: prove the outputs were written and the bits are consistent.
  const __fp16 sentinel = static_cast<__fp16>(-12345.0F);
  std::fill(out_soft.begin(), out_soft.end(), sentinel);
  std::fill(out_bits.begin(), out_bits.end(), sentinel);
  if (!engine.predict_depth4(input, output)) {
    std::printf("PREDICT_FAIL\n");
    return 1;
  }
  size_t written_soft = 0;
  size_t written_bits = 0;
  size_t bad_bits     = 0;
  size_t inconsistent = 0;
  for (size_t i = 0; i != soft.size(); ++i) {
    written_soft += (out_soft[i] != sentinel) ? 1 : 0;
    written_bits += (out_bits[i] != sentinel) ? 1 : 0;
    const float bit = static_cast<float>(out_bits[i]);
    if ((bit != 0.0F) && (bit != 1.0F)) {
      ++bad_bits;
    }
    const bool expected = static_cast<float>(out_soft[i]) < 0.0F;
    if ((bit != 0.0F) != expected) {
      ++inconsistent;
    }
  }
  std::printf("write: soft=%zu/%zu bits=%zu/%zu bad_bits=%zu soft_bits_mismatch=%zu\n",
              written_soft,
              soft.size(),
              written_bits,
              soft.size(),
              bad_bits,
              inconsistent);

  // 2) A reference vector file, when given: compare the hard bits against NumPy.
  if (vectors_path != nullptr) {
    std::FILE* file = std::fopen(vectors_path, "rb");
    if (file == nullptr) {
      std::printf("VECTOR_OPEN_FAIL %s\n", vectors_path);
      return 1;
    }
    uint32_t header[4] = {0, 0, 0, 0};
    if (std::fread(header, sizeof(uint32_t), 4, file) != 4 || header[0] != VECTOR_MAGIC) {
      std::printf("VECTOR_HEADER_FAIL %s\n", vectors_path);
      std::fclose(file);
      return 1;
    }
    if (header[1] != ncols || header[2] != z) {
      std::printf("VECTOR_SHAPE_FAIL file=(%u,%u) model=(%u,%u)\n", header[1], header[2], ncols, z);
      std::fclose(file);
      return 1;
    }
    const size_t count          = header[3];
    size_t       total_mismatch = 0;
    for (size_t v = 0; v != count; ++v) {
      if (std::fread(soft.data(), sizeof(uint16_t), soft.size(), file) != soft.size()) {
        std::printf("VECTOR_READ_FAIL at %zu\n", v);
        std::fclose(file);
        return 1;
      }
      std::vector<uint8_t> expected(soft.size());
      if (std::fread(expected.data(), sizeof(uint8_t), expected.size(), file) != expected.size()) {
        std::printf("VECTOR_READ_FAIL at %zu\n", v);
        std::fclose(file);
        return 1;
      }
      if (!engine.predict_depth4(input, output)) {
        std::printf("PREDICT_FAIL at %zu\n", v);
        std::fclose(file);
        return 1;
      }
      size_t mismatch = 0;
      for (size_t i = 0; i != soft.size(); ++i) {
        mismatch += (static_cast<uint8_t>(out_bits[i]) != expected[i]) ? 1 : 0;
      }
      total_mismatch += mismatch;
      std::printf("vector %zu: bit_mismatch=%zu\n", v, mismatch);
    }
    std::fclose(file);
    std::printf("reference: %s (%zu vectors, %zu mismatched bits)\n",
                total_mismatch == 0 ? "PASS" : "FAIL",
                count,
                total_mismatch);
    return (total_mismatch == 0) ? 0 : 1;
  }

  // 3) Latency on the engine's own measurement point (worker thread, output backings).
  std::vector<double> timings;
  timings.reserve(repeats + 2);
  for (unsigned run = 0; run != repeats + 2; ++run) {
    if (!engine.predict_depth4(input, output)) {
      std::printf("PREDICT_FAIL at %u\n", run);
      return 1;
    }
    if (run >= 2) {
      timings.push_back(engine.last_predict_us());
    }
  }
  std::printf(
      "predict_us: p50=%.1f p99=%.1f n=%zu\n", percentile(timings, 0.50), percentile(timings, 0.99), timings.size());
  return (written_soft == soft.size() && written_bits == soft.size() && bad_bits == 0 && inconsistent == 0) ? 0 : 1;
}
