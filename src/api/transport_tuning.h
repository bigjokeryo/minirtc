/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _TRANSPORT_TUNING_H_
#define _TRANSPORT_TUNING_H_

namespace minirtc {

// Operational overrides for the transport-side latency knobs that used to be
// compile-time constants.  Every field is optional and zero means "keep using
// the built-in heuristic", so a default-constructed instance reproduces the
// historical behaviour exactly.  A zero default also makes the struct safe to
// forward from any configuration source (API params or INI) without having to
// know the current heuristic value.
//
// Values are validated where they are applied, never here: the receiver clamps
// the recovery deadlines against each other, and the pacer rejects a burst
// interval it cannot honour.
struct TransportTuning {
  // Encoder key-frame interval in frames. 0 -> MINIRTC_KEY_FRAME_INTERVAL
  // (3000 frames, i.e. a purely defensive refresh period).
  int keyframe_interval_frames = 0;

  // Retransmission attempts per missing packet before it is abandoned.
  // 0 -> NackRequester's kMaxNackRetries (100).
  int nack_max_retries = 0;

  // Hard cap on the time a single frame may spend in assembly, regardless of
  // the RTT-derived hard deadline. 0 -> FrameAssemblyLimitMs (key frames
  // 5000 ms, delta frames 1500 ms).
  int frame_assembly_timeout_ms = 0;

  // Frame recovery deadlines. 0 -> the RTT-derived formulas in
  // video_recovery_timing.h.  The soft deadline only escalates NACK/FIR; the
  // hard deadline decides when the frame is abandoned and the receiver starts
  // waiting for a key frame, so lowering one without the other has no effect.
  int soft_recovery_deadline_ms = 0;
  int hard_recovery_deadline_ms = 0;

  // Pacer burst interval. 0 -> 5 ms on a relay path, 40 ms on a direct path.
  int pacer_burst_interval_ms = 0;

  // Pacer queue time limit, i.e. how long a packet may wait in the pacer
  // before it is dropped. 0 -> 100 ms for screen content, 2000 ms otherwise.
  int pacer_queue_time_limit_ms = 0;

  // Pick the retry budget per path instead of one value for every path: a short
  // table (3 attempts) on a low-RTT, low-loss path, the longer table (4
  // attempts) when either the RTT or the loss rate suggests the extra attempt
  // is worth its latency. 0 -> disabled, and `nack_max_retries` stays the only
  // authority. 1 -> enabled.
  int adaptive_recovery_retries = 0;

  // Carry the S1-B recovery epoch on key-frame packets as a two-byte RTP
  // header extension (id 32).  0 -> disabled, so the wire format stays
  // byte-identical to an older peer.  Only the H.264 packetizer emits it; the
  // extension is never mixed with abs-send-time, which web peers negotiate.
  int recovery_epoch_extension = 0;

  // OpenH264 encoder QP bounds (screen content). 0 -> the built-in range
  // (iMinQp 18 / iMaxQp 34). Values are clamped by the encoder: a wider range
  // lets rate control spend fewer bits on static areas and more on text.
  int encoder_min_qp = 0;
  int encoder_max_qp = 0;

  bool empty() const {
    return keyframe_interval_frames <= 0 && nack_max_retries <= 0 &&
           frame_assembly_timeout_ms <= 0 && soft_recovery_deadline_ms <= 0 &&
           hard_recovery_deadline_ms <= 0 && pacer_burst_interval_ms <= 0 &&
           pacer_queue_time_limit_ms <= 0 && adaptive_recovery_retries <= 0 &&
           recovery_epoch_extension <= 0 && encoder_min_qp <= 0 &&
           encoder_max_qp <= 0;
  }
};

}  // namespace minirtc

#endif  // _TRANSPORT_TUNING_H_
