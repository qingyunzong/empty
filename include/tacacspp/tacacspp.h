// SPDX-License-Identifier: MIT
//
// tacacspp - embeddable C++20 streaming TACACS+ (RFC 8907) codec and session
// sequence validation library.
//
// All byte access is bounds-checked. The decoder accepts arbitrary TCP byte
// stream fragments; feeding a packet whole or one byte at a time yields
// identical decoded results. PacketView instances and the spans they contain
// are only valid for the duration of the decoder callback.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tacacspp {

// ---------------------------------------------------------------------------
// Constants (RFC 8907 section 4)
// ---------------------------------------------------------------------------

inline constexpr std::size_t kHeaderSize = 12;
inline constexpr std::uint8_t kProtocolVersion = 12;       // TAC_PLUS Major 12, Minor 0
inline constexpr std::uint8_t kFlagUnencrypted = 0x01;     // TAC_PLUS_UNENCRYPTED_FLAG
inline constexpr std::uint8_t kFlagSingleConnect = 0x04;   // TAC_PLUS_SINGLE_CONNECT_FLAG
inline constexpr std::uint8_t kFlagDefinedMask =
    kFlagUnencrypted | kFlagSingleConnect;
inline constexpr std::uint8_t kMaxSequenceNumber = 254;    // seq 255 MUST NOT be used
inline constexpr std::size_t kDefaultMaxBody = 256u * 1024u;
inline constexpr std::size_t kDefaultMaxSessions = 4096;

enum class PacketType : std::uint8_t {
  Authentication = 1,
  Authorization = 2,
  Accounting = 3,
};

// Direction of the byte stream the decoder is attached to. Client streams
// carry odd sequence numbers, server streams even ones.
enum class Role {
  Client,
  Server,
};

enum class BodyKind {
  Unknown,
  AuthenticationRequest,
  AuthenticationReply,
  AuthenticationContinue,
  AuthorizationRequest,
  AuthorizationReply,
  AccountingRequest,
  AccountingReply,
};

enum class Error {
  Ok = 0,
  TruncatedHeader,        // stream ended with a partial 12-byte header
  BadVersion,             // version octet is not 12
  BadPacketType,          // type octet outside {1,2,3}
  ReservedFlags,          // undefined flag bits are set
  SequenceOutOfRange,     // seq_no is 0 or greater than 254
  SequenceParity,         // odd/even rule violated for the configured role
  SequenceRegression,     // seq_no did not increment by exactly one
  SessionRestart,         // a known session_id restarts at seq_no 1
  VersionChanged,         // version changed inside a session
  UnencryptedChanged,     // encryption flag changed inside a session
  SingleConnectInvalid,   // single-connect flag used outside the first packet
  BodyTooLarge,           // header length exceeds Config::max_body
  TruncatedBody,          // stream ended before the advertised body arrived
  LengthMismatch,         // variable-length sub-fields do not close over body
  BadEnum,                // fixed enumeration field holds an undefined value
  NoSharedSecret,         // encrypted packet but no secret configured
  OutOfMemory,
};

std::string_view to_string(Error error) noexcept;

// ---------------------------------------------------------------------------
// Decoded packet representation
// ---------------------------------------------------------------------------

struct Header {
  std::uint8_t version = 0;
  PacketType type = PacketType::Authentication;
  std::uint8_t seq_no = 0;
  std::uint8_t flags = 0;
  std::uint32_t session_id = 0;
  std::uint32_t length = 0;
};

// A length-prefixed TACACS+ variable field. data.size() == length.
struct Field {
  std::uint16_t length = 0;
  std::span<const std::uint8_t> data;
};

// Flat view of every possible TACACS+ body. Fields that do not apply to the
// reported BodyKind are default constructed. All spans reference decoder-
// owned storage and stay valid only until the callback returns.
struct PacketView {
  Header header;
  BodyKind kind = BodyKind::Unknown;
  bool encrypted = false;
  std::span<const std::uint8_t> raw_body;

  // Fixed octets (meaning depends on BodyKind).
  std::uint8_t action = 0;
  std::uint8_t priv_lvl = 0;
  std::uint8_t authen_type = 0;
  std::uint8_t authen_service = 0;
  std::uint8_t authen_method = 0;
  std::uint8_t status = 0;
  std::uint8_t msg_flags = 0;
  std::uint8_t arg_count = 0;

  Field user;
  Field port;
  Field rem_addr;
  Field data;
  Field server_msg;
  Field user_msg;
  std::span<const Field> args;
};

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

struct Config {
  // Reject packets whose advertised body exceeds this many octets.
  std::size_t max_body = kDefaultMaxBody;
  // LRU cap for multiplexed session state on one TCP connection.
  std::size_t max_sessions = kDefaultMaxSessions;
  // Stream direction; drives sequence-number parity validation.
  Role role = Role::Client;
  // Shared secret used for MD5 pseudo-random pad deobfuscation/obfuscation.
  std::string shared_secret;
  // Deobfuscate encrypted bodies before sub-field parsing. When false,
  // encrypted packets are delivered with BodyKind::Unknown and raw body only.
  bool deobfuscate = true;
  // Track per-session-id state (sequence progression, flag stability, ...).
  bool enforce_sessions = true;
  // Enforce client=odd / server=even sequence parity.
  bool check_parity = true;
  // Reject undefined enumeration values in fixed fields.
  bool check_enums = true;
  // Reject packets setting flag bits outside the defined 0x01 / 0x04 mask.
  bool check_reserved_flags = true;
};

// ---------------------------------------------------------------------------
// Streaming decoder
// ---------------------------------------------------------------------------

struct FeedResult {
  Error error = Error::Ok;
  std::size_t packets = 0;
  // Total stream octets consumed (including the offending packet on error).
  std::size_t bytes_consumed = 0;
  // Absolute stream offset at which the error was detected.
  std::size_t error_offset = 0;
};

using DecoderCallback = void (*)(void* user, const PacketView& packet);

class StreamDecoder {
 public:
  explicit StreamDecoder(Config config = {});
  ~StreamDecoder();

  StreamDecoder(const StreamDecoder&) = delete;
  StreamDecoder& operator=(const StreamDecoder&) = delete;
  StreamDecoder(StreamDecoder&&) noexcept;
  StreamDecoder& operator=(StreamDecoder&&) noexcept;

  // Feed a byte-stream fragment. Every fully framed packet contained in the
  // accumulated stream is passed to the callback before this call returns.
  // On a malformed packet processing stops, the result carries the error and
  // reset() must be called before any further data is accepted.
  FeedResult feed(std::span<const std::uint8_t> chunk,
                  DecoderCallback callback, void* user);

  // Convenience overload for type-erased callables.
  FeedResult feed(std::span<const std::uint8_t> chunk,
                  const std::function<void(const PacketView&)>& callback);

  // Templated, allocation-free trampoline overload.
  template <class F>
  FeedResult feed(std::span<const std::uint8_t> chunk, F&& callback) {
    using Callable = std::remove_reference_t<F>;
    static DecoderCallback const thunk =
        [](void* user, const PacketView& packet) {
          (*static_cast<Callable*>(user))(packet);
        };
    return feed(chunk, thunk,
                const_cast<void*>(static_cast<const void*>(std::addressof(callback))));
  }

  void reset() noexcept;
  std::size_t buffered_bytes() const noexcept;
  Error last_error() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Standalone session sequence/state validator (multiplex-safe)
// ---------------------------------------------------------------------------

class SessionTable {
 public:
  explicit SessionTable(Config config = {});
  ~SessionTable();

  SessionTable(const SessionTable&) = delete;
  SessionTable& operator=(const SessionTable&) = delete;
  SessionTable(SessionTable&&) noexcept;
  SessionTable& operator=(SessionTable&&) noexcept;

  // Validate a header against the per-session-id state machine, creating or
  // advancing the session entry. Returns Error::Ok or the first violation.
  Error validate(const Header& header, Role role);

  void forget(std::uint32_t session_id);
  void clear() noexcept;
  std::size_t size() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------

Header make_header(PacketType type, std::uint32_t session_id,
                   std::uint8_t seq_no,
                   std::uint8_t flags = 0) noexcept;

struct AuthRequestBody {
  std::uint8_t action = 1;
  std::uint8_t priv_lvl = 0;
  std::uint8_t authen_type = 0;
  std::uint8_t authen_service = 0;
  std::span<const std::uint8_t> user;
  std::span<const std::uint8_t> port;
  std::span<const std::uint8_t> rem_addr;
  std::span<const std::uint8_t> data;
};

struct AuthReplyBody {
  std::uint8_t status = 1;
  std::uint8_t flags = 0;
  std::span<const std::uint8_t> server_msg;
  std::span<const std::uint8_t> data;
};

struct AuthContinueBody {
  std::uint8_t flags = 0;
  std::span<const std::uint8_t> user_msg;
  std::span<const std::uint8_t> data;
};

struct AuthorizationRequestBody {
  std::uint8_t authen_method = 0;
  std::uint8_t priv_lvl = 0;
  std::uint8_t authen_type = 0;
  std::uint8_t authen_service = 0;
  std::span<const std::uint8_t> user;
  std::span<const std::uint8_t> port;
  std::span<const std::uint8_t> rem_addr;
  std::vector<std::span<const std::uint8_t>> args;
};

struct AuthorizationReplyBody {
  std::uint8_t status = 1;
  std::span<const std::uint8_t> server_msg;
  std::span<const std::uint8_t> data;
  std::vector<std::span<const std::uint8_t>> args;
};

struct AccountingRequestBody {
  std::uint8_t flags = 1;
  std::uint8_t authen_method = 0;
  std::uint8_t priv_lvl = 0;
  std::uint8_t authen_type = 0;
  std::uint8_t authen_service = 0;
  std::span<const std::uint8_t> user;
  std::span<const std::uint8_t> port;
  std::span<const std::uint8_t> rem_addr;
  std::vector<std::span<const std::uint8_t>> args;
};

struct AccountingReplyBody {
  std::uint8_t status = 1;
  std::span<const std::uint8_t> server_msg;
  std::span<const std::uint8_t> data;
};

// Assemble a complete packet from an already serialized body, applying the
// RFC 8907 MD5 pseudo-random pad unless the unencrypted flag is set. Throws
// std::invalid_argument when the body cannot be represented (too large,
// encrypted without a secret, bad type).
std::vector<std::uint8_t> encode_packet(
    Header header, std::span<const std::uint8_t> body,
    std::string_view shared_secret);

std::vector<std::uint8_t> encode_auth_request(
    Header header, const AuthRequestBody& body, std::string_view shared_secret);
std::vector<std::uint8_t> encode_auth_reply(
    Header header, const AuthReplyBody& body, std::string_view shared_secret);
std::vector<std::uint8_t> encode_auth_continue(
    Header header, const AuthContinueBody& body, std::string_view shared_secret);
std::vector<std::uint8_t> encode_authorization_request(
    Header header, const AuthorizationRequestBody& body,
    std::string_view shared_secret);
std::vector<std::uint8_t> encode_authorization_reply(
    Header header, const AuthorizationReplyBody& body,
    std::string_view shared_secret);
std::vector<std::uint8_t> encode_accounting_request(
    Header header, const AccountingRequestBody& body,
    std::string_view shared_secret);
std::vector<std::uint8_t> encode_accounting_reply(
    Header header, const AccountingReplyBody& body,
    std::string_view shared_secret);

}  // namespace tacacspp
