/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DECODE_LATENCY_METER_H_
#define _DECODE_LATENCY_METER_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace minirtc {

// Submit-to-decoded-output pipeline latency for one video stream: the time
// from handing an encoded frame to VideoDecoder::Decode() until the decoded
// frame callback runs. Synchronous decoders make this the decode call itself;
// asynchronous decoders add their own delivery thread. The GUI's latency
// model starts at the receive callback, which is already after this span, so
// this meter is the only view of decode-side cost.
class DecodeLatencyMeter {
 public:
  static constexpr int64_t kWindowMs = 5000;

  void Add(int64_t now_ms, int64_t pipeline_us, int64_t window_ms) {
    if (pipeline_us < 0) return;
    std::lock_guard<std::mutex> guard(mutex_);
    samples_.emplace_back(now_ms, pipeline_us);
    while (!samples_.empty() && samples_.front().first < now_ms - window_ms) {
      samples_.pop_front();
    }
  }

  // Averages over the window. A stage may have stopped producing samples
  // before the other stages, so an empty window reports zero samples.
  void Summary(int64_t now_ms, int64_t window_ms, double* average_ms,
               double* p95_ms, size_t* sample_count) const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector<int64_t> values;
    values.reserve(samples_.size());
    int64_t sum = 0;
    for (const auto& sample : samples_) {
      if (sample.first < now_ms - window_ms) continue;
      values.push_back(sample.second);
      sum += sample.second;
    }
    if (sample_count) *sample_count = values.size();
    if (average_ms) *average_ms = values.empty() ? 0.0 : sum / 1000.0 / values.size();
    if (p95_ms) {
      if (values.empty()) {
        *p95_ms = 0.0;
      } else {
        const size_t index = static_cast<size_t>(values.size() * 0.95 - 0.5);
        std::nth_element(values.begin(), values.begin() + index, values.end());
        *p95_ms = values[index] / 1000.0;
      }
    }
  }

 private:
  mutable std::mutex mutex_;
  std::deque<std::pair<int64_t, int64_t>> samples_;
};

}  // namespace minirtc

#endif  // _DECODE_LATENCY_METER_H_
