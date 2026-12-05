#include "srtp/gateway.hpp"

#include <cstring>

#include "srtp/aes128.hpp"
#include "srtp/hmac_sha1.hpp"

namespace srtp {

const char* statusName(SrtpStatus status) {
  switch (status) {
    case SrtpStatus::Ok:
      return "ok";
    case SrtpStatus::MalformedPacket:
      return "malformed packet";
    case SrtpStatus::Replay:
      return "replay";
    case SrtpStatus::AuthenticationFailed:
      return "authentication failed";
    case SrtpStatus::UnknownMki:
      return "unknown MKI";
    case SrtpStatus::UnsupportedConfig:
      return "unsupported configuration";
  }
  return "unknown status";
}

namespace {

struct RtpHeaderInfo {
  uint16_t sequence = 0;
  uint32_t ssrc = 0;
  std::size_t headerLength = 12;
};

bool parseRtpHeader(ByteView packet, RtpHeaderInfo& info) {
  if (packet.size() < 12) {
    return false;
  }
  const uint8_t* p = packet.data();
  if (((p[0] >> 6) & 0x03u) != 2u) {
    return false;
  }
  const unsigned contributionCount = static_cast<unsigned>(p[0] & 0x0Fu);
  const bool hasExtension = ((p[0] >> 4) & 0x01u) != 0;
  info.sequence = loadBe16(p + 2);
  info.ssrc = loadBe32(p + 8);
  info.headerLength = 12u + static_cast<std::size_t>(contributionCount) * 4u;
  if (hasExtension) {
    if (packet.size() < info.headerLength + 4u) {
      return false;
    }
    const uint16_t extensionWords = loadBe16(p + info.headerLength + 2);
    info.headerLength += 4u + static_cast<std::size_t>(extensionWords) * 4u;
  }
  return packet.size() >= info.headerLength;
}

}  // namespace

SrtpGateway::SrtpGateway(KeyRing& keyRing, SrtpConfig config)
    : keyRing_(keyRing), config_(config) {}

bool SrtpGateway::validTagLength() const {
  return config_.tagLength == 4 || config_.tagLength == 10;
}

const KeyRing::Entry* SrtpGateway::resolveSendEntry(
    const std::vector<uint8_t>* mkiOverride) const {
  if (mkiOverride == nullptr) {
    return &keyRing_.active();
  }
  return keyRing_.findByMki(ByteView(*mkiOverride));
}

SrtpStatus SrtpGateway::protectRtp(ByteView plainRtp,
                                   std::vector<uint8_t>& output,
                                   const std::vector<uint8_t>* mkiOverride,
                                   ProtectInfo* info) {
  if (!validTagLength() ||
      (config_.replayBits != 64 && config_.replayBits != 128)) {
    return SrtpStatus::UnsupportedConfig;
  }
  RtpHeaderInfo header;
  if (!parseRtpHeader(plainRtp, header)) {
    return SrtpStatus::MalformedPacket;
  }
  const KeyRing::Entry* entry = resolveSendEntry(mkiOverride);
  if (entry == nullptr) {
    return SrtpStatus::UnknownMki;
  }

  RtpSendState& sendState = rtpSend_[header.ssrc];
  if (!sendState.tracker.initialized()) {
    sendState.tracker.initialize(header.sequence, config_.initialRoc);
  }
  const IndexEstimate estimate = sendState.tracker.estimate(header.sequence);
  const DerivedKeyBundle keys = entry->keysForIndex(estimate.packetIndex);

  const std::vector<uint8_t>& mki = entry->mki();
  const std::size_t tagLength = config_.tagLength;
  output.resize(plainRtp.size() + mki.size() + tagLength);
  std::memcpy(output.data(), plainRtp.data(), plainRtp.size());

  uint8_t counter[16];
  buildPacketCounterBlock(keys.rtp.salt.data(), header.ssrc,
                          estimate.packetIndex, counter);
  aes128CtrXor(keys.rtp.encryptionKey.data(), counter,
               plainRtp.data() + header.headerLength,
               plainRtp.size() - header.headerLength,
               output.data() + header.headerLength);

  uint8_t tag[HmacSha1::kDigestSize];
  HmacSha1::compute(keys.rtp.authenticationKey.data(),
                    keys.rtp.authenticationKey.size(), output.data(),
                    plainRtp.size(), tag);

  std::size_t position = plainRtp.size();
  if (!mki.empty()) {
    std::memcpy(output.data() + position, mki.data(), mki.size());
    position += mki.size();
  }
  std::memcpy(output.data() + position, tag, tagLength);

  sendState.tracker.commit(header.sequence, estimate);
  if (info != nullptr) {
    info->ssrc = header.ssrc;
    info->index = estimate.packetIndex;
  }
  return SrtpStatus::Ok;
}

SrtpStatus SrtpGateway::unprotectRtp(ByteView srtpPacket,
                                     std::vector<uint8_t>& plainRtp,
                                     ProtectInfo* info) {
  if (!validTagLength() ||
      (config_.replayBits != 64 && config_.replayBits != 128)) {
    return SrtpStatus::UnsupportedConfig;
  }
  const std::size_t tagLength = config_.tagLength;
  if (srtpPacket.size() < 12u + tagLength) {
    return SrtpStatus::MalformedPacket;
  }
  RtpHeaderInfo header;
  if (!parseRtpHeader(srtpPacket, header)) {
    return SrtpStatus::MalformedPacket;
  }

  const uint8_t* tag = srtpPacket.data() + srtpPacket.size() - tagLength;
  const KeyRing::Entry* mkiEntry = keyRing_.matchPacketMki(srtpPacket, tagLength);
  const std::size_t mkiLength = (mkiEntry != nullptr) ? mkiEntry->mki().size() : 0;
  if (srtpPacket.size() < tagLength + mkiLength) {
    return SrtpStatus::MalformedPacket;
  }
  const std::size_t authenticatedLength =
      srtpPacket.size() - tagLength - mkiLength;
  if (authenticatedLength < header.headerLength) {
    return SrtpStatus::MalformedPacket;
  }

  RtpReceiveState& receiveState =
      rtpReceive_.try_emplace(header.ssrc, config_.replayBits).first->second;
  if (!receiveState.tracker.initialized()) {
    receiveState.tracker.initialize(header.sequence, config_.initialRoc);
  }
  const IndexEstimate estimate = receiveState.tracker.estimate(header.sequence);

  // Replay bitmap first; authentication and state commit happen afterwards.
  if (!receiveState.replayCheck(estimate.packetIndex)) {
    return SrtpStatus::Replay;
  }

  const KeyRing::Entry* entry =
      (mkiEntry != nullptr) ? mkiEntry : &keyRing_.active();
  const DerivedKeyBundle keys = entry->keysForIndex(estimate.packetIndex);

  uint8_t expectedTag[HmacSha1::kDigestSize];
  HmacSha1::compute(keys.rtp.authenticationKey.data(),
                    keys.rtp.authenticationKey.size(), srtpPacket.data(),
                    authenticatedLength, expectedTag);
  if (!constantTimeEqual(expectedTag, tag, tagLength)) {
    // Forged/tampered packet: do not touch (s_l, ROC) or the bitmap.
    return SrtpStatus::AuthenticationFailed;
  }

  // Authenticated: commit replay state and ROC/s_l exactly once.
  receiveState.replayAdd(estimate.packetIndex);
  receiveState.tracker.commit(header.sequence, estimate);

  plainRtp.resize(authenticatedLength);
  std::memcpy(plainRtp.data(), srtpPacket.data(), authenticatedLength);
  uint8_t counter[16];
  buildPacketCounterBlock(keys.rtp.salt.data(), header.ssrc,
                          estimate.packetIndex, counter);
  aes128CtrXor(keys.rtp.encryptionKey.data(), counter,
               srtpPacket.data() + header.headerLength,
               authenticatedLength - header.headerLength,
               plainRtp.data() + header.headerLength);

  if (info != nullptr) {
    info->ssrc = header.ssrc;
    info->index = estimate.packetIndex;
  }
  return SrtpStatus::Ok;
}

SrtpStatus SrtpGateway::protectRtcp(ByteView plainRtcp,
                                   std::vector<uint8_t>& output,
                                   const std::vector<uint8_t>* mkiOverride,
                                   ProtectInfo* info) {
  if (!validTagLength() ||
      (config_.replayBits != 64 && config_.replayBits != 128)) {
    return SrtpStatus::UnsupportedConfig;
  }
  if (plainRtcp.size() < 8) {
    return SrtpStatus::MalformedPacket;
  }
  const uint8_t* p = plainRtcp.data();
  if (((p[0] >> 6) & 0x03u) != 2u) {
    return SrtpStatus::MalformedPacket;
  }
  const uint32_t ssrc = loadBe32(p + 4);
  const KeyRing::Entry* entry = resolveSendEntry(mkiOverride);
  if (entry == nullptr) {
    return SrtpStatus::UnknownMki;
  }

  RtcpSendState& sendState = rtcpSend_[ssrc];
  const uint32_t index31 = sendState.allocate();
  const uint32_t indexWord =
      (config_.encryptRtcp ? 0x80000000u : 0u) | (index31 & 0x7FFFFFFFu);

  const DerivedKeyBundle keys = entry->keysForIndex(static_cast<uint64_t>(index31));
  const std::vector<uint8_t>& mki = entry->mki();
  const std::size_t tagLength = config_.tagLength;
  const std::size_t indexWordOffset = plainRtcp.size();

  output.resize(plainRtcp.size() + 4u + mki.size() + tagLength);
  std::memcpy(output.data(), plainRtcp.data(), plainRtcp.size());
  if (config_.encryptRtcp && plainRtcp.size() > 8) {
    uint8_t counter[16];
    buildPacketCounterBlock(keys.rtcp.salt.data(), ssrc,
                            static_cast<uint64_t>(index31), counter);
    aes128CtrXor(keys.rtcp.encryptionKey.data(), counter, p + 8,
                 plainRtcp.size() - 8, output.data() + 8);
  }
  storeBe32(output.data() + indexWordOffset, indexWord);

  const std::size_t authenticatedLength = indexWordOffset + 4u;
  uint8_t tag[HmacSha1::kDigestSize];
  HmacSha1::compute(keys.rtcp.authenticationKey.data(),
                    keys.rtcp.authenticationKey.size(), output.data(),
                    authenticatedLength, tag);

  std::size_t position = authenticatedLength;
  if (!mki.empty()) {
    std::memcpy(output.data() + position, mki.data(), mki.size());
    position += mki.size();
  }
  std::memcpy(output.data() + position, tag, tagLength);

  if (info != nullptr) {
    info->ssrc = ssrc;
    info->index = static_cast<uint64_t>(index31);
  }
  return SrtpStatus::Ok;
}

SrtpStatus SrtpGateway::unprotectRtcp(ByteView srtcpPacket,
                                      std::vector<uint8_t>& plainRtcp,
                                      ProtectInfo* info) {
  if (!validTagLength() ||
      (config_.replayBits != 64 && config_.replayBits != 128)) {
    return SrtpStatus::UnsupportedConfig;
  }
  const std::size_t tagLength = config_.tagLength;
  // Minimum: 8-byte RTCP header + 4-byte SRTCP index + tag.
  if (srtcpPacket.size() < 8u + 4u + tagLength) {
    return SrtpStatus::MalformedPacket;
  }
  const uint8_t* packet = srtcpPacket.data();
  if (((packet[0] >> 6) & 0x03u) != 2u) {
    return SrtpStatus::MalformedPacket;
  }
  const uint32_t ssrc = loadBe32(packet + 4);
  const uint8_t* tag = packet + srtcpPacket.size() - tagLength;
  const KeyRing::Entry* mkiEntry = keyRing_.matchPacketMki(srtcpPacket, tagLength);
  const std::size_t mkiLength = (mkiEntry != nullptr) ? mkiEntry->mki().size() : 0;

  // The 4-byte E/index word sits immediately before the optional MKI.
  if (srtcpPacket.size() < tagLength + mkiLength + 4u) {
    return SrtpStatus::MalformedPacket;
  }
  const std::size_t indexWordEnd =
      srtcpPacket.size() - tagLength - mkiLength;  // one past the index word
  const uint32_t indexWord = loadBe32(packet + indexWordEnd - 4u);
  const bool encrypted = ((indexWord >> 31) & 0x01u) != 0;
  const uint32_t index31 = indexWord & 0x7FFFFFFFu;
  const std::size_t rtcpLength = indexWordEnd - 4u;  // original RTCP length
  if (rtcpLength < 8) {
    return SrtpStatus::MalformedPacket;
  }

  RtcpReceiveState& receiveState =
      rtcpReceive_.try_emplace(ssrc, config_.replayBits).first->second;
  if (!receiveState.replayCheck(static_cast<uint64_t>(index31))) {
    return SrtpStatus::Replay;
  }

  const KeyRing::Entry* entry =
      (mkiEntry != nullptr) ? mkiEntry : &keyRing_.active();
  const DerivedKeyBundle keys =
      entry->keysForIndex(static_cast<uint64_t>(index31));

  // Authentication covers the RTCP packet plus the 4-byte E/index word.
  uint8_t expectedTag[HmacSha1::kDigestSize];
  HmacSha1::compute(keys.rtcp.authenticationKey.data(),
                    keys.rtcp.authenticationKey.size(), packet, indexWordEnd,
                    expectedTag);
  if (!constantTimeEqual(expectedTag, tag, tagLength)) {
    return SrtpStatus::AuthenticationFailed;
  }

  std::visit([&](auto& window) { window.add(static_cast<uint64_t>(index31)); },
             receiveState.replay);

  plainRtcp.resize(rtcpLength);
  std::memcpy(plainRtcp.data(), packet, rtcpLength);
  if (encrypted && rtcpLength > 8) {
    uint8_t counter[16];
    buildPacketCounterBlock(keys.rtcp.salt.data(), ssrc,
                            static_cast<uint64_t>(index31), counter);
    aes128CtrXor(keys.rtcp.encryptionKey.data(), counter, packet + 8,
                 rtcpLength - 8, plainRtcp.data() + 8);
  }

  if (info != nullptr) {
    info->ssrc = ssrc;
    info->index = static_cast<uint64_t>(index31);
  }
  return SrtpStatus::Ok;
}

uint32_t SrtpGateway::rtpRoc(uint32_t ssrc) const {
  auto it = rtpReceive_.find(ssrc);
  return (it == rtpReceive_.end()) ? 0u : it->second.tracker.rolloverCounter();
}

uint16_t SrtpGateway::rtpHighestSequence(uint32_t ssrc) const {
  auto it = rtpReceive_.find(ssrc);
  return (it == rtpReceive_.end()) ? 0u
                                   : it->second.tracker.highestSequence();
}

uint64_t SrtpGateway::rtpReplayTop(uint32_t ssrc) const {
  auto it = rtpReceive_.find(ssrc);
  return (it == rtpReceive_.end()) ? 0u : it->second.replayTop();
}

bool SrtpGateway::rtpReplayMarked(uint32_t ssrc, uint64_t index) const {
  auto it = rtpReceive_.find(ssrc);
  return (it == rtpReceive_.end()) ? false : it->second.replayMarked(index);
}

uint32_t SrtpGateway::rtcpNextSenderIndex(uint32_t ssrc) const {
  auto it = rtcpSend_.find(ssrc);
  return (it == rtcpSend_.end()) ? 0u : it->second.nextIndex;
}

void SrtpGateway::setRtcpSenderIndex(uint32_t ssrc, uint32_t index31) {
  rtcpSend_[ssrc].setIndex(index31);
}

uint64_t SrtpGateway::rtcpReplayTop(uint32_t ssrc) const {
  auto it = rtcpReceive_.find(ssrc);
  if (it == rtcpReceive_.end()) {
    return 0;
  }
  return std::visit([](const auto& window) { return window.top(); },
                    it->second.replay);
}

}  // namespace srtp
