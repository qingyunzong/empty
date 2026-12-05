#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>
#include <variant>

#include "srtp/bytes.hpp"
#include "srtp/index_estimate.hpp"
#include "srtp/key_ring.hpp"
#include "srtp/replay_window.hpp"

namespace srtp {

enum class SrtpStatus {
  Ok,
  MalformedPacket,   // too short / bad RTP/RTCP header / inconsistent lengths
  Replay,            // bitmap hit or index outside the replay window
  AuthenticationFailed,  // HMAC tag mismatch (state is NOT updated)
  UnknownMki,        // requested MKI is not present in the key ring
  UnsupportedConfig, // unsupported tag length / window size
};

const char* statusName(SrtpStatus status);

struct SrtpConfig {
  // Authentication tag length in octets: 10 (HMAC-SHA1-80, default) or
  // 4 (HMAC-SHA1-32).
  uint8_t tagLength = 10;
  // Sliding replay bitmap width: 64 or 128 bits.
  std::size_t replayBits = 128;
  // Initial ROC for freshly observed RTP SSRCs (usually 0; an initial ROC
  // may be supplied out-of-band by key management for late joiners).
  uint32_t initialRoc = 0;
  // When false, SRTCP packets are produced with the E bit clear and the
  // RTCP payload left unencrypted (authentication still applied).
  bool encryptRtcp = true;
};

struct ProtectInfo {
  uint32_t ssrc = 0;
  uint64_t index = 0;  // 48-bit RTP index or 31-bit SRTCP index
};

// Embeddable SRTP/SRTCP processing layer for a media gateway.
//
// A single instance multiplexes many SSRCs: each RTP SSRC keeps its own
// verified (s_l, ROC) pair and replay bitmap; each RTCP SSRC keeps its own
// 31-bit SRTCP index and replay bitmap. The KeyRing supplies the master
// keys/MKIs. All cryptographic primitives are built in; there are no third
// party dependencies.
//
// Receive order per packet (matching the task requirements):
//   1. parse plaintext headers / trailing index and tag,
//   2. estimate the 48-bit index with RFC 3711 Appendix A (pure),
//   3. check the sliding replay bitmap,
//   4. select the MKI key and verify HMAC-SHA1 (constant time),
//   5. only on success: commit (s_l, ROC) and the bitmap, then decrypt.
class SrtpGateway {
public:
  SrtpGateway(KeyRing& keyRing, SrtpConfig config = {});

  SrtpStatus protectRtp(ByteView plainRtp, std::vector<uint8_t>& output,
                        const std::vector<uint8_t>* mkiOverride = nullptr,
                        ProtectInfo* info = nullptr);
  SrtpStatus unprotectRtp(ByteView srtpPacket, std::vector<uint8_t>& plainRtp,
                          ProtectInfo* info = nullptr);

  SrtpStatus protectRtcp(ByteView plainRtcp, std::vector<uint8_t>& output,
                         const std::vector<uint8_t>* mkiOverride = nullptr,
                         ProtectInfo* info = nullptr);
  SrtpStatus unprotectRtcp(ByteView srtcpPacket,
                           std::vector<uint8_t>& plainRtcp,
                           ProtectInfo* info = nullptr);

  // Inspection helpers for tests and operational telemetry.
  uint32_t rtpRoc(uint32_t ssrc) const;
  uint16_t rtpHighestSequence(uint32_t ssrc) const;
  uint64_t rtpReplayTop(uint32_t ssrc) const;
  bool rtpReplayMarked(uint32_t ssrc, uint64_t index) const;
  uint32_t rtcpNextSenderIndex(uint32_t ssrc) const;
  uint64_t rtcpReplayTop(uint32_t ssrc) const;
  // Sets the next 31-bit SRTCP sender index for an SSRC (useful when the
  // gateway manages RTCP indices externally or for deterministic vectors).
  void setRtcpSenderIndex(uint32_t ssrc, uint32_t index31);

  const SrtpConfig& config() const { return config_; }
  KeyRing& keyRing() const { return keyRing_; }

private:
  using ReplayBitmap = std::variant<ReplayWindow<64>, ReplayWindow<128>>;

  struct RtpReceiveState {
    RocTracker tracker;
    ReplayBitmap replay;

    explicit RtpReceiveState(std::size_t bits)
        : replay(bits == 64 ? ReplayBitmap(ReplayWindow<64>{})
                            : ReplayBitmap(ReplayWindow<128>{})) {}

    bool replayCheck(uint64_t index) const {
      return std::visit([&](const auto& window) { return window.check(index); },
                        replay);
    }
    void replayAdd(uint64_t index) {
      std::visit([&](auto& window) { window.add(index); }, replay);
    }
    uint64_t replayTop() const {
      return std::visit([](const auto& window) { return window.top(); },
                        replay);
    }
    bool replayMarked(uint64_t index) const {
      return std::visit([&](const auto& window) { return window.marked(index); },
                        replay);
    }
  };

  struct RtpSendState {
    RocTracker tracker;
  };

  struct RtcpReceiveState {
    ReplayBitmap replay;
    explicit RtcpReceiveState(std::size_t bits)
        : replay(bits == 64 ? ReplayBitmap(ReplayWindow<64>{})
                            : ReplayBitmap(ReplayWindow<128>{})) {}

    bool replayCheck(uint64_t index) const {
      return std::visit([&](const auto& window) { return window.check(index); },
                        replay);
    }
    void replayAdd(uint64_t index) {
      std::visit([&](auto& window) { window.add(index); }, replay);
    }
  };

  struct RtcpSendState {
    uint32_t nextIndex = 0;
    bool initialized = false;

    uint32_t allocate() {
      const uint32_t value = nextIndex & 0x7FFFFFFFu;
      nextIndex = (nextIndex + 1u) & 0x7FFFFFFFu;
      initialized = true;
      return value;
    }
    void setIndex(uint32_t index) {
      nextIndex = index & 0x7FFFFFFFu;
      initialized = true;
    }
  };

  const KeyRing::Entry* resolveSendEntry(const std::vector<uint8_t>* mkiOverride) const;
  bool validTagLength() const;

  KeyRing& keyRing_;
  SrtpConfig config_;
  std::unordered_map<uint32_t, RtpSendState> rtpSend_;
  std::unordered_map<uint32_t, RtpReceiveState> rtpReceive_;
  std::unordered_map<uint32_t, RtcpSendState> rtcpSend_;
  std::unordered_map<uint32_t, RtcpReceiveState> rtcpReceive_;
};

}  // namespace srtp
