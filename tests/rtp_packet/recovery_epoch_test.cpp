// Standalone check for the S1-B recovery-epoch RTP extension.
//
// The minirtc test directory holds hand-compiled programs rather than a
// registered test suite, so this file keeps the same shape: one main(), no
// external framework.
//
// Build with xmake (preferred, picks up the right includes and spdlog):
//   xmake build minirtc_recovery_epoch_test
// or by hand:
//   c++ -std=c++17 -I src -I src/rtp/rtp_packet -I src/rtp/rtp_packetizer \
//       tests/rtp_packet/recovery_epoch_test.cpp \
//       src/rtp/rtp_packet/*.cpp src/rtp/rtp_packetizer/*.cpp \
//       -o recovery_epoch_test
#include <cstdint>
#include <cstdio>
#include <vector>

#include "rtp_packet.h"
#include "rtp_packetizer_h264.h"

namespace {

int g_failures = 0;

void Check(bool condition, const char* name) {
  if (condition) {
    std::printf("PASS %s\n", name);
  } else {
    std::printf("FAIL %s\n", name);
    ++g_failures;
  }
}

// Builds a raw RTP packet: 12-byte header with the extension bit set, a
// two-byte extension block of |extension_words| 32-bit words, then one
// payload byte.
std::vector<uint8_t> MakePacket(const std::vector<uint8_t>& extension_data,
                                uint16_t extension_words) {
  std::vector<uint8_t> packet = {
      0x90,        // version 2, extension bit set, no padding/csrc
      0x60,        // marker off, payload type 96
      0x00, 0x01,  // sequence number
      0x00, 0x00, 0x17, 0x70,  // timestamp
      0x00, 0x00, 0x30, 0x39,  // ssrc
      0x10, 0x00,  // two-byte extension profile
      (uint8_t)(extension_words >> 8), (uint8_t)(extension_words & 0xFF),
  };
  packet.insert(packet.end(), extension_data.begin(), extension_data.end());
  packet.push_back(0x41);  // payload
  return packet;
}

void ParsesWriterOutput() {
  minirtc::RtpPacketizerH264 packetizer(0x1234);
  packetizer.SetRecoveryEpoch(true, 11);
  std::vector<uint8_t> payload(64, 0x41);

  auto packets = packetizer.BuildNalu(payload.data(), (uint32_t)payload.size(),
                                      90000, false);
  Check(packets.size() == 1, "writer: one packet for a short NAL");
  if (packets.empty()) return;

  const minirtc::RtpPacket& packet = *packets.front();
  Check(packet.HasExtension(), "writer: extension bit set");
  Check(packet.ExtensionProfile() == 0x1000, "writer: two-byte profile");
  Check(packet.ExtensionLen() == 2, "writer: two 32-bit words");

  uint32_t epoch = 0;
  Check(packet.GetRecoveryEpoch(&epoch), "writer: epoch readable");
  Check(epoch == 11, "writer: epoch value preserved");

  auto extensions = packet.Extensions();
  Check(extensions.size() == 1, "writer: exactly one extension element");
  if (extensions.size() == 1) {
    Check(extensions[0].id == 32, "writer: extension id 32");
    Check(extensions[0].len == 4, "writer: extension carries four bytes");
  }
}

void DisabledWriterLeavesPacketAlone() {
  minirtc::RtpPacketizerH264 packetizer(0x1234);
  std::vector<uint8_t> payload(64, 0x41);

  auto packets = packetizer.BuildNalu(payload.data(), (uint32_t)payload.size(),
                                      90000, false);
  Check(packets.size() == 1, "disabled: one packet");
  if (packets.empty()) return;

  const minirtc::RtpPacket& packet = *packets.front();
  Check(!packet.HasExtension(), "disabled: no extension bit");
  uint32_t epoch = 0;
  Check(!packet.GetRecoveryEpoch(&epoch), "disabled: no epoch readable");
}

void AbsSendTimeWins() {
  minirtc::RtpPacketizerH264 packetizer(0x1234);
  packetizer.SetAbsoluteSendTimeExtensionId((uint8_t)1);
  packetizer.SetRecoveryEpoch(true, 9);
  std::vector<uint8_t> payload(64, 0x41);

  auto packets = packetizer.BuildNalu(payload.data(), (uint32_t)payload.size(),
                                      90000, false);
  Check(packets.size() == 1, "abs-send-time: one packet");
  if (packets.empty()) return;

  const minirtc::RtpPacket& packet = *packets.front();
  Check(packet.ExtensionProfile() == 0xBEDE,
        "abs-send-time: one-byte profile kept");
  uint32_t epoch = 0;
  Check(!packet.GetRecoveryEpoch(&epoch),
        "abs-send-time: epoch is not emitted");
}

void ParserRejectsOverrun() {
  // Element claims eight bytes of data but the block only holds four.
  std::vector<uint8_t> extension = {0x20, 0x08, 0x00, 0x00, 0x00, 0x0B, 0x00,
                                    0x00};
  auto packet_bytes = MakePacket(extension, 2);

  minirtc::RtpPacket packet(packet_bytes.data(), (uint32_t)packet_bytes.size());
  Check(!packet.Build(packet_bytes.data(), (uint32_t)packet_bytes.size()),
        "parser: element longer than the block is rejected");
}

void ParserHandlesSinglePaddingByte() {
  // One 0x00 pad byte, then the element, then a pad byte to reach 32 bits.
  std::vector<uint8_t> extension = {0x00, 0x20, 0x04, 0x00,
                                    0x00, 0x00, 0x09, 0x00};
  auto packet_bytes = MakePacket(extension, 2);

  minirtc::RtpPacket packet;
  Check(packet.Build(packet_bytes.data(), (uint32_t)packet_bytes.size()),
        "parser: packet with a single pad byte parses");
  uint32_t epoch = 0;
  Check(packet.GetRecoveryEpoch(&epoch),
        "parser: element after a single pad byte is found");
  Check(epoch == 9, "parser: epoch after padding keeps its value");
}

void ParserReadsHandcraftedBlock() {
  // Element first, two pad bytes last: the layout the writer emits.
  std::vector<uint8_t> extension = {0x20, 0x04, 0x00,
                                    0x00, 0x00, 0x07, 0x00, 0x00};
  auto packet_bytes = MakePacket(extension, 2);

  minirtc::RtpPacket packet;
  Check(packet.Build(packet_bytes.data(), (uint32_t)packet_bytes.size()),
        "parser: handcrafted block parses");
  Check(packet.ExtensionProfile() == 0x1000,
        "parser: handcrafted block is two-byte");
  uint32_t epoch = 0;
  Check(packet.GetRecoveryEpoch(&epoch), "parser: handcrafted epoch found");
  Check(epoch == 7, "parser: handcrafted epoch value");
}

// A frame that fragments into several RTP packets must carry one epoch on
// every packet: the receiver stores it per frame, so a mixed frame would be
// read as a sender bug rather than something to reconcile.
void EpochStableAcrossFramePackets() {
  minirtc::RtpPacketizerH264 packetizer(0x1234);
  packetizer.SetRecoveryEpoch(true, 21);
  std::vector<uint8_t> payload(5000, 0x41);

  // Build() is the entry point that picks single-NAL versus FU-A; calling the
  // single-NAL helper directly would not fragment at all.
  auto packets = packetizer.Build(payload.data(), (uint32_t)payload.size(),
                                  90000, true);
  Check(packets.size() > 1, "frame: payload fragments into several packets");
  bool all_same = true;
  uint32_t first = 0;
  for (size_t i = 0; i < packets.size(); ++i) {
    uint32_t epoch = 0;
    if (!packets[i]->GetRecoveryEpoch(&epoch)) {
      all_same = false;
      break;
    }
    if (i == 0) {
      first = epoch;
    } else if (epoch != first) {
      all_same = false;
    }
  }
  Check(all_same, "frame: every packet of a frame carries the same epoch");
  Check(first == 21, "frame: epoch value preserved across fragments");
}

// The packetizer reports whatever it was told; advancing the epoch per key
// frame is the sender's job, so a later call must be reflected on the wire.
void EpochFollowsTheLatestCall() {
  minirtc::RtpPacketizerH264 packetizer(0x1234);
  std::vector<uint8_t> payload(64, 0x41);

  packetizer.SetRecoveryEpoch(true, 30);
  auto first = packetizer.BuildNalu(payload.data(), (uint32_t)payload.size(),
                                    90000, true);
  packetizer.SetRecoveryEpoch(true, 31);
  auto second = packetizer.BuildNalu(payload.data(), (uint32_t)payload.size(),
                                     90000, false);
  if (first.empty() || second.empty()) {
    Check(false, "epoch: packets built");
    return;
  }
  uint32_t epoch = 0;
  Check(first.front()->GetRecoveryEpoch(&epoch) && epoch == 30,
        "epoch: first call value on the wire");
  Check(second.front()->GetRecoveryEpoch(&epoch) && epoch == 31,
        "epoch: later call value on the wire");

  packetizer.SetRecoveryEpoch(false, 0);
  auto third = packetizer.BuildNalu(payload.data(), (uint32_t)payload.size(),
                                    90000, false);
  if (third.empty()) {
    Check(false, "epoch: packet built after disabling");
    return;
  }
  Check(!third.front()->GetRecoveryEpoch(&epoch),
        "epoch: disabling stops emitting the extension");
}
}  // namespace

int main() {
  ParsesWriterOutput();
  DisabledWriterLeavesPacketAlone();
  AbsSendTimeWins();
  ParserRejectsOverrun();
  ParserHandlesSinglePaddingByte();
  ParserReadsHandcraftedBlock();
  EpochStableAcrossFramePackets();
  EpochFollowsTheLatestCall();

  if (g_failures != 0) {
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("all checks passed\n");
  return 0;
}
