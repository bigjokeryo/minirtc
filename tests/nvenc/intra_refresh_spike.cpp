// S3 spike: does this driver accept NVENC intra-refresh with the production
// encode envelope (CBR, ULTRA_LOW_LATENCY tuning, 1080p60, no periodic IDR)?
//
// The plan gates S3 on this answer (see docs, 4.2 S3 "spike gate"). MiniRTC
// never sets enableIntraRefresh today, so nothing in the tree proves the
// driver honours it. This program is a spike, not a test: it prints one
// RESULT line per fact and exits non-zero only when the encoder cannot be
// created at all.
//
// Build: xmake build minirtc_nvenc_intra_refresh_spike
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include "NvEncoder.h"
#include "nvcodec_api.h"
#include "nv_encoder_d3d11.h"
#include "raw_frame.h"

namespace {

constexpr uint32_t kWidth = 1920;
constexpr uint32_t kHeight = 1080;
constexpr uint32_t kFps = 60;
constexpr int kFrameCount = 90;
constexpr uint32_t kBitrate = 8'000'000;

void FillNv12(std::vector<uint8_t>& buffer, int frame_index, uint32_t width,
              uint32_t height) {
  const size_t luma_size = (size_t)width * height;
  buffer.resize(luma_size + luma_size / 2);
  // A moving vertical band keeps consecutive frames different without needing
  // a texture upload path.
  const uint32_t band = (uint32_t)(frame_index * 8) % width;
  for (uint32_t y = 0; y < height; ++y) {
    uint8_t* row = buffer.data() + (size_t)y * width;
    const uint32_t shift = (y / 8) % 32;
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t distance = (x + width - band) % width;
      row[x] = distance < 96 ? 235 : (uint8_t)(40 + shift * 4);
    }
  }
  std::memset(buffer.data() + luma_size, 128, luma_size / 2);
}

// Counts H.264 NAL unit types in an Annex-B frame.
struct NalCounts {
  int idr = 0;
  int slice = 0;
  int sps = 0;
  int pps = 0;
  int other = 0;
};

NalCounts CountNals(const std::vector<uint8_t>& frame) {
  NalCounts counts;
  size_t i = 0;
  while (i + 4 <= frame.size()) {
    if (frame[i] == 0 && frame[i + 1] == 0 && frame[i + 2] == 1) {
      const uint8_t type = frame[i + 3] & 0x1F;
      if (type == 5) {
        ++counts.idr;
      } else if (type == 1) {
        ++counts.slice;
      } else if (type == 7) {
        ++counts.sps;
      } else if (type == 8) {
        ++counts.pps;
      } else {
        ++counts.other;
      }
      i += 4;
      continue;
    }
    ++i;
  }
  return counts;
}

bool ConfigureEncoder(minirtc::NvEncoder& encoder, bool enable_intra_refresh,
                       uint32_t refresh_period, uint32_t refresh_count,
                       uint32_t idr_period) {
  NV_ENC_INITIALIZE_PARAMS init = {};
  init.version = NV_ENC_INITIALIZE_PARAMS_VER;
  NV_ENC_CONFIG config = {};
  config.version = NV_ENC_CONFIG_VER;
  init.encodeConfig = &config;

  encoder.CreateDefaultEncoderParams(&init, NV_ENC_CODEC_H264_GUID,
                                     NV_ENC_PRESET_P4_GUID,
                                     NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY);
  init.encodeWidth = init.darWidth = kWidth;
  init.encodeHeight = init.darHeight = kHeight;
  init.maxEncodeWidth = kWidth;
  init.maxEncodeHeight = kHeight;
  init.frameRateNum = kFps;
  init.frameRateDen = 1;
  init.enablePTD = 1;

  config.gopLength = idr_period;
  config.frameIntervalP = 1;
  config.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
  config.rcParams.averageBitRate = kBitrate;
  config.rcParams.maxBitRate = kBitrate;
  config.rcParams.vbvBufferSize = 0;
  config.rcParams.vbvInitialDelay = 0;
  config.rcParams.enableMinQP = 1;
  config.rcParams.enableMaxQP = 1;
  config.rcParams.minQP.qpIntra = 18;
  config.rcParams.minQP.qpInterP = 20;
  config.rcParams.maxQP.qpIntra = 35;
  config.rcParams.maxQP.qpInterP = 37;
  config.encodeCodecConfig.h264Config.idrPeriod = idr_period;
  config.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
  config.encodeCodecConfig.h264Config.enableIntraRefresh = enable_intra_refresh;
  config.encodeCodecConfig.h264Config.intraRefreshPeriod = refresh_period;
  config.encodeCodecConfig.h264Config.intraRefreshCnt = refresh_count;

  encoder.CreateEncoder(&init);
  return true;
}

}  // namespace

int main() {
  std::printf("spike: NVENC intra-refresh envelope probe\n");
  std::printf("build: %ux%u@%u CBR %u bps, ULTRA_LOW_LATENCY\n", kWidth, kHeight,
              kFps, kBitrate);

  if (minirtc::LoadNvEncodeApi() != 0) {
    std::printf("SKIP: nvEncodeAPI could not be loaded\n");
    return 3;
  }

  std::unique_ptr<minirtc::NvEncoderD3D11> encoder =
      minirtc::NvEncoderD3D11::Create(kWidth, kHeight);
  if (!encoder) {
    std::printf("SKIP: no NVIDIA D3D11 adapter available\n");
    return 3;
  }

  const int h264_caps = encoder->GetCapabilityValue(
      NV_ENC_CODEC_H264_GUID, NV_ENC_CAPS_SUPPORT_INTRA_REFRESH);
  const int hevc_caps = encoder->GetCapabilityValue(
      NV_ENC_CODEC_HEVC_GUID, NV_ENC_CAPS_SUPPORT_INTRA_REFRESH);
  std::printf("RESULT h264_support_intra_refresh=%d\n", h264_caps);
  std::printf("RESULT hevc_support_intra_refresh=%d\n", hevc_caps);

  struct Variant {
    const char* name;
    bool intra_refresh;
    uint32_t refresh_period;
    uint32_t refresh_count;
    uint32_t idr_period;
  };
  // cnt=136 is 8160 macroblocks / 60 frames: one full refresh per cycle.
  const Variant variants[] = {
      {"off", false, 0, 0, 3000},
      {"on_period60_cnt0", true, 60, 0, 3000},
      {"on_period60_cnt136", true, 60, 136, 3000},
      {"on_period60_short_gop", true, 60, 136, 60},
  };

  int exit_code = 0;
  for (const Variant& variant : variants) {
    std::printf("--- variant: %s ---\n", variant.name);
    std::unique_ptr<minirtc::NvEncoderD3D11> probe =
        minirtc::NvEncoderD3D11::Create(kWidth, kHeight);
    if (!probe) {
      std::printf("SKIP: adapter disappeared\n");
      return 3;
    }
    try {
      ConfigureEncoder(*probe, variant.intra_refresh, variant.refresh_period,
                       variant.refresh_count, variant.idr_period);
    } catch (const std::exception& error) {
      std::printf("RESULT variant=%s init_failed=\"%s\"\n", variant.name,
                  error.what());
      if (variant.intra_refresh) exit_code = 4;
      continue;
    }
    std::printf("RESULT variant=%s init_ok=1\n", variant.name);

    std::vector<uint8_t> nv12;
    std::vector<size_t> frame_bytes;
    int frames = 0, idr_frames = 0, packets = 0;
    uint64_t intra_mb_sum = 0;
    uint32_t intra_mb_max = 0;
    int stats_ok = 0;
    uint64_t stats_intra_sum = 0;
    for (int frame = 0; frame < kFrameCount; ++frame) {
      FillNv12(nv12, frame, kWidth, kHeight);
      minirtc::RawFrame raw(nv12.data(), nv12.size(), kWidth, kHeight);
      try {
        if (!probe->Prepare(raw)) {
          std::printf("RESULT variant=%s frame=%d prepare_failed=1\n",
                      variant.name, frame);
          break;
        }
        std::vector<std::vector<uint8_t>> output;
        probe->EncodeFrame(output);
        size_t bytes = 0;
        bool idr = false;
        for (const auto& packet : output) {
          ++packets;
          bytes += packet.size();
          if (CountNals(packet).idr > 0) idr = true;
        }
        if (idr) ++idr_frames;
        const uint32_t intra_mb = probe->GetLastIntraMbCount();
        intra_mb_sum += intra_mb;
        if (intra_mb > intra_mb_max) intra_mb_max = intra_mb;
        NV_ENC_STAT stat = {};
        if (probe->GetEncodeStats(&stat)) {
          ++stats_ok;
          stats_intra_sum += stat.intraMBCount;
          if (frame < 6) {
            std::printf("  stats frame=%d picType=%u intra=%u inter=%u\n", frame,
                        (unsigned)stat.picType, stat.intraMBCount,
                        stat.interMBCount);
          }
        }
        if (frame < 6) {
          std::printf("  frame=%d intra_mb=%u bytes=%zu idr=%d\n", frame,
                      intra_mb, bytes, idr ? 1 : 0);
        }
        if (!output.empty()) frame_bytes.push_back(bytes);
        ++frames;
      } catch (const std::exception& error) {
        std::printf("RESULT variant=%s frame=%d encode_failed=\"%s\"\n",
                    variant.name, frame, error.what());
        break;
      }
    }

    size_t min_bytes = 0, max_bytes = 0, median_bytes = 0, spikes = 0;
    if (!frame_bytes.empty()) {
      std::vector<size_t> sorted = frame_bytes;
      std::sort(sorted.begin(), sorted.end());
      min_bytes = sorted.front();
      max_bytes = sorted.back();
      median_bytes = sorted[sorted.size() / 2];
      for (size_t bytes : frame_bytes) {
        if (median_bytes != 0 && bytes * 10 > median_bytes * 13) ++spikes;
      }
    }
    std::printf(
        "RESULT variant=%s frames=%d idr_frames=%d packets=%d "
        "frame_bytes_min=%zu median=%zu max=%zu spikes_above_1_3x=%zu "
        "intra_mb_sum=%llu intra_mb_max=%lu stats_ok=%d "
        "stats_intra_sum=%llu\n",
        variant.name, frames, idr_frames, packets, min_bytes, median_bytes,
        max_bytes, spikes, (unsigned long long)intra_mb_sum,
        (unsigned long)intra_mb_max, stats_ok,
        (unsigned long long)stats_intra_sum);
    try {
      probe->DestroyEncoder();
    } catch (...) {
    }
  }

  return exit_code;
}