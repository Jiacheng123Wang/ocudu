// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace ocudu {
namespace metal {
class coreml_nn_engine;
}
} // namespace ocudu

namespace ocudu {

/// \brief Shares loaded depth-3 Core ML engines across the PUSCH receiver arms of one upper PHY.
///
/// The ANE is one resource; duplicate engines add memory, worker threads and keepalive traffic. The cache shares
/// immutable engines and leaves per-arm input/output scratch private.
///
/// The cache is the default. \c OCUDU_DEPTH3_SHARED_ENGINE=0 (or false/off/no) opts out and restores one engine
/// stock per receiver arm. A caller mutex in the engine serialises shared predictions; a failed load is cached
/// as nullptr and its missing-bundle diagnostic appears once.
class pusch_depth3_engine_cache
{
public:
  /// Returns the engine bound to \p path, loading it on the first request. Returns nullptr if the bundle cannot
  /// be loaded. The returned pointer is shared by all arms; callers must not keep it after the cache is destroyed.
  std::shared_ptr<metal::coreml_nn_engine> get(const std::string& path);

  /// Number of model paths that loaded successfully. Failed paths remain cached as nullptr and are not counted.
  size_t loaded_count() const;

private:
  mutable std::mutex                                                        mutex;
  std::unordered_map<std::string, std::shared_ptr<metal::coreml_nn_engine>> engines;
};

/// \brief Whether the shared depth-3 engine cache is enabled.
///
/// Enabled when \c OCUDU_DEPTH3_SHARED_ENGINE is unset or empty; also enabled for 1/true/on/yes. Explicit
/// 0/false/off/no opts out. This is the single parser used by the upper PHY and the direct PUSCH factory.
bool depth3_shared_engine_enabled();

} // namespace ocudu
