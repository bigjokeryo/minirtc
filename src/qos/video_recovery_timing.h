/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_RECOVERY_TIMING_H_
#define _VIDEO_RECOVERY_TIMING_H_

#include <algorithm>
#include <cstdint>

namespace minirtc {
namespace video_recovery {

constexpr int64_t kDecodeOutputTimeoutMs = 2000;

// `successful_nack_count` is the number of successful NACK transmissions for
// one missing packet.  Once an RTT sample exists, keep the early recovery
// attempts close together: a 1x/1x/2x schedule gives a lossy TURN path four
// transmission opportunities before the frame recovery deadline.  Capping at
// 2x RTT keeps the later duplicate-request rate bounded.
constexpr int NackRetryRttMultiplier(bool has_rtt_sample,
                                     int successful_nack_count) {
  if (successful_nack_count <= 0) {
    return 1;
  }
  if (has_rtt_sample) {
    return successful_nack_count <= 2 ? 1 : 2;
  }

  // Before a Karn-safe RTT sample exists, preserve the conservative bootstrap
  // behavior based on the 100 ms default RTT.
  const int backoff_shift = std::min(successful_nack_count, 3);
  return 1 << backoff_shift;
}

// `override_ms > 0` replaces the RTT-derived formula.  The override exists so
// the desktop client can run an A/B measurement without recompiling MiniRTC;
// a caller that leaves it at 0 keeps the heuristic.
constexpr int64_t SoftFrameRecoveryDeadlineMs(int64_t rtt_ms,
                                              int64_t override_ms = 0) {
  if (override_ms > 0) {
    return override_ms;
  }
  return std::clamp<int64_t>(2 * rtt_ms + 30, 100, 500);
}

constexpr int64_t SoftFirConfirmationDelayMs(int64_t rtt_ms) {
  // A soft deadline is an early warning, not proof that recovery has failed.
  // Leave enough time for the next aggressive NACK/RTX exchange to complete
  // before requesting a large key frame.  Bound the delay so low-RTT paths do
  // not emit FIR for a packet that was already in flight, while high-RTT paths
  // still retain useful time before the hard deadline.
  return std::clamp<int64_t>(rtt_ms, 75, 150);
}

constexpr int64_t HardFrameRecoveryDeadlineMs(int64_t rtt_ms,
                                              int64_t override_ms = 0) {
  // The measured-RTT retry schedule sends at approximately 0x, 1x, 2x and 4x
  // RTT.  Reserve one more RTT plus processing margin for the final RTX to
  // return before abandoning the frame.  The previous 4x+80 deadline could
  // expire before that last recovery response arrived.
  //
  // `override_ms` replaces the formula when positive.  Lowering it without
  // lowering the retry schedule only turns a late repair into an extra key
  // frame request, so the two have to be tuned together.
  if (override_ms > 0) {
    return override_ms;
  }
  return std::clamp<int64_t>(5 * rtt_ms + 80, 350, 1000);
}

// Total time the retry schedule needs to place all of its requests, measured
// from the moment the first NACK goes out.  It mirrors
// `NackRequester::RetryAt()`: request `n` is sent `RTT * multiplier(n)` after
// request `n - 1`, so the sum of those gaps is the last transmission time.
// Only the sampled-RTT branch is modelled here; without an RTT sample the
// receiver does not know the true schedule and keeps the built-in heuristic.
constexpr int64_t RecoveryRetryScheduleMs(int64_t rtt_ms, int max_retries) {
  if (rtt_ms <= 0 || max_retries <= 0) {
    return 0;
  }
  int64_t schedule_ms = 0;
  for (int retries = 0; retries < max_retries; ++retries) {
    schedule_ms += rtt_ms * NackRetryRttMultiplier(true, retries);
  }
  return schedule_ms;
}

// Hard deadline that ends the retry schedule and still leaves one RTT for the
// final recovery packet to arrive.  This is the paired counterpart of
// `NackRetryRttMultiplier`: lowering `max_retries` shortens the deadline in the
// same step, which is what the earlier independent clamp could not express.
// The bounds keep a very low RTT path from abandoning frames before the first
// RTX can return, and keep a very high RTT path from freezing the viewer.
constexpr int64_t HardFrameRecoveryDeadlineMsFromSchedule(int64_t rtt_ms,
                                                          int max_retries,
                                                          int64_t min_ms = 150,
                                                          int64_t max_ms = 600) {
  if (rtt_ms <= 0 || max_retries <= 0) {
    return std::clamp<int64_t>(HardFrameRecoveryDeadlineMs(rtt_ms), min_ms,
                               max_ms);
  }
  const int64_t schedule_ms = RecoveryRetryScheduleMs(rtt_ms, max_retries);
  return std::clamp<int64_t>(schedule_ms + rtt_ms, min_ms, max_ms);
}

}  // namespace video_recovery
}  // namespace minirtc

#endif
