// SPDX-License-Identifier: MIT

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tacacspp/tacacspp.h"
#include "md5.h"

using namespace tacacspp;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                \
  do {                                                             \
    ++g_checks;                                                    \
    if (!(cond)) {                                                 \
      ++g_failures;                                                \
      std::printf("CHECK failed %s:%d: %s\n", __FILE__, __LINE__,  \
                  #cond);                                          \
    }                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                             \
  do {                                                             \
    ++g_checks;                                                    \
    auto va_ = (a);                                                \
    auto vb_ = (b);                                                \
    if (!(va_ == vb_)) {                                           \
      ++g_failures;                                                \
      std::printf("CHECK_EQ failed %s:%d: %s vs %s\n", __FILE__,   \
                  __LINE__, #a, #b);                               \
    }                                                              \
  } while (0)

std::vector<std::uint8_t> bytes(std::string_view s) {
  return std::vector<std::uint8_t>(s.begin(), s.end());
}

std::string hex(const std::vector<std::uint8_t>& v) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string out;
  out.reserve(v.size() * 2);
  for (auto b : v) {
    out.push_back(digits[b >> 4]);
    out.push_back(digits[b & 0xf]);
  }
  return out;
}

template <std::size_t N>
std::string hex(const std::array<std::uint8_t, N>& v) {
  return hex(std::vector<std::uint8_t>(v.begin(), v.end()));
}

std::span<const std::uint8_t> sv(std::string_view s) {
  return std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

Config test_config(const std::string& secret = "s3cr3t") {
  Config cfg;
  cfg.role = Role::Client;
  cfg.shared_secret = secret;
  return cfg;
}

// Runs `inspect` inside the decoder callback for every decoded packet, so the
// PacketView spans (which reference decoder-owned storage) stay valid.
template <class F>
void decode_each(const std::vector<std::uint8_t>& stream, const Config& cfg,
                 F&& inspect) {
  StreamDecoder decoder(cfg);
  auto result = decoder.feed(std::span<const std::uint8_t>(stream),
                             std::forward<F>(inspect));
  CHECK_EQ(result.error, Error::Ok);
}

void test_md5_vectors() {
  using detail::Md5;
  auto digest_hex = [](std::string_view input) {
    Md5 md5;
    auto data = bytes(input);
    md5.update(std::span<const std::uint8_t>(data));
    return hex(md5.finish());
  };

  CHECK_EQ(digest_hex(""),
           std::string("d41d8cd98f00b204e9800998ecf8427e"));
  CHECK_EQ(digest_hex("abc"),
           std::string("900150983cd24fb0d6963f7d28e17f72"));
  CHECK_EQ(digest_hex("The quick brown fox jumps over the lazy dog"),
           std::string("9e107d9d372bb6826bd81d3542a419d6"));

  constexpr std::size_t kStreamedLen = 62 * 16;  // exact chunk multiple
  const std::string long_input(kStreamedLen, 'a');
  Md5 streamed;
  auto chunk = bytes("aaaaaaaaaaaaaaaa");
  for (std::size_t i = 0; i < kStreamedLen / 16; ++i) {
    streamed.update(std::span<const std::uint8_t>(chunk));
  }
  Md5 one_shot;
  one_shot.update(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(long_input.data()),
      long_input.size()));
  CHECK_EQ(hex(streamed.finish()), hex(one_shot.finish()));
}

void test_encode_decode_round_trips() {
  constexpr std::uint32_t session = 0x01020304;
  auto as_string = [](std::span<const std::uint8_t> f) {
    return std::string(f.begin(), f.end());
  };

  {
    AuthRequestBody body;
    body.action = 1;
    body.priv_lvl = 15;
    body.authen_type = 1;
    body.authen_service = 5;
    body.user = sv("alice");
    body.port = sv("ttyS0");
    body.rem_addr = sv("10.0.0.9");
    body.data = std::span<const std::uint8_t>();
    auto packet = encode_auth_request(
        make_header(PacketType::Authentication, session, 1), body, "s3cr3t");
    CHECK(packet[12] != 1 || packet[13] != 15);
    decode_each(packet, test_config(), [&](const PacketView& p) {
      CHECK_EQ(p.kind, BodyKind::AuthenticationRequest);
      CHECK_EQ(p.action, 1);
      CHECK_EQ(p.priv_lvl, 15);
      CHECK_EQ(p.user.length, std::uint16_t(5));
      CHECK(as_string(p.user.data) == "alice");
      CHECK(as_string(p.port.data) == "ttyS0");
      CHECK_EQ(p.data.length, std::uint16_t(0));
      CHECK(p.encrypted);
    });
  }

  {
    AuthReplyBody body;
    body.status = 1;
    body.flags = 0;
    body.server_msg = sv("ok");
    body.data = std::span<const std::uint8_t>();
    auto packet = encode_auth_reply(
        make_header(PacketType::Authentication, session, 2), body, "s3cr3t");
    Config cfg = test_config();
    cfg.role = Role::Server;
    decode_each(packet, cfg, [&](const PacketView& p) {
      CHECK_EQ(p.kind, BodyKind::AuthenticationReply);
      CHECK_EQ(p.status, 1);
      CHECK(as_string(p.server_msg.data) == "ok");
    });
  }

  {
    // A seq-3 client packet is an authentication continue; seed seq 1 first.
    AuthRequestBody start;
    start.action = 1;
    start.priv_lvl = 1;
    start.authen_type = 1;
    start.authen_service = 1;
    start.user = sv("u");
    start.port = sv("p");
    start.rem_addr = sv("r");
    start.data = std::span<const std::uint8_t>();
    auto first = encode_auth_request(
        make_header(PacketType::Authentication, session, 1), start,
        "s3cr3t");
    AuthContinueBody body;
    body.flags = 1;
    body.user_msg = sv("token");
    body.data = std::span<const std::uint8_t>();
    auto second = encode_auth_continue(
        make_header(PacketType::Authentication, session, 3), body,
        "s3cr3t");
    std::vector<std::uint8_t> stream;
    stream.insert(stream.end(), first.begin(), first.end());
    stream.insert(stream.end(), second.begin(), second.end());
    decode_each(stream, test_config(), [&](const PacketView& p) {
      if (p.kind == BodyKind::AuthenticationContinue) {
        CHECK_EQ(p.msg_flags, 1);
        CHECK(as_string(p.user_msg.data) == "token");
      }
    });
  }

  {
    AuthorizationRequestBody body;
    body.authen_method = 5;
    body.priv_lvl = 1;
    body.authen_type = 1;
    body.authen_service = 1;
    body.user = sv("bob");
    body.port = sv("pts/0");
    body.rem_addr = sv("host");
    body.args = {sv("service=shell"), sv("cmd=sh")};
    auto packet = encode_authorization_request(
        make_header(PacketType::Authorization, session, 1), body, "s3cr3t");
    decode_each(packet, test_config(), [&](const PacketView& p) {
      CHECK_EQ(p.kind, BodyKind::AuthorizationRequest);
      CHECK_EQ(p.arg_count, std::uint8_t(2));
      CHECK_EQ(p.args.size(), std::size_t(2));
      CHECK(as_string(p.args[1].data) == "cmd=sh");
    });
  }

  {
    AuthorizationReplyBody body;
    body.status = 0x21;
    body.server_msg = sv("more");
    body.data = std::span<const std::uint8_t>();
    body.args = {sv("priv-lvl=15")};
    auto packet = encode_authorization_reply(
        make_header(PacketType::Authorization, session, 2), body, "s3cr3t");
    Config cfg = test_config();
    cfg.role = Role::Server;
    decode_each(packet, cfg, [&](const PacketView& p) {
      CHECK_EQ(p.status, 0x21);
      CHECK_EQ(p.args.size(), std::size_t(1));
    });
  }

  {
    AccountingRequestBody body;
    body.flags = 1;
    body.authen_method = 5;
    body.priv_lvl = 1;
    body.authen_type = 1;
    body.authen_service = 1;
    body.user = sv("carol");
    body.port = sv("ssh");
    body.rem_addr = sv("1.2.3.4");
    body.args = {sv("task_id=42")};
    auto packet = encode_accounting_request(
        make_header(PacketType::Accounting, session, 1), body, "s3cr3t");
    decode_each(packet, test_config(), [&](const PacketView& p) {
      CHECK_EQ(p.kind, BodyKind::AccountingRequest);
      CHECK_EQ(p.msg_flags, 1);
      CHECK_EQ(p.args.size(), std::size_t(1));
    });
  }

  {
    AccountingReplyBody body;
    body.status = 1;
    body.server_msg = std::span<const std::uint8_t>();
    body.data = std::span<const std::uint8_t>();
    auto packet = encode_accounting_reply(
        make_header(PacketType::Accounting, session, 2), body, "s3cr3t");
    Config cfg = test_config();
    cfg.role = Role::Server;
    decode_each(packet, cfg, [&](const PacketView& p) {
      CHECK_EQ(p.kind, BodyKind::AccountingReply);
      CHECK_EQ(p.server_msg.length, std::uint16_t(0));
    });
  }

  {
    AuthRequestBody body;
    body.action = 1;
    body.priv_lvl = 1;
    body.authen_type = 1;
    body.authen_service = 1;
    body.user = sv("dan");
    body.port = sv("p");
    body.rem_addr = sv("r");
    body.data = std::span<const std::uint8_t>();
    auto packet = encode_auth_request(
        make_header(PacketType::Authentication, 99, 1, kFlagUnencrypted),
        body, "");
    CHECK_EQ(packet[3], kFlagUnencrypted);
    CHECK(packet[12] == 1);
    decode_each(packet, test_config(), [&](const PacketView& p) {
      CHECK(!p.encrypted);
      CHECK(as_string(p.user.data) == "dan");
    });
  }
}

void test_streaming_equivalence() {
  std::vector<std::uint8_t> stream;
  for (std::uint32_t s = 1; s <= 4; ++s) {
    AuthRequestBody body;
    body.action = 1;
    body.priv_lvl = 1;
    body.authen_type = 1;
    body.authen_service = 1;
    body.user = sv("user");
    body.port = sv("p0");
    body.rem_addr = sv("r0");
    body.data = std::span<const std::uint8_t>();
    auto packet = encode_auth_request(
        make_header(PacketType::Authentication, s * 7, 1), body, "k");
    stream.insert(stream.end(), packet.begin(), packet.end());
  }

  auto summarize = [](const PacketView& p, std::string& out) {
    out += std::to_string(p.header.session_id);
    out += ":";
    out += std::to_string(p.header.seq_no);
    out += ":";
    out += std::to_string(p.user.length);
    out += ";";
  };

  std::string expected;
  decode_each(stream, test_config("k"),
              [&](const PacketView& p) { summarize(p, expected); });

  {
    StreamDecoder decoder(test_config("k"));
    std::string actual;
    FeedResult result{};
    for (auto octet : stream) {
      std::uint8_t b = octet;
      result = decoder.feed(
          std::span<const std::uint8_t>(&b, 1),
          [&](const PacketView& p) { summarize(p, actual); });
    }
    CHECK_EQ(result.error, Error::Ok);
    CHECK_EQ(actual, expected);
    CHECK_EQ(decoder.buffered_bytes(), std::size_t(0));
  }

  std::mt19937 rng(12345);
  for (int trial = 0; trial < 20; ++trial) {
    StreamDecoder decoder(test_config("k"));
    std::string actual;
    std::size_t offset = 0;
    while (offset < stream.size()) {
      const std::size_t take =
          1 + rng() % std::min<std::size_t>(33, stream.size() - offset);
      auto result = decoder.feed(
          std::span<const std::uint8_t>(stream.data() + offset, take),
          [&](const PacketView& p) { summarize(p, actual); });
      CHECK_EQ(result.error, Error::Ok);
      offset += take;
    }
    CHECK_EQ(actual, expected);
  }
}

std::vector<std::uint8_t> valid_auth_request(
    std::uint32_t session_id = 0x11223344, std::uint8_t seq = 1,
    std::uint8_t extra_flags = 0) {
  if (seq != 1) {
    // Odd sequence numbers beyond 1 carry authentication continue bodies.
    AuthContinueBody body;
    body.flags = 0;
    body.user_msg = sv("u");
    body.data = std::span<const std::uint8_t>();
    return encode_auth_continue(
        make_header(PacketType::Authentication, session_id, seq, extra_flags),
        body, "sec");
  }
  AuthRequestBody body;
  body.action = 1;
  body.priv_lvl = 1;
  body.authen_type = 1;
  body.authen_service = 1;
  body.user = sv("u");
  body.port = sv("p");
  body.rem_addr = sv("r");
  body.data = std::span<const std::uint8_t>();
  return encode_auth_request(
      make_header(PacketType::Authentication, session_id, seq, extra_flags),
      body, "sec");
}

Error decode_first_error(const std::vector<std::uint8_t>& stream,
                         const Config& cfg) {
  StreamDecoder decoder(cfg);
  return decoder
      .feed(std::span<const std::uint8_t>(stream),
            [](const PacketView&) {})
      .error;
}

void test_malformed_headers() {
  const Config cfg = test_config("sec");

  auto packet = valid_auth_request();
  packet[0] = 13;
  CHECK_EQ(decode_first_error(packet, cfg), Error::BadVersion);

  packet = valid_auth_request();
  packet[1] = 9;
  CHECK_EQ(decode_first_error(packet, cfg), Error::BadPacketType);

  packet = valid_auth_request();
  packet[2] = 0;
  CHECK_EQ(decode_first_error(packet, cfg), Error::SequenceOutOfRange);

  packet = valid_auth_request();
  packet[2] = 255;
  CHECK_EQ(decode_first_error(packet, cfg), Error::SequenceOutOfRange);

  packet = valid_auth_request();
  packet[3] = 0x80;
  CHECK_EQ(decode_first_error(packet, cfg), Error::ReservedFlags);

  packet = valid_auth_request(0x11223344, 2);
  CHECK_EQ(decode_first_error(packet, cfg), Error::SequenceParity);

  packet = valid_auth_request();
  packet.resize(20);
  packet[8] = 0;
  packet[9] = 0;
  packet[10] = 1;
  packet[11] = 0;
  StreamDecoder decoder(cfg);
  auto result = decoder.feed(std::span<const std::uint8_t>(packet),
                             [](const PacketView&) {});
  CHECK_EQ(result.error, Error::Ok);
  CHECK_EQ(decoder.buffered_bytes(), packet.size());

  Config small = cfg;
  small.max_body = 8;
  CHECK_EQ(decode_first_error(valid_auth_request(), small),
           Error::BodyTooLarge);

  Config no_secret = cfg;
  no_secret.shared_secret.clear();
  CHECK_EQ(decode_first_error(valid_auth_request(), no_secret),
           Error::NoSharedSecret);
}

void test_session_state_machine() {
  const Config cfg = test_config("sec");
  constexpr std::uint32_t sid = 0x55667788;

  {
    StreamDecoder decoder(cfg);
    for (std::uint8_t seq : {1, 3, 5}) {
      auto packet = valid_auth_request(sid, seq);
      auto result = decoder.feed(std::span<const std::uint8_t>(packet),
                                 [](const PacketView&) {});
      CHECK_EQ(result.error, Error::Ok);
    }
  }

  {
    StreamDecoder decoder(cfg);
    auto first = valid_auth_request(sid, 1);
    CHECK_EQ(decoder.feed(std::span<const std::uint8_t>(first),
                          [](const PacketView&) {})
                 .error,
             Error::Ok);
    auto skipped = valid_auth_request(sid, 5);
    CHECK_EQ(decoder.feed(std::span<const std::uint8_t>(skipped),
                          [](const PacketView&) {})
                 .error,
             Error::SequenceRegression);
  }

  {
    StreamDecoder decoder(cfg);
    auto first = valid_auth_request(sid, 1);
    decoder.feed(std::span<const std::uint8_t>(first),
                 [](const PacketView&) {});
    CHECK_EQ(decoder.feed(std::span<const std::uint8_t>(first),
                          [](const PacketView&) {})
                 .error,
             Error::SessionRestart);
  }

  {
    StreamDecoder decoder(cfg);
    auto first = valid_auth_request(sid, 1);
    decoder.feed(std::span<const std::uint8_t>(first),
                 [](const PacketView&) {});
    auto plain = valid_auth_request(sid, 3, kFlagUnencrypted);
    CHECK_EQ(decoder.feed(std::span<const std::uint8_t>(plain),
                          [](const PacketView&) {})
                 .error,
             Error::UnencryptedChanged);
  }

  {
    StreamDecoder decoder(cfg);
    auto first = valid_auth_request(sid, 1, kFlagSingleConnect);
    CHECK_EQ(decoder.feed(std::span<const std::uint8_t>(first),
                          [](const PacketView&) {})
                 .error,
             Error::Ok);
    auto second = valid_auth_request(sid, 3, kFlagSingleConnect);
    CHECK_EQ(decoder.feed(std::span<const std::uint8_t>(second),
                          [](const PacketView&) {})
                 .error,
             Error::SingleConnectInvalid);
  }

  {
    StreamDecoder decoder(cfg);
    auto a1 = valid_auth_request(1001, 1);
    auto b1 = valid_auth_request(2002, 1);
    auto a3 = valid_auth_request(1001, 3);
    auto b3 = valid_auth_request(2002, 3);
    for (const auto* p : {&a1, &b1, &a3, &b3}) {
      CHECK_EQ(decoder.feed(std::span<const std::uint8_t>(*p),
                            [](const PacketView&) {})
                   .error,
               Error::Ok);
    }
  }

  {
    SessionTable table(cfg);
    Header h = make_header(PacketType::Authentication, 7, 2);
    CHECK_EQ(table.validate(h, Role::Server), Error::Ok);
    h.seq_no = 3;
    CHECK_EQ(table.validate(h, Role::Server), Error::SequenceParity);
  }
}

void test_length_closure_and_enums() {
  const Config cfg = test_config("sec");

  {
    auto packet = valid_auth_request();
    packet[8] = 0;
    packet[9] = 0;
    packet[10] = 0;
    packet[11] = 13;
    packet.push_back(0);
    CHECK_EQ(decode_first_error(packet, cfg), Error::LengthMismatch);
  }

  {
    AuthRequestBody body;
    body.action = 9;
    body.priv_lvl = 1;
    body.authen_type = 1;
    body.authen_service = 1;
    body.user = sv("u");
    body.port = sv("p");
    body.rem_addr = sv("r");
    body.data = std::span<const std::uint8_t>();
    auto bad = encode_auth_request(
        make_header(PacketType::Authentication, 42, 1, kFlagUnencrypted),
        body, "");
    CHECK_EQ(decode_first_error(bad, cfg), Error::BadEnum);

    Config lenient = cfg;
    lenient.check_enums = false;
    CHECK_EQ(decode_first_error(bad, lenient), Error::Ok);
  }

  {
    AccountingRequestBody body;
    body.flags = 3;
    body.authen_method = 1;
    body.priv_lvl = 1;
    body.authen_type = 1;
    body.authen_service = 1;
    body.user = sv("u");
    body.port = sv("p");
    body.rem_addr = sv("r");
    body.args = {};
    auto bad = encode_accounting_request(
        make_header(PacketType::Accounting, 43, 1, kFlagUnencrypted),
        body, "");
    CHECK_EQ(decode_first_error(bad, cfg), Error::BadEnum);
  }

  {
    AuthorizationRequestBody body;
    body.authen_method = 1;
    body.priv_lvl = 1;
    body.authen_type = 1;
    body.authen_service = 1;
    body.user = sv("u");
    body.port = sv("p");
    body.rem_addr = sv("r");
    body.args = {};
    auto raw = encode_authorization_request(
        make_header(PacketType::Authorization, 44, 1, kFlagUnencrypted),
        body, "");
    raw[16] = 5;  // arg_cnt octet
    CHECK_EQ(decode_first_error(raw, cfg), Error::LengthMismatch);
  }
}

void test_concurrent_decoders() {
  constexpr int kThreads = 8;
  constexpr int kPerThread = 500;
  std::vector<std::thread> workers;
  std::atomic<int> failures{0};

  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([t, &failures] {
      StreamDecoder decoder(test_config("sec"));
      std::size_t seen = 0;
      for (int i = 0; i < kPerThread; ++i) {
        const std::uint32_t sid =
            static_cast<std::uint32_t>(t * 10000 + i + 1);
        auto packet = valid_auth_request(sid, 1);
        auto result = decoder.feed(
            std::span<const std::uint8_t>(packet),
            [&](const PacketView& p) {
              if (p.header.session_id != sid ||
                  p.kind != BodyKind::AuthenticationRequest) {
                ++failures;
              }
              ++seen;
            });
        if (result.error != Error::Ok) {
          ++failures;
        }
      }
      if (seen != static_cast<std::size_t>(kPerThread)) {
        ++failures;
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  CHECK_EQ(failures.load(), 0);
}

void test_empty_and_partial() {
  StreamDecoder decoder(test_config("sec"));
  auto empty = decoder.feed(std::span<const std::uint8_t>(),
                            [](const PacketView&) {});
  CHECK_EQ(empty.error, Error::Ok);
  CHECK_EQ(empty.packets, std::size_t(0));

  auto packet = valid_auth_request();
  auto half = decoder.feed(
      std::span<const std::uint8_t>(packet.data(), 7),
      [](const PacketView&) {});
  CHECK_EQ(half.error, Error::Ok);
  CHECK_EQ(decoder.buffered_bytes(), std::size_t(7));
  auto rest = decoder.feed(
      std::span<const std::uint8_t>(packet.data() + 7, packet.size() - 7),
      [](const PacketView&) {});
  CHECK_EQ(rest.error, Error::Ok);
  CHECK_EQ(rest.packets, std::size_t(1));

  // A header shorter than 12 octets stays pending without errors or packets.
  StreamDecoder short_header(test_config("sec"));
  std::vector<std::uint8_t> fragment = {12, 1, 1, 0};
  auto partial = short_header.feed(
      std::span<const std::uint8_t>(fragment), [](const PacketView&) {});
  CHECK_EQ(partial.error, Error::Ok);
  CHECK_EQ(partial.packets, std::size_t(0));
  CHECK_EQ(short_header.buffered_bytes(), std::size_t(4));
}

}  // namespace

int main() {
  test_md5_vectors();
  test_encode_decode_round_trips();
  test_streaming_equivalence();
  test_malformed_headers();
  test_session_state_machine();
  test_length_closure_and_enums();
  test_concurrent_decoders();
  test_empty_and_partial();

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
