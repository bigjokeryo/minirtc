// S3 spike, stage 2+3: decide the intra-refresh gate from the decoded picture
// instead of the driver's counters (both counters turned out to be unusable,
// see docs, 4.2 S3 "spike gate").
//
// Stage 2 was the harness check (no loss): encode, decode with openh264, compare
// luma against the source. Stage 3 is the actual question: drop one frame from
// the bitstream and see how long the reconstructed picture stays wrong. With
// working intra refresh the loss should clear within the refresh period; with
// intra refresh off and no periodic IDR it must stay wrong until the stream ends.
//
// Build: xmake build minirtc_nvenc_intra_refresh_decode_spike
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include "NvEncoder.h"
#include "nvcodec_api.h"
#include "nv_encoder_d3d11.h"
#include "raw_frame.h"

#include "wels/codec_api.h"
#include "wels/codec_app_def.h"
#include "wels/codec_def.h"

namespace {

constexpr uint32_t kWidth = 1920;
constexpr uint32_t kHeight = 1080;
constexpr uint32_t kFps = 60;
constexpr int kFrameCount = 60;
constexpr uint32_t kBitrate = 8'000'000;
constexpr int kDropFrame = 10;
constexpr double kRecoveredPsnr = 35.0;

void FillNv12(std::vector<uint8_t>& buffer, int frame_index, uint32_t width,
              uint32_t height) {
  const size_t luma_size = (size_t)width * height;
  buffer.resize(luma_size + luma_size / 2);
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

bool ConfigureEncoder(minirtc::NvEncoder& encoder, bool intra_refresh,
                      uint32_t refresh_period, uint32_t idr_period) {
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
  config.rcParams.enableMinQP = 1;
  config.rcParams.enableMaxQP = 1;
  config.rcParams.minQP.qpIntra = 18;
  config.rcParams.minQP.qpInterP = 20;
  config.rcParams.maxQP.qpIntra = 35;
  config.rcParams.maxQP.qpInterP = 37;
  config.encodeCodecConfig.h264Config.idrPeriod = idr_period;
  config.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
  config.encodeCodecConfig.h264Config.enableIntraRefresh = intra_refresh;
  config.encodeCodecConfig.h264Config.intraRefreshPeriod = refresh_period;
  config.encodeCodecConfig.h264Config.intraRefreshCnt = 0;

  encoder.CreateEncoder(&init);
  return true;
}

double LumaPsnr(const uint8_t* decoded, int decoded_stride,
                const std::vector<uint8_t>& source) {
  double squared_error = 0.0;
  for (uint32_t y = 0; y < kHeight; ++y) {
    const uint8_t* reference = source.data() + (size_t)y * kWidth;
    const uint8_t* candidate = decoded + (size_t)y * decoded_stride;
    for (uint32_t x = 0; x < kWidth; ++x) {
      const double diff = (double)candidate[x] - (double)reference[x];
      squared_error += diff * diff;
    }
  }
  const double mse = squared_error / ((double)kWidth * (double)kHeight);
  if (mse <= 1e-12) {
    return 99.0;
  }
  return 10.0 * std::log10((255.0 * 255.0) / mse);
}

struct VariantResult {
  int decoded = 0;
  int mismatched = 0;
  double psnr_min = 99.0;
  double psnr_before_drop = 0.0;
  double psnr_after_drop = 0.0;
  int frames_until_recovered = -1;
};

VariantResult RunVariant(const char* name, bool intra_refresh,
                         uint32_t refresh_period, uint32_t idr_period,
                         bool drop_frame) {
  VariantResult result;
  std::printf("--- variant: %s (intra_refresh=%d period=%u) ---\n", name,
              intra_refresh ? 1 : 0, refresh_period);

  std::unique_ptr<minirtc::NvEncoderD3D11> encoder =
      minirtc::NvEncoderD3D11::Create(kWidth, kHeight);
  if (!encoder) {
    std::printf("SKIP: no NVIDIA D3D11 adapter available\n");
    return result;
  }
  try {
    ConfigureEncoder(*encoder, intra_refresh, refresh_period, idr_period);
  } catch (const std::exception& error) {
    std::printf("RESULT variant=%s init_failed=\"%s\"\n", name, error.what());
    return result;
  }

  std::vector<std::vector<std::vector<uint8_t>>> frame_packets;
  std::vector<uint8_t> source;
  for (int frame = 0; frame < kFrameCount; ++frame) {
    FillNv12(source, frame, kWidth, kHeight);
    minirtc::RawFrame raw(source.data(), source.size(), kWidth, kHeight);
    std::vector<std::vector<uint8_t>> packets;
    try {
      if (!encoder->Prepare(raw)) {
        std::printf("RESULT variant=%s frame=%d prepare_failed=1\n", name,
                    frame);
        break;
      }
      encoder->EncodeFrame(packets);
    } catch (const std::exception& error) {
      std::printf("RESULT variant=%s frame=%d encode_failed=\"%s\"\n", name,
                  frame, error.what());
      break;
    }
    frame_packets.push_back(std::move(packets));
  }
  try {
    encoder->DestroyEncoder();
  } catch (...) {
  }
  if ((int)frame_packets.size() != kFrameCount) {
    std::printf("RESULT variant=%s encoded=%zu\n", name, frame_packets.size());
    return result;
  }

  ISVCDecoder* decoder = nullptr;
  if (WelsCreateDecoder(&decoder) != 0 || decoder == nullptr) {
    std::printf("SKIP: openh264 decoder could not be created\n");
    return result;
  }
  SDecodingParam decoding_param = {};
  decoding_param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
  decoding_param.eEcActiveIdc = ERROR_CON_SLICE_COPY;
  if (decoder->Initialize(&decoding_param) != 0) {
    std::printf("SKIP: openh264 decoder rejected the parameters\n");
    WelsDestroyDecoder(decoder);
    return result;
  }

  double psnr_before_sum = 0.0;
  int psnr_before_count = 0;
  double psnr_after_sum = 0.0;
  int psnr_after_count = 0;
  // The decoder emits one frame late: the picture returned while feeding frame
  // N belongs to frame N-1, so keep the feed order and map outputs through it.
  std::vector<int> fed_order;
  int status_errors = 0;

  auto observe = [&](SBufferInfo& info, uint8_t* const* planes, int last_fed) {
    if (info.iBufferStatus != 1) {
      return;
    }
    const int width = info.UsrData.sSystemBuffer.iWidth;
    const int stride = info.UsrData.sSystemBuffer.iStride[0];
    if (width != (int)kWidth || planes[0] == nullptr) {
      ++result.mismatched;
      return;
    }
    if (fed_order.size() < 2) {
      ++result.decoded;
      return;
    }
    const int source_frame = fed_order[fed_order.size() - 2];
    (void)last_fed;
    FillNv12(source, source_frame, kWidth, kHeight);
    const double psnr = LumaPsnr(planes[0], stride, source);
    if (psnr < result.psnr_min) {
      result.psnr_min = psnr;
    }
    if (source_frame < kDropFrame) {
      psnr_before_sum += psnr;
      ++psnr_before_count;
      result.psnr_before_drop = psnr;
    } else if (source_frame > kDropFrame) {
      psnr_after_sum += psnr;
      ++psnr_after_count;
      result.psnr_after_drop = psnr;
      if (result.frames_until_recovered < 0 && psnr >= kRecoveredPsnr) {
        result.frames_until_recovered = source_frame - kDropFrame;
      }
      if (source_frame - kDropFrame <= 12) {
        std::printf("  post_drop frame=%d delta=%d psnr=%.2f\n", source_frame,
                    source_frame - kDropFrame, psnr);
      }
    }
    ++result.decoded;
  };

  for (int frame = 0; frame < kFrameCount; ++frame) {
    if (drop_frame && frame == kDropFrame) {
      continue;  // simulated packet loss: this frame never reaches the decoder
    }
    fed_order.push_back(frame);
    for (const auto& packet : frame_packets[frame]) {
      SBufferInfo info = {};
      uint8_t* planes[3] = {nullptr, nullptr, nullptr};
      const int status = decoder->DecodeFrameNoDelay(
          packet.data(), (int)packet.size(), planes, &info);
      if (status != 0) {
        ++status_errors;
      }
      observe(info, planes, frame);
      if (status != 0) {
        // Ask the decoder to flush whatever it can (error concealment path).
        SBufferInfo flushed = {};
        uint8_t* flush_planes[3] = {nullptr, nullptr, nullptr};
        decoder->DecodeFrame2(nullptr, 0, flush_planes, &flushed);
        observe(flushed, flush_planes, frame);
      }
    }
  }
  decoder->Uninitialize();
  WelsDestroyDecoder(decoder);

  std::printf(
      "RESULT variant=%s decoded=%d mismatched=%d psnr_min=%.2f "
      "psnr_before=%.2f psnr_after_avg=%.2f frames_until_recovered=%d "
      "status_errors=%d\n",
      name, result.decoded, result.mismatched, result.psnr_min,
      psnr_before_count == 0 ? 0.0
                             : psnr_before_sum / (double)psnr_before_count,
      psnr_after_count == 0 ? 0.0
                            : psnr_after_sum / (double)psnr_after_count,
      result.frames_until_recovered, status_errors);
  return result;
}

}  // namespace

int main() {
  std::printf("spike: decode-side intra-refresh recovery check\n");
  if (minirtc::LoadNvEncodeApi() != 0) {
    std::printf("SKIP: nvEncodeAPI could not be loaded\n");
    return 3;
  }

  const VariantResult baseline =
      RunVariant("no_loss", true, 20, 3000, false);
  std::printf("RESULT harness_ok=%d\n",
              (baseline.decoded >= kFrameCount - 2 && baseline.mismatched == 0 &&
               baseline.psnr_min > 30.0)
                  ? 1
                  : 0);

  const VariantResult off = RunVariant("loss_ir_off", false, 0, 3000, true);
  const VariantResult on = RunVariant("loss_ir_on_20", true, 20, 3000, true);

  const bool ir_works = on.frames_until_recovered >= 0 &&
                        (off.frames_until_recovered < 0 ||
                         on.frames_until_recovered <
                             off.frames_until_recovered);
  std::printf("RESULT intra_refresh_recovers_loss=%d\n", ir_works ? 1 : 0);
  return ir_works ? 0 : 5;
}
