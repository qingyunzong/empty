// SPDX-License-Identifier: MIT

#include "tacacspp/tacacspp.h"

#include <stdexcept>

#include "crypto.h"
#include "endian.h"

namespace tacacspp {

namespace {

using detail::store_be16;
using detail::store_be32;

void append_u8(std::vector<std::uint8_t>& out, std::uint8_t value) {
  out.push_back(value);
}

void append_field(std::vector<std::uint8_t>& out,
                  std::span<const std::uint8_t> value) {
  if (value.size() > 0xffff) {
    throw std::invalid_argument("tacacspp: field exceeds 65535 octets");
  }
  std::uint8_t prefix[2];
  store_be16(prefix, static_cast<std::uint16_t>(value.size()));
  out.insert(out.end(), prefix, prefix + 2);
  out.insert(out.end(), value.begin(), value.end());
}

void append_args(std::vector<std::uint8_t>& out,
                 const std::vector<std::span<const std::uint8_t>>& args) {
  if (args.size() > 0xff) {
    throw std::invalid_argument("tacacspp: too many arguments");
  }
  for (const auto& arg : args) {
    append_field(out, arg);
  }
}

void validate_header(const Header& header) {
  if (header.version != kProtocolVersion) {
    throw std::invalid_argument("tacacspp: unsupported version");
  }
  const std::uint8_t type = static_cast<std::uint8_t>(header.type);
  if (type < 1 || type > 3) {
    throw std::invalid_argument("tacacspp: invalid packet type");
  }
  if (header.seq_no == 0 || header.seq_no > kMaxSequenceNumber) {
    throw std::invalid_argument("tacacspp: sequence number out of range");
  }
  if ((header.flags & ~kFlagDefinedMask) != 0) {
    throw std::invalid_argument("tacacspp: undefined flag bits set");
  }
}

}  // namespace

Header make_header(PacketType type, std::uint32_t session_id,
                   std::uint8_t seq_no, std::uint8_t flags) noexcept {
  Header header;
  header.version = kProtocolVersion;
  header.type = type;
  header.seq_no = seq_no;
  header.flags = flags;
  header.session_id = session_id;
  header.length = 0;
  return header;
}

std::vector<std::uint8_t> encode_packet(
    Header header, std::span<const std::uint8_t> body,
    std::string_view shared_secret) {
  validate_header(header);
  if (body.size() > 0xffffffffu) {
    throw std::invalid_argument("tacacspp: body too large");
  }

  const bool encrypted = (header.flags & kFlagUnencrypted) == 0;
  if (encrypted && shared_secret.empty()) {
    throw std::invalid_argument(
        "tacacspp: encrypted packet requires a shared secret");
  }

  std::vector<std::uint8_t> packet;
  packet.reserve(kHeaderSize + body.size());
  packet.push_back(header.version);
  packet.push_back(static_cast<std::uint8_t>(header.type));
  packet.push_back(header.seq_no);
  packet.push_back(header.flags);
  std::uint8_t id_octets[4];
  store_be32(id_octets, header.session_id);
  packet.insert(packet.end(), id_octets, id_octets + 4);
  std::uint8_t length_octets[4];
  store_be32(length_octets, static_cast<std::uint32_t>(body.size()));
  packet.insert(packet.end(), length_octets, length_octets + 4);
  packet.insert(packet.end(), body.begin(), body.end());

  if (encrypted) {
    detail::apply_pseudo_random_pad(
        std::span<std::uint8_t>(packet).subspan(kHeaderSize),
        header.session_id, header.version, header.seq_no, shared_secret);
  }
  return packet;
}

std::vector<std::uint8_t> encode_auth_request(
    Header header, const AuthRequestBody& body,
    std::string_view shared_secret) {
  std::vector<std::uint8_t> raw;
  append_u8(raw, body.action);
  append_u8(raw, body.priv_lvl);
  append_u8(raw, body.authen_type);
  append_u8(raw, body.authen_service);
  append_field(raw, body.user);
  append_field(raw, body.port);
  append_field(raw, body.rem_addr);
  append_field(raw, body.data);
  return encode_packet(header, raw, shared_secret);
}

std::vector<std::uint8_t> encode_auth_reply(
    Header header, const AuthReplyBody& body,
    std::string_view shared_secret) {
  std::vector<std::uint8_t> raw;
  append_u8(raw, body.status);
  append_u8(raw, body.flags);
  append_field(raw, body.server_msg);
  append_field(raw, body.data);
  return encode_packet(header, raw, shared_secret);
}

std::vector<std::uint8_t> encode_auth_continue(
    Header header, const AuthContinueBody& body,
    std::string_view shared_secret) {
  std::vector<std::uint8_t> raw;
  append_u8(raw, body.flags);
  append_field(raw, body.user_msg);
  append_field(raw, body.data);
  return encode_packet(header, raw, shared_secret);
}

std::vector<std::uint8_t> encode_authorization_request(
    Header header, const AuthorizationRequestBody& body,
    std::string_view shared_secret) {
  std::vector<std::uint8_t> raw;
  append_u8(raw, body.authen_method);
  append_u8(raw, body.priv_lvl);
  append_u8(raw, body.authen_type);
  append_u8(raw, body.authen_service);
  append_field(raw, body.user);
  append_field(raw, body.port);
  append_field(raw, body.rem_addr);
  append_u8(raw, static_cast<std::uint8_t>(body.args.size()));
  append_args(raw, body.args);
  return encode_packet(header, raw, shared_secret);
}

std::vector<std::uint8_t> encode_authorization_reply(
    Header header, const AuthorizationReplyBody& body,
    std::string_view shared_secret) {
  std::vector<std::uint8_t> raw;
  append_u8(raw, body.status);
  append_field(raw, body.server_msg);
  append_field(raw, body.data);
  append_u8(raw, static_cast<std::uint8_t>(body.args.size()));
  append_args(raw, body.args);
  return encode_packet(header, raw, shared_secret);
}

std::vector<std::uint8_t> encode_accounting_request(
    Header header, const AccountingRequestBody& body,
    std::string_view shared_secret) {
  std::vector<std::uint8_t> raw;
  append_u8(raw, body.flags);
  append_u8(raw, body.authen_method);
  append_u8(raw, body.priv_lvl);
  append_u8(raw, body.authen_type);
  append_u8(raw, body.authen_service);
  append_field(raw, body.user);
  append_field(raw, body.port);
  append_field(raw, body.rem_addr);
  append_u8(raw, static_cast<std::uint8_t>(body.args.size()));
  append_args(raw, body.args);
  return encode_packet(header, raw, shared_secret);
}

std::vector<std::uint8_t> encode_accounting_reply(
    Header header, const AccountingReplyBody& body,
    std::string_view shared_secret) {
  std::vector<std::uint8_t> raw;
  append_u8(raw, body.status);
  append_field(raw, body.server_msg);
  append_field(raw, body.data);
  return encode_packet(header, raw, shared_secret);
}

}  // namespace tacacspp
