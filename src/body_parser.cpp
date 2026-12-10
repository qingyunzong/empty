// SPDX-License-Identifier: MIT

#include "body_parser.h"

#include <cstring>

namespace tacacspp::detail {

namespace {

bool read_u8(std::span<const std::uint8_t> body, std::size_t& offset,
             std::uint8_t& value) noexcept {
  if (offset >= body.size()) {
    return false;
  }
  value = body[offset++];
  return true;
}

bool read_u16(std::span<const std::uint8_t> body, std::size_t& offset,
              std::uint16_t& value) noexcept {
  if (offset + 2 > body.size()) {
    return false;
  }
  value = static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(body[offset]) << 8) |
      static_cast<std::uint16_t>(body[offset + 1]));
  offset += 2;
  return true;
}

// Consume a u16 length prefix followed by exactly that many octets.
bool read_field(std::span<const std::uint8_t> body, std::size_t& offset,
                Field& field) noexcept {
  std::uint16_t length = 0;
  if (!read_u16(body, offset, length)) {
    return false;
  }
  if (static_cast<std::size_t>(offset) + length > body.size()) {
    return false;
  }
  field.length = length;
  field.data = body.subspan(offset, length);
  offset += length;
  return true;
}

bool parse_auth_request(std::span<const std::uint8_t> body,
                        ParseResult& result) noexcept {
  std::size_t offset = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    if (!read_u8(body, offset, result.fixed[i])) {
      return false;
    }
  }
  // action, priv_lvl, authen_type, authen_service
  if (!read_field(body, offset, result.variable[0]) ||   // user
      !read_field(body, offset, result.variable[1]) ||   // port
      !read_field(body, offset, result.variable[2]) ||   // rem_addr
      !read_field(body, offset, result.variable[3])) {   // data
    return false;
  }
  return offset == body.size();
}

bool parse_auth_reply(std::span<const std::uint8_t> body,
                      ParseResult& result) noexcept {
  std::size_t offset = 0;
  if (!read_u8(body, offset, result.fixed[0]) ||  // status
      !read_u8(body, offset, result.fixed[1])) {  // flags
    return false;
  }
  if (!read_field(body, offset, result.variable[0]) ||   // server_msg
      !read_field(body, offset, result.variable[3])) {   // data
    return false;
  }
  return offset == body.size();
}

bool parse_auth_continue(std::span<const std::uint8_t> body,
                         ParseResult& result) noexcept {
  std::size_t offset = 0;
  if (!read_u8(body, offset, result.fixed[0])) {  // flags
    return false;
  }
  if (!read_field(body, offset, result.variable[4]) ||   // user_msg
      !read_field(body, offset, result.variable[3])) {   // data
    return false;
  }
  return offset == body.size();
}

bool parse_authorization_request(std::span<const std::uint8_t> body,
                                 ParseResult& result) noexcept {
  std::size_t offset = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    if (!read_u8(body, offset, result.fixed[i])) {
      return false;
    }
  }
  if (!read_field(body, offset, result.variable[0]) ||   // user
      !read_field(body, offset, result.variable[1]) ||   // port
      !read_field(body, offset, result.variable[2])) {   // rem_addr
    return false;
  }
  std::uint8_t arg_count = 0;
  if (!read_u8(body, offset, arg_count)) {
    return false;
  }
  result.fixed[4] = arg_count;
  result.args.clear();
  result.args.reserve(arg_count);
  for (std::uint8_t i = 0; i < arg_count; ++i) {
    Field arg;
    if (!read_field(body, offset, arg)) {
      return false;
    }
    result.args.push_back(arg);
  }
  return offset == body.size();
}

bool parse_authorization_reply(std::span<const std::uint8_t> body,
                               ParseResult& result) noexcept {
  std::size_t offset = 0;
  if (!read_u8(body, offset, result.fixed[0])) {  // status
    return false;
  }
  if (!read_field(body, offset, result.variable[0]) ||   // server_msg
      !read_field(body, offset, result.variable[3])) {   // data
    return false;
  }
  std::uint8_t arg_count = 0;
  if (!read_u8(body, offset, arg_count)) {
    return false;
  }
  result.fixed[4] = arg_count;
  result.args.clear();
  result.args.reserve(arg_count);
  for (std::uint8_t i = 0; i < arg_count; ++i) {
    Field arg;
    if (!read_field(body, offset, arg)) {
      return false;
    }
    result.args.push_back(arg);
  }
  return offset == body.size();
}

bool parse_accounting_request(std::span<const std::uint8_t> body,
                              ParseResult& result) noexcept {
  std::size_t offset = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    if (!read_u8(body, offset, result.fixed[i])) {
      return false;
    }
  }
  // fixed: flags, authen_method, priv_lvl, authen_type, authen_service
  if (!read_u8(body, offset, result.fixed[4])) {  // authen_service
    return false;
  }
  if (!read_field(body, offset, result.variable[0]) ||   // user
      !read_field(body, offset, result.variable[1]) ||   // port
      !read_field(body, offset, result.variable[2])) {   // rem_addr
    return false;
  }
  std::uint8_t arg_count = 0;
  if (!read_u8(body, offset, arg_count)) {
    return false;
  }
  result.args.clear();
  result.args.reserve(arg_count);
  for (std::uint8_t i = 0; i < arg_count; ++i) {
    Field arg;
    if (!read_field(body, offset, arg)) {
      return false;
    }
    result.args.push_back(arg);
  }
  return offset == body.size();
}

bool parse_accounting_reply(std::span<const std::uint8_t> body,
                            ParseResult& result) noexcept {
  std::size_t offset = 0;
  if (!read_u8(body, offset, result.fixed[0])) {  // status
    return false;
  }
  if (!read_field(body, offset, result.variable[0]) ||   // server_msg
      !read_field(body, offset, result.variable[3])) {   // data
    return false;
  }
  return offset == body.size();
}

}  // namespace

Error parse_body(PacketType type, std::uint8_t seq_no,
                 std::span<const std::uint8_t> body, bool check_enums,
                 ParseResult& result) noexcept {
  result = ParseResult{};
  result.args.reserve(0);
  const bool request = (seq_no & 1u) != 0;
  bool ok = false;

  switch (type) {
    case PacketType::Authentication:
      if (request) {
        // seq 1 = authentication request, seq 3,5,... = continue.
        result.kind = seq_no == 1 ? BodyKind::AuthenticationRequest
                                  : BodyKind::AuthenticationContinue;
        ok = seq_no == 1 ? parse_auth_request(body, result)
                         : parse_auth_continue(body, result);
      } else {
        result.kind = BodyKind::AuthenticationReply;
        ok = parse_auth_reply(body, result);
      }
      break;
    case PacketType::Authorization:
      if (request) {
        result.kind = BodyKind::AuthorizationRequest;
        ok = parse_authorization_request(body, result);
      } else {
        result.kind = BodyKind::AuthorizationReply;
        ok = parse_authorization_reply(body, result);
      }
      break;
    case PacketType::Accounting:
      if (request) {
        result.kind = BodyKind::AccountingRequest;
        ok = parse_accounting_request(body, result);
      } else {
        result.kind = BodyKind::AccountingReply;
        ok = parse_accounting_reply(body, result);
      }
      break;
  }

  if (!ok) {
    return Error::LengthMismatch;
  }
  if (check_enums) {
    return validate_enums(result.kind,
                          std::span<const std::uint8_t>(result.fixed));
  }
  return Error::Ok;
}

Error validate_enums(BodyKind kind,
                     std::span<const std::uint8_t> fixed) noexcept {
  auto in = [](std::uint8_t value,
               std::initializer_list<std::uint8_t> values) noexcept {
    for (std::uint8_t allowed : values) {
      if (value == allowed) {
        return true;
      }
    }
    return false;
  };

  switch (kind) {
    case BodyKind::AuthenticationRequest: {
      // action 1..4, authen_type 1..6, authen_service 1..9
      if (fixed[0] < 1 || fixed[0] > 4) {
        return Error::BadEnum;
      }
      if (fixed[2] < 1 || fixed[2] > 6) {
        return Error::BadEnum;
      }
      if (fixed[3] < 1 || fixed[3] > 9) {
        return Error::BadEnum;
      }
      return Error::Ok;
    }
    case BodyKind::AuthenticationReply:
      // status values are not contiguous (FOLLOW = 0x21); flags is 0|NOECHO.
      if (!in(fixed[0], {1, 2, 3, 4, 5, 6, 33})) {
        return Error::BadEnum;
      }
      if (fixed[1] > 1) {
        return Error::BadEnum;
      }
      return Error::Ok;
    case BodyKind::AuthenticationContinue:
      // continue flags: 0 or TAC_PLUS_CONTINUE_FLAG_ABORT (0x01).
      if (fixed[0] > 1) {
        return Error::BadEnum;
      }
      return Error::Ok;
    case BodyKind::AuthorizationRequest:
      // authen_method 0..16, authen_type 0..6, authen_service 0..9
      if (fixed[0] > 16 || fixed[2] > 6 || fixed[3] > 9) {
        return Error::BadEnum;
      }
      return Error::Ok;
    case BodyKind::AuthorizationReply:
      if (!in(fixed[0], {1, 2, 16, 17, 33})) {
        return Error::BadEnum;
      }
      return Error::Ok;
    case BodyKind::AccountingRequest:
      // accounting flags: START=1, STOP=2, WATCHDOG=4, WATCHDOG_UPDATE=8.
      if (!in(fixed[0], {1, 2, 4, 8}) || fixed[1] > 16 ||
          fixed[3] > 6 || fixed[4] > 9) {
        return Error::BadEnum;
      }
      return Error::Ok;
    case BodyKind::AccountingReply:
      if (!in(fixed[0], {1, 2, 33})) {
        return Error::BadEnum;
      }
      return Error::Ok;
    case BodyKind::Unknown:
      break;
  }
  return Error::Ok;
}

}  // namespace tacacspp::detail
