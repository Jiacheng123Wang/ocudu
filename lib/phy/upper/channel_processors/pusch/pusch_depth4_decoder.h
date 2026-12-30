// SPDX-FileCopyrightText: Copyright (C) 2026 Jiacheng Wang
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#pragma once

#include "ocudu/adt/bit_buffer.h"
#include "ocudu/adt/span.h"
#include "ocudu/phy/upper/channel_coding/crc_calculator.h"
#include "ocudu/phy/upper/log_likelihood_ratio.h"

namespace ocudu {

#if defined(OCUDU_HAVE_DEPTH3_ENGINE)
/// \brief Runs the decode-only depth-4 model and checks the codeblock CRC.
///
/// The model takes the full BG1 Z=96 codeword order: the first 2Z bits are punctured (erasures) and the
/// remaining 66Z are the rate-matched soft buffer. \p cb_data receives the model's hard decisions for the
/// systematic part and is then checked with \p crc over the first `cb_data.size() - nof_filler_bits` bits.
///
/// \return True when the model ran AND the CRC matches; false on a model failure or a CRC mismatch (the caller
///         must fall back to the classical LDPC decoder on the same rate-matched buffer).
bool depth4_decode_bits(bit_buffer&                       cb_data,
                        span<const log_likelihood_ratio>  rm_buffer,
                        unsigned                          nof_filler_bits,
                        crc_calculator*                   crc);

/// \brief Whether the depth-4 model could be bound from `OCUDU_DEPTH4_MODEL` (loads on first call).
bool depth4_model_ready();
#endif

} // namespace ocudu
