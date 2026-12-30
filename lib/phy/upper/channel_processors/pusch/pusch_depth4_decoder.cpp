// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "pusch_depth4_decoder.h"

#if defined(OCUDU_HAVE_DEPTH3_ENGINE)

#include "ocudu_coreml_nn_engine.h"
#include "ocudu/ocudulog/ocudulog.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <vector>

using namespace ocudu;

namespace {

/// The decode-only depth-4 model: one engine per process, loaded on first eligible reception.
std::once_flag                           depth4_once;
std::unique_ptr<metal::coreml_nn_engine> depth4_engine;
bool                                     depth4_ready = false;

/// Coverage counters for the OTA report: eligible attempts and model-CRC successes. An eligible attempt that
/// fails its CRC falls back to the classical decoder, so it is an attempt but not a success.
std::atomic<uint64_t> depth4_attempts{0};
std::atomic<uint64_t> depth4_successes{0};

/// \brief Dumps one interesting depth4 call for offline analysis.
///
/// Interesting = the all-zero degeneration on a non-zero input, or a model CRC failure. The file is a small
/// header followed by the rate-matched LLRs (int8), the model input soft (fp16, full 68x96 codeword order),
/// the model output bits (fp16, same layout) and the hard bits written to cb_data (uint8, msg_length).
/// Enabled only by OCUDU_DEPTH4_DUMP_DIR; a missing/unwritable directory is silently ignored.
void dump_depth4_call(const char*                      dir,
                      bool                             degenerate,
                      bool                             crc_ok,
                      bool                             predicted,
                      uint64_t                         attempt,
                      unsigned                         filler,
                      unsigned                         significant,
                      unsigned                         ones,
                      span<const log_likelihood_ratio> rm_buffer,
                      const std::vector<__fp16>&       soft,
                      const std::vector<__fp16>&       out_bits,
                      const bit_buffer&                cb_data)
{
  // Default to /tmp/depth4_dump so a manually started gNB still captures the degenerate/CRC-fail calls;
  // OCUDU_DEPTH4_DUMP_DIR (or the M3 script's $LOG.dump) overrides it.
  if ((dir == nullptr) || (*dir == '\0')) {
    dir = "/tmp/depth4_dump";
  }
  ::mkdir(dir, 0755);
  static std::atomic<uint64_t> dump_seq{0};
  char                         path[1024];
  std::snprintf(path,
                sizeof(path),
                "%s/depth4_%llu_%llu_%s.bin",
                dir,
                static_cast<unsigned long long>(attempt),
                static_cast<unsigned long long>(++dump_seq),
                degenerate ? "degenerate" : "crcfail");
  std::FILE* file = std::fopen(path, "wb");
  if (file == nullptr) {
    return;
  }
  const uint32_t header[12] = {0x4434444DU,
                               96U,
                               static_cast<uint32_t>(cb_data.size()),
                               filler,
                               significant,
                               ones,
                               crc_ok ? 1U : 0U,
                               predicted ? 1U : 0U,
                               static_cast<uint32_t>(rm_buffer.size()),
                               static_cast<uint32_t>(soft.size()),
                               static_cast<uint32_t>(out_bits.size()),
                               degenerate ? 1U : 0U};
  std::fwrite(header, sizeof(header), 1, file);
  std::vector<int8_t> rm(rm_buffer.size());
  for (unsigned i = 0; i != rm_buffer.size(); ++i) {
    rm[i] = static_cast<int8_t>(rm_buffer[i].to_int());
  }
  std::fwrite(rm.data(), sizeof(int8_t), rm.size(), file);
  std::fwrite(soft.data(), sizeof(__fp16), soft.size(), file);
  std::fwrite(out_bits.data(), sizeof(__fp16), out_bits.size(), file);
  std::vector<uint8_t> bits(cb_data.size());
  for (unsigned i = 0; i != cb_data.size(); ++i) {
    bits[i] = cb_data.extract<uint8_t>(i, 1);
  }
  std::fwrite(bits.data(), sizeof(uint8_t), bits.size(), file);
  std::fclose(file);
  ocudulog::fetch_basic_logger("PHY").warning(
      "depth4: dumped {} (degenerate={} crc_ok={} ones={})", path, degenerate, crc_ok, ones);
}

void init_depth4_engine()
{
  const char* path  = std::getenv("OCUDU_DEPTH4_MODEL");
  const bool  debug = (std::getenv("OCUDU_DEPTH4_DEBUG") != nullptr);
  if ((path == nullptr) || (*path == '\0')) {
    // The model path is opt-in: without OCUDU_DEPTH4_MODEL every CB stays classical. Say so once, under the
    // same flag that prints the gate lines, so a capture leg can tell "off" from "no block matched": a
    // stale exported OCUDU_DEPTH4_MODEL from an earlier depth4 leg is otherwise invisible except through a
    // gate line whose reason is full_length/rv/... instead of model_not_ready (measured 2026-12-13).
    if (debug) {
      std::fprintf(stderr, "depth4: model path OFF (OCUDU_DEPTH4_MODEL unset); every CB stays classical\n");
    }
    return;
  }
  auto engine = std::make_unique<metal::coreml_nn_engine>();
  if (!engine->init_depth4(path)) {
    ocudulog::fetch_basic_logger("PHY").error("depth4: model '{}' could not be bound; LDPC decode stays classical",
                                              path);
    return;
  }
  depth4_engine = std::move(engine);
  depth4_ready  = true;
  // The leg log has to say which Core ML tier it asked for: `all` may land on the fp16 ANE/GPU path, where
  // the same blocks come out all-zero while `cpu` is exact (D68), and Core ML never reports the choice back.
  const char* units  = std::getenv("OCUDU_DEPTH4_COMPUTE_UNITS");
  const char* sample = std::getenv("OCUDU_DEPTH4_SAMPLE");
  ocudulog::fetch_basic_logger("PHY").info("depth4: decode-only model bound from '{}' (compute units: {}, sample: {})",
                                           path,
                                           ((units != nullptr) && (*units != '\0')) ? units : "all",
                                           ((sample != nullptr) && (*sample != '\0')) ? sample : "1");
}

} // namespace

bool ocudu::depth4_model_ready()
{
  std::call_once(depth4_once, init_depth4_engine);
  return depth4_ready;
}

bool ocudu::depth4_decode_bits(bit_buffer&                      cb_data,
                               span<const log_likelihood_ratio> rm_buffer,
                               unsigned                         nof_filler_bits,
                               crc_calculator*                  crc)
{
  constexpr unsigned NOF_COLUMNS   = 68;
  constexpr unsigned NOF_PUNCTURED = 2;
  constexpr unsigned Z             = 96;

  std::call_once(depth4_once, init_depth4_engine);
  const bool debug = (std::getenv("OCUDU_DEPTH4_DEBUG") != nullptr);
  if (debug) {
    std::fprintf(stderr,
                 "depth4 helper: enter z=%u rm=%zu crc=%p ready=%d\n",
                 Z,
                 rm_buffer.size(),
                 static_cast<const void*>(crc),
                 depth4_ready);
  }
  if (!depth4_ready || (crc == nullptr) || (rm_buffer.size() != 66U * Z)) {
    if (debug) {
      std::fprintf(stderr,
                   "depth4 helper: early_return ready=%d crc=%p rm=%zu expected=%u\n",
                   depth4_ready,
                   static_cast<const void*>(crc),
                   rm_buffer.size(),
                   66U * Z);
    }
    return false;
  }

  // The model takes the FULL codeword order: the first 2Z systematic bits are punctured (erasures), then
  // the 66Z rate-matched soft buffer. This is the same convention as depth4_ldpc.assembly_layout.
  std::vector<__fp16> soft(NOF_COLUMNS * Z, static_cast<__fp16>(0));
  for (unsigned i = 0; i != rm_buffer.size(); ++i) {
    soft[NOF_PUNCTURED * Z + i] = static_cast<__fp16>(rm_buffer[i].to_int());
  }
  // The filler bits are KNOWN zeros, not erasures: the classical LDPC decoder gets that from
  // `nof_filler_bits`, but the model only sees soft values, so the host must write the strong
  // positive LLR here. They are the last `nof_filler_bits` information bits (the end of the
  // systematic section, immediately before the parity).
  for (unsigned i = 0; i != nof_filler_bits; ++i) {
    soft[cb_data.size() - nof_filler_bits + i] = static_cast<__fp16>(64.0F);
  }
  std::vector<__fp16> out_soft(NOF_COLUMNS * Z);
  std::vector<__fp16> out_bits(NOF_COLUMNS * Z);

  metal::coreml_nn_engine::depth4_input in;
  in.soft = reinterpret_cast<const uint16_t*>(soft.data());
  in.z    = Z;
  metal::coreml_nn_engine::depth4_output out;
  out.soft                 = reinterpret_cast<uint16_t*>(out_soft.data());
  out.bits                 = reinterpret_cast<uint16_t*>(out_bits.data());
  const uint64_t attempt   = ++depth4_attempts;
  const bool     predicted = depth4_engine->predict_depth4(in, out);
  if (debug) {
    std::fprintf(stderr, "depth4 helper: z=%u rm=%zu predicted=%d\n", Z, rm_buffer.size(), predicted);
  }
  if (!predicted) {
    if ((attempt == 1) || ((attempt % 100U) == 0)) {
      ocudulog::fetch_basic_logger("PHY").info("depth4: attempt={} model_call=FAIL (classical fallback)", attempt);
    }
    return false;
  }

  const unsigned nof_bits = cb_data.size();
  if (nof_bits > NOF_COLUMNS * Z) {
    return false;
  }
  for (unsigned i = 0; i != nof_bits; ++i) {
    cb_data.insert((static_cast<float>(out_bits[i]) >= 0.5F) ? 1U : 0U, i, 1);
  }
  const unsigned nof_significant = nof_bits - nof_filler_bits;
  unsigned       ones            = 0;
  for (unsigned i = 0; i != nof_bits; ++i) {
    ones += cb_data.extract<uint8_t>(i, 1);
  }
  // The all-zero CB is a valid CRC codeword (its CRC is 0), so a crc=1 on all-zero bits does not prove the
  // model decoded the transmitted data. If the input carries any negative LLR (a transmitted 1) and the model
  // still returns all-zero, reject and let the classical decoder run; the all-zero padding CB has a
  // non-negative input and is still accepted. (Measured 2026-12-11: free-AMC Z=96 legs produced repeated
  // ones=0 crc=1 blocks with non-zero input while real blocks had ones~900.)
  if (ones == 0) {
    bool any_negative = false;
    for (unsigned i = 0; i != rm_buffer.size(); ++i) {
      if (rm_buffer[i].to_int() < 0) {
        any_negative = true;
        break;
      }
    }
    if (any_negative) {
      if (debug) {
        std::fprintf(stderr, "depth4 helper: all-zero output with non-zero input; classical fallback\n");
      }
      dump_depth4_call(std::getenv("OCUDU_DEPTH4_DUMP_DIR"),
                       true,
                       false,
                       predicted,
                       attempt,
                       nof_filler_bits,
                       nof_significant,
                       ones,
                       rm_buffer,
                       soft,
                       out_bits,
                       cb_data);
      return false;
    }
  }
  const bool crc_ok = (crc->calculate(cb_data.first(nof_significant)) == 0);
  if (debug) {
    std::fprintf(stderr,
                 "depth4 helper: nof_bits=%u filler=%u significant=%u ones=%u crc=%d\n",
                 nof_bits,
                 nof_filler_bits,
                 nof_significant,
                 ones,
                 crc_ok);
  }
  if (crc_ok) {
    ++depth4_successes;
  } else {
    dump_depth4_call(std::getenv("OCUDU_DEPTH4_DUMP_DIR"),
                     false,
                     false,
                     predicted,
                     attempt,
                     nof_filler_bits,
                     nof_significant,
                     ones,
                     rm_buffer,
                     soft,
                     out_bits,
                     cb_data);
  }
  if ((attempt == 1) || ((attempt % 100U) == 0)) {
    ocudulog::fetch_basic_logger("PHY").info(
        "depth4: attempts={} successes={} last={}", attempt, depth4_successes.load(), crc_ok ? "ok" : "fallback");
  }
  return crc_ok;
}

#endif // OCUDU_HAVE_DEPTH3_ENGINE
