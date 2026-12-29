// SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
// SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
// SPDX-License-Identifier: BSD-3-Clause-Open-MPI

#pragma once

#include "baseband_gateway_buffer_test_doubles.h"
#include "ocudu/gateways/baseband/baseband_gateway_receiver.h"
#include <random>

namespace ocudu {

class baseband_gateway_receiver_spy : public baseband_gateway_receiver
{
public:
  struct entry_t {
    baseband_gateway_receiver::metadata metadata;
    baseband_gateway_buffer_read_only   data;
    /// \brief First sample the radio wrote for this call.
    ///
    /// The caller hands the receiver a view of its receive buffer (see
    /// baseband_gateway_buffer_writer_view), so this is where the block lands inside that buffer -
    /// which is what a receive policy that fills one buffer across several calls is judged on.
    const ci16_t* write_ptr = nullptr;
  };

  baseband_gateway_receiver_spy()
  {
    std::mt19937                          rgen;
    std::uniform_real_distribution<float> sample_dist(-1.0F, +1.0F);

    std::generate(cached_random_samples.begin(), cached_random_samples.end(), [&rgen, &sample_dist]() {
      return cf_t(sample_dist(rgen), sample_dist(rgen));
    });
  }

  // See interface for documentation.
  metadata receive(baseband_gateway_buffer_writer& data) override
  {
    // Fill data with random samples.
    for (unsigned channel = 0; channel != data.get_nof_channels(); ++channel) {
      span<ci16_t> buffer = data[channel];
      std::generate(buffer.begin(), buffer.end(), [this]() {
        unsigned idx           = i_cached_random_sample;
        i_cached_random_sample = (i_cached_random_sample + 1) % nof_cached_random_samples;
        return cached_random_samples[idx];
      });
    }

    entries.emplace_back();
    entry_t& entry       = entries.back();
    entry.metadata.ts    = current_timestamp;
    entry.metadata.error = injected_error;
    entry.data           = data;
    entry.write_ptr      = (data.get_nof_channels() != 0) ? data[0].data() : nullptr;

    current_timestamp += data.get_nof_samples();

    return entry.metadata;
  }

  void set_current_timestamp(baseband_gateway_timestamp timestamp) { current_timestamp = timestamp; }

  /// \brief Makes every following receive report what a real radio reports about a block (dev doc 6.51).
  ///
  /// It is how a test reproduces "the radio's receive ring overflowed and it dropped the samples" without a
  /// radio: UHD classifies every receive and the classification now travels with the block, so the receive
  /// path's counters can be exercised against the radio's own verdict instead of against a timestamp jump
  /// alone (which is all the continuity check could see before).
  void set_rx_error(baseband_gateway_receiver::rx_error error) { injected_error = error; }

  /// Gets all receive entries.
  const std::vector<entry_t>& get_entries() const { return entries; }

  /// Clears all types of entries.
  void clear() { entries.clear(); }

private:
  static constexpr unsigned                   nof_cached_random_samples = 123;
  std::array<cf_t, nof_cached_random_samples> cached_random_samples;
  unsigned                                    i_cached_random_sample = 0;
  baseband_gateway_timestamp                  current_timestamp      = 0;
  baseband_gateway_receiver::rx_error         injected_error         = baseband_gateway_receiver::rx_error::none;
  std::vector<entry_t>                        entries;
};

} // namespace ocudu
