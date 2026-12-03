#include "video_channel_send.h"

#include <algorithm>

#include "common.h"
#include "log.h"
#include "rtc_base/network/sent_packet.h"

// #define SAVE_RTP_SENT_STREAM
namespace minirtc {
namespace {

constexpr int64_t kSenderReportIntervalUs = 1'000'000;
// S0-B: one reporting window. Ten seconds is long enough to cover a key frame
// and short enough to line up with an A/B step.
constexpr int64_t kEgressAgeWindowMs = 10'000;
constexpr int64_t kEgressAgeLogIntervalMs = 10'000;

}  // namespace

struct VideoChannelSend::FecSendState {
  RtpFecSender sender;
  std::weak_ptr<PacedSender> pacer;
  std::shared_ptr<SystemClock> clock;
  std::string channel;
  uint32_t rtx_ssrc = 0;
  bool timer_pending = false;  // Pacer queue only.
  std::atomic<bool> active{true};
};

void VideoChannelSend::EnqueueRepairs(const std::shared_ptr<FecSendState>& state,
                                     FecSymbols repairs) {
  auto pacer = state->pacer.lock();
  if (!pacer || !state->active.load()) return;
  for (auto& bytes : repairs) {
    auto repair = std::make_unique<webrtc::RtpPacketToSend>();
    if (!repair->Build(bytes.data(), static_cast<uint32_t>(bytes.size()))) continue;
    repair->set_packet_type(webrtc::RtpPacketMediaType::kForwardErrorCorrection);
    repair->set_capture_time(webrtc::Timestamp::Micros(state->clock->CurrentTimeUs()));
    repair->set_fec_deadline(webrtc::Timestamp::Millis(state->sender.RepairDeadlineMs()));
    repair->set_stream_name(state->channel);
    repair->set_allow_retransmission(false);
    repair->set_fec_protect_packet(false);
    pacer->EnqueueRtpPacket(std::move(repair));
  }
}

void VideoChannelSend::ScheduleFecFlush(const std::shared_ptr<FecSendState>& state) {
  if (state->timer_pending || !state->active.load()) return;
  const int64_t since = state->sender.PendingSinceMs();
  auto pacer = state->pacer.lock();
  if (since < 0 || !pacer) return;
  state->timer_pending = true;
  const int delay = int(std::max<int64_t>(1, since + 20 - state->clock->CurrentTimeMs()));
  // The task owns only FEC state, never the channel. Destroy cancels via active.
  if (!pacer->PostFecTask([state] {
        state->timer_pending = false;
        if (!state->active.load()) return;
        EnqueueRepairs(state, state->sender.FlushExpired(
                                 state->rtx_ssrc, state->clock->CurrentTimeMs()));
        ScheduleFecFlush(state);
      }, delay)) state->timer_pending = false;
}

void VideoChannelSend::SetFecProtection(const FecProtectionConfig& config) {
  if (!fec_state_ || !fec_state_->active.load()) return;
  fec_state_->sender.SetProtection(config, clock_->CurrentTimeMs());
}

void VideoChannelSend::ResetSendState() {
  if (fec_state_) fec_state_->sender.Reset();
  {
    std::lock_guard lock(pending_nacks_mtx_);
    pending_nack_sequence_numbers_.clear();
  }
  if (task_queue_history_ && !history_shutdown_.load())
    task_queue_history_->PostTask([this] { rtp_packet_history_.Clear(); });
}

VideoChannelSend::VideoChannelSend(
    const std::string& channel_name, std::shared_ptr<SystemClock> clock,
    std::shared_ptr<IceAgent> ice_agent,
    std::shared_ptr<IOStatistics> ice_io_statistics)
    : channel_name_(channel_name),
      ice_agent_(ice_agent),
      ice_io_statistics_(ice_io_statistics),
      ssrc_(GenerateUniqueSsrc()),
      rtx_ssrc_(GenerateUniqueSsrc()),
      clock_(clock),
      rtp_timestamp_generator_(rtp::kVideoPayloadTypeFrequency,
                               GenerateRandomRtpTimestamp()),
      rtp_packet_history_(clock) {
#ifdef SAVE_RTP_SENT_STREAM
  file_rtp_sent_ = fopen("rtp_sent_stream.h264", "w+b");
  if (!file_rtp_sent_) {
    LOG_WARN("Fail to open rtp_sent_stream.h264");
  }
#endif
};

VideoChannelSend::~VideoChannelSend() {
  Destroy();
  SSRCManager::Instance().DeleteSsrc(ssrc_);
  SSRCManager::Instance().DeleteSsrc(rtx_ssrc_);
#ifdef SAVE_RTP_SENT_STREAM
  if (file_rtp_sent_) {
    fflush(file_rtp_sent_);
    fclose(file_rtp_sent_);
    file_rtp_sent_ = nullptr;
  }
#endif
}

void VideoChannelSend::Initialize(rtp::PAYLOAD_TYPE payload_type,
                                  std::shared_ptr<PacedSender> packet_sender) {
  Initialize(payload_type, std::move(packet_sender), false);
}

void VideoChannelSend::Initialize(rtp::PAYLOAD_TYPE payload_type,
                                  std::shared_ptr<PacedSender> packet_sender,
                                  bool rtx_enabled) {
  rtx_enabled_ = rtx_enabled;
  paced_sender_ = packet_sender;
  if (fec_state_) fec_state_->active.store(false);
  fec_state_ = std::make_shared<FecSendState>();
  fec_state_->pacer = packet_sender;
  fec_state_->clock = clock_;
  fec_state_->channel = channel_name_;
  fec_state_->rtx_ssrc = rtx_ssrc_;
  paced_sender_->RegisterVideoSsrc(
      ssrc_, rtx_enabled_ ? rtx_ssrc_ : ssrc_, [state = fec_state_] {
        if (state->active.load()) state->sender.Reset();
      });
  rtp_packetizer_ = RtpPacketizer::Create(payload_type, ssrc_);
  if (fec_enabled_ && rtx_enabled_) rtp_packetizer_->SetMaxPayloadSize(1100);
  padding_packetizer_ = RtpPacketizer::Create(
      payload_type, rtx_enabled_ ? rtx_ssrc_ : ssrc_);
  rtp_packetizer_->SetAbsoluteSendTimeExtensionId(
      abs_send_time_ext_id_);
  padding_packetizer_->SetAbsoluteSendTimeExtensionId(
      abs_send_time_ext_id_);
  task_queue_history_ = std::make_shared<TaskQueue>("rtp pakcet history");
}

void VideoChannelSend::SetAbsoluteSendTimeExtensionId(
    std::optional<uint8_t> extension_id) {
  abs_send_time_ext_id_ = extension_id;
  if (rtp_packetizer_) {
    rtp_packetizer_->SetAbsoluteSendTimeExtensionId(extension_id);
  }
  if (padding_packetizer_) {
    padding_packetizer_->SetAbsoluteSendTimeExtensionId(extension_id);
  }
}

void VideoChannelSend::EgressAgeWindow::Add(int64_t now_ms, int64_t age_us,
                                            int64_t window_ms) {
  if (age_us < 0) {
    return;
  }
  samples.emplace_back(now_ms, age_us);
  while (!samples.empty() && samples.front().first < now_ms - window_ms) {
    samples.pop_front();
  }
}

std::pair<int64_t, int64_t> VideoChannelSend::EgressAgeWindow::Summary(
    int64_t since_ms) const {
  int64_t sum_us = 0;
  std::vector<int64_t> values;
  values.reserve(samples.size());
  for (const auto& [time_ms, age_us] : samples) {
    if (time_ms < since_ms) {
      continue;
    }
    values.push_back(age_us);
    sum_us += age_us;
  }
  if (values.empty()) {
    return {0, 0};
  }
  const size_t p95_index = (values.size() * 95 + 99) / 100 - 1;
  std::nth_element(values.begin(), values.begin() + p95_index, values.end());
  return {sum_us / static_cast<int64_t>(values.size()), values[p95_index]};
}

void VideoChannelSend::RecordEgressFrameAge(
    const webrtc::RtpPacketToSend& packet) {
  const webrtc::Timestamp capture = packet.capture_time();
  if (!capture.IsFinite()) {
    return;
  }
  // One sample per frame: a key frame emits hundreds of packets and sampling
  // each of them would just measure how late the tail of the frame is. The
  // capture timestamp is what identifies the frame here.
  if (has_last_egress_age_timestamp_ &&
      last_egress_age_capture_us_ == capture.us()) {
    return;
  }
  const int64_t now_us = clock_->CurrentTimeUs();
  const int64_t age_us = now_us - capture.us();
  // Negative ages mean a clock discontinuity, not a fast path.
  if (age_us < 0 || age_us > 3'000'000) {
    return;
  }
  last_egress_age_capture_us_ = capture.us();
  has_last_egress_age_timestamp_ = true;
  const int64_t now_ms = now_us / 1000;
  egress_age_.Add(now_ms, age_us, kEgressAgeWindowMs);
  if (now_ms - last_egress_age_log_ms_ < kEgressAgeLogIntervalMs) {
    return;
  }
  last_egress_age_log_ms_ = now_ms;
  const auto [avg_us, p95_us] =
      egress_age_.Summary(now_ms - kEgressAgeWindowMs);
  if (avg_us == 0) {
    return;
  }
  LOG_INFO(
      "Send egress frame age: channel={} avg_ms={:.1f} p95_ms={:.1f} "
      "samples={}",
      channel_name_, static_cast<double>(avg_us) / 1000.0,
      static_cast<double>(p95_us) / 1000.0, egress_age_.samples.size());
}

void VideoChannelSend::OnSentRtpPacket(
    std::unique_ptr<webrtc::RtpPacketToSend> packet) {
  if (!packet) {
    return;
  }

  RecordEgressFrameAge(*packet);

  // The pacer callback has assigned the final sequence number and send-time
  // extension, and the media datagram has been sent successfully. Protect these
  // exact plaintext bytes, then enqueue repairs through the same pacer/SRTP
  // path.
  if (fec_enabled_ && rtx_enabled_ && paced_sender_ &&
      fec_state_ && fec_state_->active.load() &&
      packet->packet_type() == webrtc::RtpPacketMediaType::kVideo) {
    auto repairs =
        fec_state_->sender.AddPacket(packet->Buffer().data(), packet->Size(),
                              rtx_ssrc_, clock_->CurrentTimeMs(), packet->is_key_frame());
    const int64_t now_ms = clock_->CurrentTimeMs();
    if (now_ms - last_fec_stats_ms_ >= 5000) {
      const auto& stats = fec_state_->sender.Stats();
      LOG_DEBUG(
          "FEC send: channel={} source={} repair={} budget_skips={} "
          "rejected={} codec_errors={}",
          channel_name_, stats.source_packets, stats.repair_packets,
          stats.budget_skips, stats.rejected_packets, stats.codec_errors);
      last_fec_stats_ms_ = now_ms;
    }
    EnqueueRepairs(fec_state_, std::move(repairs));
    ScheduleFecFlush(fec_state_);
  }
  MaybeSendSenderReport(*packet);

  if (!task_queue_history_ || history_shutdown_.load()) {
    return;
  }
  task_queue_history_->PostTask([this, packet = std::move(packet)]() mutable {
    if (packet->retransmitted_sequence_number()) {
      rtp_packet_history_.MarkPacketAsSent(
          packet->retransmitted_sequence_number().value());
    } else if (packet->packet_type() == webrtc::RtpPacketMediaType::kVideo) {
      rtp_packet_history_.PutRtpPacket(std::move(packet),
                                       clock_->CurrentTime());
    }
  });
}

void VideoChannelSend::MaybeSendSenderReport(
    const webrtc::RtpPacketToSend& packet) {
  if (!clock_ || !ice_agent_ || packet.Ssrc() != ssrc_ ||
      packet.retransmitted_sequence_number().has_value() ||
      packet.packet_type() != webrtc::RtpPacketMediaType::kVideo) {
    return;
  }

  const int64_t now_us = clock_->CurrentTimeUs();
  uint32_t packet_count = 0;
  uint32_t octet_count = 0;
  {
    std::lock_guard<std::mutex> lock(sender_report_mtx_);
    ++sender_packet_count_;
    sender_octet_count_ += static_cast<uint32_t>(packet.payload_size());
    if (last_sender_report_time_us_ != 0 &&
        now_us - last_sender_report_time_us_ < kSenderReportIntervalUs) {
      return;
    }
    last_sender_report_time_us_ = now_us;
    packet_count = sender_packet_count_;
    octet_count = sender_octet_count_;
  }

  SenderReport sender_report;
  sender_report.SetSenderSsrc(ssrc_);
  sender_report.SetNtpTimestamp(clock_->MonotonicTimeUsToNtp(now_us));
  sender_report.SetTimestamp(
      rtp_timestamp_generator_.TimestampForPaddingTimeUs(now_us));
  sender_report.SetSenderPacketCount(packet_count);
  sender_report.SetSenderOctetCount(octet_count);
  if (!sender_report.Build() ||
      ice_agent_->Send(reinterpret_cast<const char*>(sender_report.Buffer()),
                       sender_report.Size()) < 0) {
    LOG_WARN("Failed sending video RTCP sender report for SSRC {}", ssrc_);
  }
}

void VideoChannelSend::OnRtpPacketSendFailed(
    const webrtc::RtpPacketToSend& packet) {
  if (!task_queue_history_ || history_shutdown_.load()) {
    return;
  }

  if (packet.retransmitted_sequence_number().has_value()) {
    const uint16_t original_sequence_number =
        *packet.retransmitted_sequence_number();
    task_queue_history_->PostTask([this, original_sequence_number] {
      rtp_packet_history_.MarkPacketAsAborted(original_sequence_number);
    });
    return;
  }

  // A failed original media packet still owns a valid media sequence number.
  // Retain it so a gap observed after transport recovery can be repaired.
  if (packet.packet_type() == webrtc::RtpPacketMediaType::kVideo) {
    auto packet_copy =
        std::make_unique<webrtc::RtpPacketToSend>(packet);
    task_queue_history_->PostTask(
        [this, packet = std::move(packet_copy)]() mutable {
          rtp_packet_history_.PutRtpPacket(std::move(packet),
                                           clock_->CurrentTime());
        });
  }
}

void VideoChannelSend::OnReceiveNack(
    const std::vector<uint16_t>& nack_sequence_numbers) {
  // int64_t rtt = rtt_ms();
  // if (rtt == 0) {
  //   if (std::optional<webrtc::TimeDelta> average_rtt =
  //           rtcp_receiver_.AverageRtt()) {
  //     rtt = average_rtt->ms();
  //   }
  // }

  if (!rtx_enabled_ || !task_queue_history_ ||
      nack_sequence_numbers.empty()) {
    return;
  }

  bool schedule_task = false;
  {
    std::lock_guard<std::mutex> lock(pending_nacks_mtx_);
    if (history_shutdown_.load()) {
      return;
    }

    for (uint16_t sequence_number : nack_sequence_numbers) {
      if (pending_nack_sequence_numbers_.size() >=
          RtpPacketHistory::kMaxCapacity) {
        break;
      }
      pending_nack_sequence_numbers_.insert(sequence_number);
    }
    if (!nack_task_scheduled_ && !pending_nack_sequence_numbers_.empty()) {
      nack_task_scheduled_ = true;
      schedule_task = true;
    }
  }

  if (schedule_task &&
      !task_queue_history_->PostTask([this] { ProcessPendingNacks(); })) {
    std::lock_guard<std::mutex> lock(pending_nacks_mtx_);
    nack_task_scheduled_ = false;
  }
}

void VideoChannelSend::SetTransportTuning(const TransportTuning& tuning) {
  transport_tuning_ = tuning;
}

void VideoChannelSend::OnRttUpdate(int64_t rtt_ms) {
  if (rtt_ms <= 0 || rtt_ms > 2000 || !task_queue_history_ ||
      history_shutdown_.load()) {
    return;
  }

  task_queue_history_->PostTask([this, rtt_ms] {
    if (!history_shutdown_.load()) {
      rtp_packet_history_.SetRtt(webrtc::TimeDelta::Millis(rtt_ms));
    }
  });
}

void VideoChannelSend::ProcessPendingNacks() {
  constexpr size_t kMaxNacksPerTask = 512;
  std::vector<uint16_t> packet_ids;
  packet_ids.reserve(kMaxNacksPerTask);

  {
    std::lock_guard<std::mutex> lock(pending_nacks_mtx_);
    if (history_shutdown_.load()) {
      pending_nack_sequence_numbers_.clear();
      nack_task_scheduled_ = false;
      return;
    }

    auto it = pending_nack_sequence_numbers_.begin();
    while (it != pending_nack_sequence_numbers_.end() &&
           packet_ids.size() < kMaxNacksPerTask) {
      packet_ids.push_back(*it);
      it = pending_nack_sequence_numbers_.erase(it);
    }
  }

  for (uint16_t seq_no : packet_ids) {
    if (history_shutdown_.load()) {
      break;
    }
    if (ReSendPacket(seq_no) < 0) {
      LOG_WARN("Failed resending RTP packet {}", seq_no);
    }
  }

  bool reschedule = false;
  {
    std::lock_guard<std::mutex> lock(pending_nacks_mtx_);
    if (history_shutdown_.load() || pending_nack_sequence_numbers_.empty()) {
      pending_nack_sequence_numbers_.clear();
      nack_task_scheduled_ = false;
    } else {
      reschedule = true;
    }
  }

  if (reschedule &&
      !task_queue_history_->PostTask([this] { ProcessPendingNacks(); })) {
    std::lock_guard<std::mutex> lock(pending_nacks_mtx_);
    nack_task_scheduled_ = false;
  }
}

std::vector<std::unique_ptr<RtpPacket>> VideoChannelSend::GeneratePadding(
    uint32_t payload_size, int64_t padding_time_us) {
  if (padding_packetizer_) {
    const uint32_t rtp_timestamp =
        rtp_timestamp_generator_.TimestampForPaddingTimeUs(padding_time_us);
    return padding_packetizer_->BuildPadding(
        payload_size, rtp_timestamp, true);
  }
  return std::vector<std::unique_ptr<RtpPacket>>{};
}

void VideoChannelSend::Destroy() {
  if (fec_state_) fec_state_->active.store(false);
  if (paced_sender_) paced_sender_->UnregisterVideoSsrc(ssrc_);
  if (task_queue_history_) {
    history_shutdown_.store(true);
    {
      std::lock_guard<std::mutex> lock(pending_nacks_mtx_);
      pending_nack_sequence_numbers_.clear();
      nack_task_scheduled_ = false;
    }
    // At teardown retransmissions are no longer useful. Drop queued work and
    // wait only for the currently executing history operation to finish.
    task_queue_history_->ClearTasks();
    task_queue_history_->Stop();
  }
}

int VideoChannelSend::SendVideo(const EncodedFrame& encoded_frame,
                                uint32_t* timestamp) {
  if (!rtp_packetizer_ || !paced_sender_) return -1;
  const bool is_key_frame =
      encoded_frame.FrameType() == VideoFrameType::kVideoFrameKey;
  rtp_packetizer_->SetIsKeyFrame(is_key_frame);
  // The epoch advances once per key frame; only the sender side knows when a
  // frame is a synchronization point, and the receiver needs that answer
  // inside the frame itself (S1-B).
  if (is_key_frame) {
    if (recovery_epoch_ == 0) recovery_epoch_ = 1;
    ++recovery_epoch_;
  }
  // Stamping every frame (not just key frames) is what lets the receiver tell
  // "this delta belongs to the new IDR I just got" from "this delta belongs to
  // the frame I gave up on" (S1-B2). The epoch itself still only advances when
  // a key frame is encoded.
  rtp_packetizer_->SetRecoveryEpoch(
      transport_tuning_.recovery_epoch_extension > 0, recovery_epoch_);
  const uint32_t rtp_timestamp =
      rtp_timestamp_generator_.TimestampForCaptureTimeUs(
          encoded_frame.CapturedTimestamp());
  std::vector<std::unique_ptr<RtpPacket>> rtp_packets =
      rtp_packetizer_->Build((uint8_t*)encoded_frame.Buffer(),
                             (uint32_t)encoded_frame.Size(), rtp_timestamp,
                             true);
  for (size_t index = 0; index < rtp_packets.size(); ++index) {
    auto* packet_to_send =
        static_cast<webrtc::RtpPacketToSend*>(rtp_packets[index].get());
    packet_to_send->set_is_key_frame(is_key_frame);
    packet_to_send->set_first_packet_of_frame(index == 0);
  }

#ifdef SAVE_RTP_SENT_STREAM
  fwrite((unsigned char*)encoded_frame.Buffer(), 1, encoded_frame.Size(),
         file_rtp_sent_);
#endif
  if (timestamp) *timestamp = rtp_timestamp;
  return paced_sender_->EnqueueRtpPackets(
      rtp_packets, encoded_frame.CapturedTimestamp(), channel_name_);
}

int32_t VideoChannelSend::ReSendPacket(uint16_t packet_id) {
  if (!rtx_enabled_ || !paced_sender_) {
    return -1;
  }

  int32_t packet_size = 0;
  std::unique_ptr<webrtc::RtpPacketToSend> packet =
      rtp_packet_history_.GetPacketAndMarkAsPending(
          packet_id, [&](const webrtc::RtpPacketToSend& stored_packet) {
            packet_size = stored_packet.size();
            auto retransmit_packet =
                std::make_unique<webrtc::RtpPacketToSend>(stored_packet);

            const uint16_t original_sequence_number =
                stored_packet.SequenceNumber();
            retransmit_packet->SetSsrc(rtx_ssrc_);
            retransmit_packet->SetPayloadType(rtp::VideoRtxPayloadType(stored_packet.PayloadType()));
            retransmit_packet->set_retransmitted_sequence_number(
                original_sequence_number);
            retransmit_packet->set_original_ssrc(stored_packet.Ssrc());
            if (!retransmit_packet->BuildRtxPacket()) {
              return std::unique_ptr<webrtc::RtpPacketToSend>();
            }
            return retransmit_packet;
          });
  if (packet_size == 0) {
    // Packet was not found, is already pending, or was sent too recently.
    return 0;
  }
  if (!packet) {
    LOG_WARN("Failed building RTX packet for OSN {}", packet_id);
    return -1;
  }

  packet->set_packet_type(webrtc::RtpPacketMediaType::kRetransmission);
  packet->set_fec_protect_packet(false);
  const int enqueue_result =
      paced_sender_->EnqueueRtpPacket(std::move(packet));
  if (enqueue_result < 0) {
    rtp_packet_history_.MarkPacketAsAborted(packet_id);
  }
  return enqueue_result;
}
}  // namespace minirtc
