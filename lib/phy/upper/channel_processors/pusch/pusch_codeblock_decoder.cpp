// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "pusch_codeblock_decoder.h"

#include "pusch_depth4_decoder.h"

#include <chrono>
#include <cstdlib>

using namespace ocudu;

#if defined(OCUDU_HAVE_DEPTH3_ENGINE)
namespace {

bool depth4_eligible(const codeblock_metadata& metadata, unsigned msg_length, bool new_data, crc_generator_poly crc_poly)
{
  const bool model_ready = depth4_model_ready();
  // The debug line is printed for the Z=96 candidates only: every other geometry is a guaranteed gate
  // reject, and printing it per codeblock turns a multi-minute iperf leg into tens of MB of noise
  // (measured 2026-12-11: 43.9 MB of console for a 5.9 min leg).
  if ((std::getenv("OCUDU_DEPTH4_DEBUG") != nullptr) && (metadata.cb_specific.full_length == 66U * 96U)) {
    std::fprintf(stderr,
                 "depth4 gate: model=%d new_data=%d bg=%d rv=%u full=%u rm=%u Nref=%u msg=%u crc=%u\n",
                 model_ready, new_data, static_cast<int>(metadata.tb_common.base_graph), metadata.tb_common.rv,
                 metadata.cb_specific.full_length, metadata.cb_specific.rm_length, metadata.tb_common.Nref, msg_length,
                 static_cast<unsigned>(crc_poly));
  }
  if (!model_ready || !new_data) {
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
  static const auto start     = std::chrono::steady_clock::now();
  const char*       grace_env = std::getenv("OCUDU_DEPTH4_STARTUP_GRACE_S");
  const unsigned    grace_s   = (grace_env != nullptr) ? std::strtoul(grace_env, nullptr, 10) : 30U;
  if (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count() < grace_s) {
    return false;
  }
  return true;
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
  if (depth4_eligible(metadata, cb_data.size(), new_data, crc_poly)) {
    crc_calculator* depth4_crc = select_crc(crc_poly);
    if (depth4_decode_bits(cb_data, rm_buffer, metadata.cb_specific.nof_filler_bits, depth4_crc)) {
      last_depth4 = true;
      return 0U;
    }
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
