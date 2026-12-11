// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "pusch_codeblock_decoder.h"

#include "ocudu/ocudulog/ocudulog.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <vector>

#if defined(OCUDU_HAVE_DEPTH3_ENGINE)
// Apple-only: the decode-only depth-4 model (MIL build) is loaded by the same Core ML engine as the
// depth-3 receiver. The PUSCH processor target already links that engine and defines this macro when
// the depth-3 AI and Metal CHEST components are enabled; a non-Apple build compiles the classical path
// only and the getter always reports false.
#include "ocudu_coreml_nn_engine.h"
#endif

using namespace ocudu;

#if defined(OCUDU_HAVE_DEPTH3_ENGINE)
namespace {

/// The decode-only depth-4 model: one engine per process, loaded on first eligible reception.
std::once_flag depth4_once;
std::unique_ptr<metal::coreml_nn_engine> depth4_engine;
bool depth4_ready = false;

/// Coverage counters for the OTA report: eligible attempts and model-CRC successes. An eligible attempt that
/// fails its CRC falls back to the classical decoder, so it is an attempt but not a success.
std::atomic<uint64_t> depth4_attempts{0};
std::atomic<uint64_t> depth4_successes{0};

void init_depth4_engine()
{
  const char* path = std::getenv("OCUDU_DEPTH4_MODEL");
  if ((path == nullptr) || (*path == '\0')) {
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
  ocudulog::fetch_basic_logger("PHY").info("depth4: decode-only model bound from '{}'", path);
}

bool depth4_eligible(const codeblock_metadata& metadata, unsigned msg_length, bool new_data, crc_generator_poly crc_poly)
{
  std::call_once(depth4_once, init_depth4_engine);
  if (!depth4_ready || !new_data) {
    return false;
  }
  // One exact geometry for the first reference arm: BG1, Z=96, single CB is implied by the caller (one
  // codeblock per TB for the light link), no repetition (E <= N_cb), no limited buffer (Nref 0 or full).
  if (metadata.tb_common.base_graph != ldpc_base_graph_type::BG1) {
    return false;
  }
  if (metadata.tb_common.rv != 0) {
    return false;
  }
  if (metadata.cb_specific.full_length != 66U * 96U) {
    return false;
  }
  if (metadata.cb_specific.rm_length > metadata.cb_specific.full_length) {
    return false;
  }
  if ((metadata.tb_common.Nref != 0) && (metadata.tb_common.Nref < metadata.cb_specific.full_length)) {
    return false;
  }
  if (msg_length != metadata.cb_specific.full_length / 3U) {
    return false;
  }
  if ((crc_poly != crc_generator_poly::CRC16) && (crc_poly != crc_generator_poly::CRC24A)) {
    return false;
  }
  // Startup grace: the OTA attach window is not the place for a first model call (P0 plan section 2.2).
  static const auto start = std::chrono::steady_clock::now();
  const char*       grace_env = std::getenv("OCUDU_DEPTH4_STARTUP_GRACE_S");
  const unsigned    grace_s   = (grace_env != nullptr) ? std::strtoul(grace_env, nullptr, 10) : 30U;
  if (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count() < grace_s) {
    return false;
  }
  return true;
}

bool depth4_decode(bit_buffer&                       cb_data,
                   span<log_likelihood_ratio>        rm_buffer,
                   const codeblock_metadata&         metadata,
                   crc_calculator*                   crc)
{
  constexpr unsigned NOF_COLUMNS   = 68;
  constexpr unsigned NOF_PUNCTURED = 2;
  constexpr unsigned Z             = 96;

  if (rm_buffer.size() != 66U * Z) {
    return false;
  }

  // The model takes the FULL codeword order: the first 2Z systematic bits are punctured (erasures), then
  // the 66Z rate-matched soft buffer. This is the same convention as depth4_ldpc.assembly_layout.
  std::vector<__fp16> soft(NOF_COLUMNS * Z, static_cast<__fp16>(0));
  for (unsigned i = 0; i != rm_buffer.size(); ++i) {
    soft[NOF_PUNCTURED * Z + i] = static_cast<__fp16>(rm_buffer[i].to_int());
  }
  std::vector<__fp16> out_soft(NOF_COLUMNS * Z);
  std::vector<__fp16> out_bits(NOF_COLUMNS * Z);

  metal::coreml_nn_engine::depth4_input in;
  in.soft = reinterpret_cast<const uint16_t*>(soft.data());
  in.z    = Z;
  metal::coreml_nn_engine::depth4_output out;
  out.soft = reinterpret_cast<uint16_t*>(out_soft.data());
  out.bits = reinterpret_cast<uint16_t*>(out_bits.data());
  const uint64_t attempt = ++depth4_attempts;
  if (!depth4_engine->predict_depth4(in, out)) {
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
  const unsigned nof_significant = nof_bits - metadata.cb_specific.nof_filler_bits;
  const bool     crc_ok        = (crc->calculate(cb_data.first(nof_significant)) == 0);
  if (crc_ok) {
    ++depth4_successes;
  }
  if ((attempt == 1) || ((attempt % 100U) == 0)) {
    ocudulog::fetch_basic_logger("PHY").info("depth4: attempts={} successes={} last={}",
                                             attempt, depth4_successes.load(), crc_ok ? "ok" : "fallback");
  }
  return crc_ok;
}

} // namespace
#endif


void pusch_codeblock_decoder::rate_match(span<log_likelihood_ratio>       rm_buffer,
                                         span<const log_likelihood_ratio> cb_llrs,
                                         bool                             new_data,
                                         const codeblock_metadata&        metadata)
{
  dematcher->rate_dematch(rm_buffer, cb_llrs, new_data, metadata);
}

std::optional<unsigned> pusch_codeblock_decoder::decode(bit_buffer                       cb_data,
                                                        span<log_likelihood_ratio>       rm_buffer,
                                                        span<const log_likelihood_ratio> cb_llrs,
                                                        bool                             new_data,
                                                        ocudu::crc_generator_poly        crc_poly,
                                                        bool                             use_early_stop,
                                                        unsigned                         nof_ldpc_iterations,
                                                        const codeblock_metadata&        metadata)
{
  rate_match(rm_buffer, cb_llrs, new_data, metadata);

  last_depth4 = false;
#if defined(OCUDU_HAVE_DEPTH3_ENGINE)
  crc_calculator* depth4_crc = select_crc(crc_poly);
  if (depth4_eligible(metadata, cb_data.size(), new_data, crc_poly) &&
      depth4_decode(cb_data, rm_buffer, metadata, depth4_crc)) {
    last_depth4 = true;
    return 0U;
  }
#endif

  // Prepare LDPC decoder configuration.
  ldpc_decoder::configuration decoder_config;
  decoder_config.base_graph      = metadata.tb_common.base_graph;
  decoder_config.lifting_size    = metadata.tb_common.lifting_size;
  decoder_config.nof_filler_bits = metadata.cb_specific.nof_filler_bits;
  decoder_config.nof_crc_bits    = metadata.cb_specific.nof_crc_bits;
  decoder_config.max_iterations  = nof_ldpc_iterations;

  // Select CRC calculator.
  crc_calculator* crc = select_crc(crc_poly);
  ocudu_assert(crc != nullptr, "Invalid CRC calculator.");

  // Decode with early stop.
  if (use_early_stop) {
    return decoder->decode(cb_data, rm_buffer, crc, decoder_config);
  }

  // Without CRC early stop, first decode and skip the CRC if the syndrome check fails.
  std::optional<unsigned> decoder_result = decoder->decode(cb_data, rm_buffer, nullptr, decoder_config);
  if (!decoder_result.has_value()) {
    return std::nullopt;
  }

  // Discard filler bits for the CRC.
  unsigned nof_significant_bits = cb_data.size() - metadata.cb_specific.nof_filler_bits;
  if (crc->calculate(cb_data.first(nof_significant_bits)) == 0) {
    return nof_ldpc_iterations;
  }

  return std::nullopt;
}
