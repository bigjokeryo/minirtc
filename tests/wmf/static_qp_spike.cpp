// Spike: does the NVIDIA/Intel hardware H.264 MFT raise QP when the captured
// content stops moving and the input cadence becomes sparse? Production
// evidence (Joker-Office log 2026-12-08 14:51): motion at 60 fps encoded
// qp 29-32; ~0.5 s after content stopped the encoder produced delta frames
// and a 5 s-GOP keyframe at qp 50 at 2160p, which the receiver showed as
// sudden blur. This probe drives WmfVideoEncoder directly in the production
// sequence: open at the trickle bitrate (1 Mbps) like session start, climb
// to the production wobble (~107M/96.7M) afterwards, then force an IDR for
// a static refresh, and reports per-frame size/QP for each phase.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "common/clock/system_clock.h"
#include "log/log.h"
#include "media/video/encode/wmf/wmf_video_encoder.h"

using namespace minirtc;


namespace {

constexpr uint32_t kW = 3840, kH = 2160;
constexpr size_t kFrameBytes = size_t(kW) * kH * 3 / 2;
constexpr int kMotionFrames = 12;
constexpr double kLowSeconds = 2.0, kMotionSeconds = 3.0, kSparseSeconds = 6.0,
                 kPaddedSeconds = 4.0, kStaticIdrSeconds = 4.0;

void FillFrame(std::vector<uint8_t>& frame, int block_x) {
  // High-entropy background: like real 4K desktop text, an intra frame at
  // proper quality exceeds the 128 KiB HRD clamp, reproducing the production
  // QP crush. Deterministic LCG so every phase uses identical frames.
  uint32_t rng = 0x12345678u;
  for (uint32_t r = 0; r < kH; ++r) {
    uint8_t* row = frame.data() + size_t(r) * kW;
    for (uint32_t c = 0; c < kW; ++c) {
      rng = rng * 1664525u + 1013904223u;
      row[c] = uint8_t(96 + ((rng >> 24) & 15) * 8);
    }
  }
  for (int r = 200; r < 500; ++r) {
    std::memset(frame.data() + size_t(r) * kW + block_x, 235, 300);
  }
  uint8_t* uv = frame.data() + kFrameBytes / 3 * 2;
  for (int r = 100; r < 250; ++r) {
    for (int c = 100; c < 250; ++c) uv[size_t(r) * kW + 2 * c] = 210;
  }
}

int64_t NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct FrameInfo {
  int64_t t_ms;
  size_t bytes;
  int qp;
  bool key;
};

int RunSpike() {
  std::vector<std::vector<uint8_t>> motion(kMotionFrames);
  for (int i = 0; i < kMotionFrames; ++i)
    motion[i].resize(kFrameBytes), FillFrame(motion[i], 400 + i * 250);

  auto clock = std::make_shared<SystemClock>();
  WmfVideoEncoder encoder(clock, VideoCodecType::H264, nullptr);
  if (!WmfVideoEncoder::IsSupported(VideoCodecType::H264)) {
    std::printf("WMF H.264 encoder unsupported\n");
    return 1;
  }
  MediaCodecConfig config;
  config.init_width = kW;
  config.init_height = kH;
  config.init_bitrate = 1'000'000;
  config.min_bitrate = 300'000;
  config.average_bitrate = 2'500'000;
  config.max_bitrate = 500'000'000;
  config.max_frame_rate = 60;
  config.min_frame_rate = 15;
  config.key_frame_interval = 300;
  if (encoder.Init(config) != 0) {
    std::printf("encoder init failed\n");
    return 1;
  }
  std::vector<FrameInfo> log;
  std::vector<uint8_t> blank(kFrameBytes, 0);
  const int64_t start_us = NowUs();
  auto sink = [&](const EncodedFrame& f) -> int {
    const auto q = f.QualityStats();
    log.push_back({NowUs() - start_us, f.Size(), q.qp,
                   f.FrameType() == kVideoFrameKey});
    return 0;
  };
  int r = encoder.Encode(RawFrame(blank.data(), blank.size(), kW, kH), sink);
  std::printf("prime encode r=%d\n", r);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  const auto feed = [&](const std::vector<uint8_t>& frame, int64_t dt_us,
                        bool set_rate) {
    if (set_rate) {
      static int flip = 0;
      encoder.SetTargetBitrate((flip++ & 1) ? 96'757'420 : 106'873'228);
    }
    RawFrame raw(frame.data(), frame.size(), kW, kH);
    raw.SetCapturedTimestamp(NowUs());
    encoder.Encode(raw, sink);
    std::this_thread::sleep_for(std::chrono::microseconds(dt_us));
  };
  const auto feed_low = [&](const std::vector<uint8_t>& frame, int64_t dt_us) {
    static int flip = 0;
    encoder.SetTargetBitrate((flip++ & 1) ? 1'000'000 : 1'100'000);
    RawFrame raw(frame.data(), frame.size(), kW, kH);
    raw.SetCapturedTimestamp(NowUs());
    encoder.Encode(raw, sink);
    std::this_thread::sleep_for(std::chrono::microseconds(dt_us));
  };

  // Session start: the encoder opens at the trickle bitrate, so its HRD
  // buffer is sized from ~1 Mbps exactly like production.
  std::printf("phase=low-motion (%.1fs at 60fps, ~1Mbps)\n", kLowSeconds);
  const int64_t low_end = int64_t(kLowSeconds * 1e6);
  int idx = 0;
  while (NowUs() - start_us < low_end) feed_low(motion[idx++ % kMotionFrames], 16667);

  // The link ramps up like production BWE: the first EncodeHardware call
  // after the budget grows past 3x the opening bitrate must reopen the
  // encoder so the IDR reflects the new capacity instead of crushing QP.
  std::printf("phase=motion (%.1fs at 60fps, wobble ~100M)\n", kMotionSeconds);
  const int64_t motion_end = low_end + int64_t(kMotionSeconds * 1e6);
  bool reopen_seen = false;
  while (NowUs() - start_us < motion_end) {
    const int64_t before = log.size();
    feed(motion[idx++ % kMotionFrames], 16667, true);
    if (!reopen_seen && log.size() > before) {
      const auto& f = log.back();
      if (f.bytes > 4 * 1024 * 1024 && f.qp <= 12) {
        reopen_seen = true;
        std::printf("reopen verdict: bytes=%zu qp=%d key=%d (buffer rebuilt)\n",
                    f.bytes, f.qp, f.key);
      }
    }
  }
  std::printf("reopen verdict: %s\n", reopen_seen ? "reopened at high quality"
                                                  : "NO high-quality reopen");

  std::printf("phase=sparse-static (%.1fs at ~10fps, identical frames)\n", kSparseSeconds);
  const int64_t sparse_end = motion_end + int64_t(kSparseSeconds * 1e6);
  while (NowUs() - start_us < sparse_end) feed(motion[kMotionFrames - 1], 100000, true);

  std::printf("phase=padded-static (%.1fs at 60fps, identical frames)\n", kPaddedSeconds);
  const int64_t padded_end = sparse_end + int64_t(kPaddedSeconds * 1e6);
  while (NowUs() - start_us < padded_end) feed(motion[kMotionFrames - 1], 16667, true);

  std::printf("phase=static-idr (%.1fs at 60fps, identical frames, IDR forced "
              "at start)\n", kStaticIdrSeconds);
  const int64_t idr_end = padded_end + int64_t(kStaticIdrSeconds * 1e6);
  encoder.ForceIdr();
  bool idr_logged = false;
  while (NowUs() - start_us < idr_end) {
    const int64_t before = log.size();
    feed(motion[kMotionFrames - 1], 16667, true);
    if (!idr_logged && log.size() > before) {
      idr_logged = true;
      const auto& f = log.back();
      std::printf("first frame after ForceIdr: bytes=%zu qp=%d key=%d\n",
                  f.bytes, f.qp, f.key);
    }
  }

  std::printf("\n%-10s %-8s %-8s %-6s %s\n", "t_ms", "bytes", "qp", "key", "phase");
  for (const auto& e : log) {
    const char* phase =
        e.t_ms < low_end ? "low-motion"
        : e.t_ms < motion_end ? "motion"
        : e.t_ms < sparse_end ? "sparse"
        : e.t_ms < padded_end ? "padded"
                              : "static-idr";
    std::printf("%-10lld %-8zu %-6d %-6d %s\n", (long long)e.t_ms, e.bytes, e.qp,
                e.key ? 1 : 0, phase);
  }
  return 0;
}

}  // namespace

int main() {
  minirtc::InitLogger("static_qp_spike");
  return RunSpike();
}
