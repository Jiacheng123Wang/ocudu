// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI
// Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

#include "pusch_depth3_engine_cache.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>

#if defined(OCUDU_HAVE_DEPTH3_ENGINE)
#include "ocudu_coreml_nn_engine.h"
#endif

namespace ocudu {

bool depth3_shared_engine_enabled()
{
  const char* env = std::getenv("OCUDU_DEPTH3_SHARED_ENGINE");
  if (env == nullptr || env[0] == '\0') {
    return true;
  }
  std::string value(env);
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
  return !((value == "0") || (value == "false") || (value == "off") || (value == "no"));
}

std::shared_ptr<metal::coreml_nn_engine> pusch_depth3_engine_cache::get(const std::string& path)
{
  std::lock_guard<std::mutex> lock(mutex);
  auto                        it = engines.find(path);
  if (it != engines.end()) {
    return it->second;
  }

#if defined(OCUDU_HAVE_DEPTH3_ENGINE)
  auto engine = std::make_shared<metal::coreml_nn_engine>();
  if (!engine->init_depth3(path.c_str())) {
    engine.reset();
  }
#else
  std::shared_ptr<metal::coreml_nn_engine> engine;
#endif

  engines.emplace(path, engine);
  return engine;
}

size_t pusch_depth3_engine_cache::loaded_count() const
{
  std::lock_guard<std::mutex> lock(mutex);
  size_t                      loaded = 0;
  for (const auto& entry : engines) {
    loaded += (entry.second != nullptr) ? 1U : 0U;
  }
  return loaded;
}

} // namespace ocudu
