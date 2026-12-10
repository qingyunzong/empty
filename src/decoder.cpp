// SPDX-License-Identifier: MIT

#include "tacacspp/tacacspp.h"

#include <new>
#include <utility>

#include "body_parser.h"
#include "crypto.h"
#include "endian.h"
#include "session_tracker.h"

namespace tacacspp {

// ---------------------------------------------------------------------------
// StreamDecoder
// ---------------------------------------------------------------------------

struct StreamDecoder::Impl {
  explicit Impl(Config cfg)
      : config(std::move(cfg)), sessions(cfg.max_sessions) {}

  Config config;
  detail::SessionTracker sessions;
  std::vector<std::uint8_t> buffer;
  std::size_t start = 0;            // consumed octets still retained
  std::size_t total_consumed = 0;   // absolute stream offset
  std::size_t packets = 0;
  Error pending_error = Error::Ok;
  detail::ParseResult parsed;
  PacketView view{};

  void compact() {
    if (start == 0) {
      return;
    }
    buffer.erase(buffer.begin(),
                 buffer.begin() + static_cast<std::ptrdiff_t>(start));
    start = 0;
  }

  void map_view(BodyKind kind) noexcept {
    view.kind = kind;
    view.action = 0;
    view.priv_lvl = 0;
    view.authen_type = 0;
    view.authen_service = 0;
    view.authen_method = 0;
    view.status = 0;
    view.msg_flags = 0;
    view.arg_count = 0;
    view.user = {};
    view.port = {};
    view.rem_addr = {};
    view.data = {};
    view.server_msg = {};
    view.user_msg = {};
    view.args = {};

    const auto& f = parsed.fixed;
    switch (kind) {
      case BodyKind::AuthenticationRequest:
        view.action = f[0];
        view.priv_lvl = f[1];
        view.authen_type = f[2];
        view.authen_service = f[3];
        view.user = parsed.variable[0];
        view.port = parsed.variable[1];
        view.rem_addr = parsed.variable[2];
        view.data = parsed.variable[3];
        break;
      case BodyKind::AuthenticationReply:
        view.status = f[0];
        view.msg_flags = f[1];
        view.server_msg = parsed.variable[0];
        view.data = parsed.variable[3];
        break;
      case BodyKind::AuthenticationContinue:
        view.msg_flags = f[0];
        view.user_msg = parsed.variable[4];
        view.data = parsed.variable[3];
        break;
      case BodyKind::AuthorizationRequest:
        view.authen_method = f[0];
        view.priv_lvl = f[1];
        view.authen_type = f[2];
        view.authen_service = f[3];
        view.arg_count = f[4];
        view.user = parsed.variable[0];
        view.port = parsed.variable[1];
        view.rem_addr = parsed.variable[2];
        view.args = std::span<const Field>(parsed.args);
        break;
      case BodyKind::AuthorizationReply:
        view.status = f[0];
        view.arg_count = f[4];
        view.server_msg = parsed.variable[0];
        view.data = parsed.variable[3];
        view.args = std::span<const Field>(parsed.args);
        break;
      case BodyKind::AccountingRequest:
        view.msg_flags = f[0];
        view.authen_method = f[1];
        view.priv_lvl = f[2];
        view.authen_type = f[3];
        view.authen_service = f[4];
        view.user = parsed.variable[0];
        view.port = parsed.variable[1];
        view.rem_addr = parsed.variable[2];
        view.args = std::span<const Field>(parsed.args);
        view.arg_count = static_cast<std::uint8_t>(parsed.args.size());
        break;
      case BodyKind::AccountingReply:
        view.status = f[0];
        view.server_msg = parsed.variable[0];
        view.data = parsed.variable[3];
        break;
      case BodyKind::Unknown:
        break;
    }
  }
};

StreamDecoder::StreamDecoder(Config config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

StreamDecoder::~StreamDecoder() = default;
StreamDecoder::StreamDecoder(StreamDecoder&&) noexcept = default;
StreamDecoder& StreamDecoder::operator=(StreamDecoder&&) noexcept = default;

void StreamDecoder::reset() noexcept {
  impl_->buffer.clear();
  impl_->start = 0;
  impl_->total_consumed = 0;
  impl_->packets = 0;
  impl_->pending_error = Error::Ok;
  impl_->sessions.clear();
  impl_->parsed = detail::ParseResult{};
  impl_->view = PacketView{};
}

std::size_t StreamDecoder::buffered_bytes() const noexcept {
  return impl_->buffer.size() - impl_->start;
}

Error StreamDecoder::last_error() const noexcept {
  return impl_->pending_error;
}

FeedResult StreamDecoder::feed(std::span<const std::uint8_t> chunk,
                               DecoderCallback callback, void* user) {
  FeedResult result;
  if (impl_->pending_error != Error::Ok) {
    result.error = impl_->pending_error;
    result.error_offset = impl_->total_consumed;
    return result;
  }

  try {
    if (!chunk.empty()) {
      impl_->compact();
      impl_->buffer.insert(impl_->buffer.end(), chunk.begin(), chunk.end());
    }
  } catch (const std::bad_alloc&) {
    impl_->pending_error = Error::OutOfMemory;
    result.error = Error::OutOfMemory;
    result.error_offset = impl_->total_consumed;
    return result;
  }

  auto fail = [&](Error error, std::size_t packet_start) {
    impl_->pending_error = error;
    result.error = error;
    result.error_offset = packet_start;
    result.packets = impl_->packets;
    result.bytes_consumed = impl_->total_consumed;
  };

  while (true) {
    const std::size_t available = impl_->buffer.size() - impl_->start;
    if (available < kHeaderSize) {
      break;  // wait for more stream octets
    }

    const std::size_t packet_start = impl_->total_consumed;
    const std::uint8_t* header_ptr = impl_->buffer.data() + impl_->start;

    Header header;
    header.version = header_ptr[0];
    const std::uint8_t type_octet = header_ptr[1];
    header.seq_no = header_ptr[2];
    header.flags = header_ptr[3];
    header.session_id = detail::load_be32(header_ptr + 4);
    header.length = detail::load_be32(header_ptr + 8);

    if (header.version != kProtocolVersion) {
      fail(Error::BadVersion, packet_start);
      return result;
    }
    if (type_octet < 1 || type_octet > 3) {
      fail(Error::BadPacketType, packet_start);
      return result;
    }
    header.type = static_cast<PacketType>(type_octet);
    if (header.seq_no == 0 || header.seq_no > kMaxSequenceNumber) {
      fail(Error::SequenceOutOfRange, packet_start);
      return result;
    }

    if (header.length > impl_->config.max_body) {
      fail(Error::BodyTooLarge, packet_start);
      return result;
    }

    if (available < kHeaderSize + header.length) {
      break;  // partial body; consume nothing and wait for more data
    }

    // The complete frame has arrived; only now mutate session state so a
    // header seen across several stream fragments is validated exactly once.
    if (impl_->config.enforce_sessions) {
      const Error session_error = impl_->sessions.check(
          header, impl_->config.role, impl_->config.check_parity,
          impl_->config.check_reserved_flags);
      if (session_error != Error::Ok) {
        fail(session_error, packet_start);
        return result;
      }
    } else {
      if (impl_->config.check_parity) {
        const bool odd = (header.seq_no & 1u) != 0;
        if (odd != (impl_->config.role == Role::Client)) {
          fail(Error::SequenceParity, packet_start);
          return result;
        }
      }
      if (impl_->config.check_reserved_flags &&
          (header.flags & ~kFlagDefinedMask) != 0) {
        fail(Error::ReservedFlags, packet_start);
        return result;
      }
    }

    const std::size_t body_offset = impl_->start + kHeaderSize;
    const bool encrypted = (header.flags & kFlagUnencrypted) == 0;
    bool parse_plaintext = !encrypted;

    if (encrypted) {
      if (!impl_->config.deobfuscate) {
        parse_plaintext = false;  // expose raw ciphertext only
      } else if (impl_->config.shared_secret.empty()) {
        fail(Error::NoSharedSecret, packet_start);
        return result;
      } else {
        detail::apply_pseudo_random_pad(
            std::span<std::uint8_t>(impl_->buffer.data() + body_offset,
                                    header.length),
            header.session_id, header.version, header.seq_no,
            impl_->config.shared_secret);
        parse_plaintext = true;
      }
    }

    impl_->view = PacketView{};
    impl_->view.header = header;
    impl_->view.encrypted = encrypted;
    impl_->view.raw_body =
        std::span<const std::uint8_t>(impl_->buffer.data() + body_offset,
                                      header.length);

    if (parse_plaintext) {
      const Error parse_error = detail::parse_body(
          header.type, header.seq_no, impl_->view.raw_body,
          impl_->config.check_enums, impl_->parsed);
      if (parse_error != Error::Ok) {
        fail(parse_error, packet_start);
        return result;
      }
      impl_->map_view(impl_->parsed.kind);
    } else {
      impl_->view.kind = BodyKind::Unknown;
    }

    callback(user, impl_->view);

    impl_->start += kHeaderSize + header.length;
    impl_->total_consumed += kHeaderSize + header.length;
    ++impl_->packets;
  }

  result.packets = impl_->packets;
  result.bytes_consumed = impl_->total_consumed;
  return result;
}

FeedResult StreamDecoder::feed(
    std::span<const std::uint8_t> chunk,
    const std::function<void(const PacketView&)>& callback) {
  return feed(chunk,
              [](void* user, const PacketView& packet) {
                (*static_cast<
                     const std::function<void(const PacketView&)>*>(user))(
                    packet);
              },
              const_cast<void*>(static_cast<const void*>(&callback)));
}

// ---------------------------------------------------------------------------
// SessionTable
// ---------------------------------------------------------------------------

struct SessionTable::Impl {
  explicit Impl(Config cfg)
      : config(std::move(cfg)), tracker(cfg.max_sessions) {}
  Config config;
  detail::SessionTracker tracker;
};

SessionTable::SessionTable(Config config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}
SessionTable::~SessionTable() = default;
SessionTable::SessionTable(SessionTable&&) noexcept = default;
SessionTable& SessionTable::operator=(SessionTable&&) noexcept = default;

Error SessionTable::validate(const Header& header, Role role) {
  if (header.version != kProtocolVersion) {
    return Error::BadVersion;
  }
  const std::uint8_t type = static_cast<std::uint8_t>(header.type);
  if (type < 1 || type > 3) {
    return Error::BadPacketType;
  }
  if (header.seq_no == 0 || header.seq_no > kMaxSequenceNumber) {
    return Error::SequenceOutOfRange;
  }
  return impl_->tracker.check(header, role, impl_->config.check_parity,
                              impl_->config.check_reserved_flags);
}

void SessionTable::forget(std::uint32_t session_id) {
  impl_->tracker.forget(session_id);
}

void SessionTable::clear() noexcept {
  impl_->tracker.clear();
}

std::size_t SessionTable::size() const noexcept {
  return impl_->tracker.size();
}

// ---------------------------------------------------------------------------
// Error text
// ---------------------------------------------------------------------------

std::string_view to_string(Error error) noexcept {
  switch (error) {
    case Error::Ok:
      return "ok";
    case Error::TruncatedHeader:
      return "truncated header";
    case Error::BadVersion:
      return "unsupported protocol version";
    case Error::BadPacketType:
      return "invalid packet type";
    case Error::ReservedFlags:
      return "undefined flag bits set";
    case Error::SequenceOutOfRange:
      return "sequence number out of range";
    case Error::SequenceParity:
      return "sequence number parity violation";
    case Error::SequenceRegression:
      return "unexpected sequence number";
    case Error::SessionRestart:
      return "session id restart at seq 1";
    case Error::VersionChanged:
      return "version changed within session";
    case Error::UnencryptedChanged:
      return "encryption flag changed within session";
    case Error::SingleConnectInvalid:
      return "single-connect flag outside first packet";
    case Error::BodyTooLarge:
      return "body larger than configured limit";
    case Error::TruncatedBody:
      return "truncated body";
    case Error::LengthMismatch:
      return "variable-length fields do not close over body";
    case Error::BadEnum:
      return "undefined enumeration value";
    case Error::NoSharedSecret:
      return "encrypted packet without shared secret";
    case Error::OutOfMemory:
      return "out of memory";
  }
  return "unknown error";
}

}  // namespace tacacspp
