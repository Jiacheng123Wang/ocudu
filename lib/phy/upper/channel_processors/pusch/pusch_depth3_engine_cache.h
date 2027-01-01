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
/// OCUDU_DEPTH3_SHARED_ENGINE selects the cache. A caller mutex in the engine serialises shared predictions; a
/// failed load is cached as nullptr and its missing-bundle diagnostic appears once.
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

} // namespace ocudu
