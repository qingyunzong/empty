// SPDX-License-Identifier: MIT
#include "test_framework.hpp"
#include "test_helpers.hpp"

#include "skmap/engine.hpp"

#include <cstdint>
#include <string>

using namespace skmap;
using skmap_test::to_string;
using skmap_test::view;

namespace {

Tuple4 make_tuple(std::uint32_t local, std::uint32_t remote,
                  std::uint16_t lp, std::uint16_t rp) {
    return Tuple4{local, remote, lp, rp};
}

} // namespace

SK_TEST(engine_default_policy_passes_bytes_to_sink) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> socket = engine.create_socket(make_tuple(1, 2, 1, 2));

    SendResult result = engine.send(socket->id(), view("hello"));
    SK_CHECK_EQ(result.status, Status::Ok);
    SK_CHECK_EQ(engine.passed_bytes(socket->id()), static_cast<std::size_t>(5));
    SK_CHECK_EQ(to_string(engine.take_passed(socket->id())), std::string("hello"));
    SK_CHECK_EQ(engine.stats().pass_bytes, static_cast<std::uint64_t>(5));
}

SK_TEST(engine_policy_drop_discards_bytes) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> socket = engine.create_socket(make_tuple(1, 2, 1, 2));
    engine.set_policy([](VerdictContext&) { return Verdict::drop(); });

    SendResult result = engine.send(socket->id(), view("discard me"));
    SK_CHECK_EQ(result.status, Status::Ok);
    SK_CHECK(engine.take_passed(socket->id()).empty());
    SK_CHECK_EQ(engine.stats().drop_bytes, static_cast<std::uint64_t>(10));
}

SK_TEST(engine_redirect_default_delivers_to_peer_tx) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1000, 2000));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3000, 4000));

    engine.set_policy([peer](VerdictContext&) {
        return Verdict::redirect(peer->id(), 0);
    });

    SendResult result = engine.send(sender->id(), view("ping"));
    SK_CHECK_EQ(result.status, Status::Ok);
    SK_CHECK(!result.backpressured);
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(4));
    SK_CHECK(engine.take_passed(sender->id()).empty());
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("ping"));
    SK_CHECK_EQ(engine.stats().deliveries_accepted, static_cast<std::uint64_t>(1));
    SK_CHECK_EQ(engine.stats().redirect_bytes, static_cast<std::uint64_t>(4));
}

SK_TEST(engine_redirect_ingress_delivers_to_peer_rx) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3, 4));

    engine.set_policy([peer](VerdictContext&) {
        return Verdict::redirect_ingress(peer->id());
    });

    SendResult result = engine.send(sender->id(), view("ingress!"));
    SK_CHECK_EQ(result.status, Status::Ok);
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Rx), static_cast<std::size_t>(8));
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(0));
    SK_CHECK_EQ(to_string(engine.recv_all(peer->id())), std::string("ingress!"));
}

SK_TEST(engine_redirect_via_sockmap_helper) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3, 4));
    std::shared_ptr<SockMap> map = engine.create_sockmap(8);
    SK_CHECK(map->set(0, peer));

    engine.set_policy([map](VerdictContext& context) {
        return msg_redirect_map(context.msg, *map, 0, 0);
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("via-map")).status, Status::Ok);
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("via-map"));

    // Empty slot resolves to lookup-miss drop.
    engine.set_policy([map](VerdictContext& context) {
        return msg_redirect_map(context.msg, *map, 2, 0);
    });
    SK_CHECK_EQ(engine.send(sender->id(), view("lost")).status, Status::Ok);
    SK_CHECK_EQ(engine.stats().redirect_lookup_miss, static_cast<std::uint64_t>(1));
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(0));
}

SK_TEST(engine_redirect_via_sockhash_helper) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(10, 20, 100, 200));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(30, 40, 300, 400));
    std::shared_ptr<SockHash> hash = engine.create_sockhash();
    const Tuple4 key = make_tuple(10, 20, 100, 200);
    SK_CHECK_EQ(hash->insert(key, peer), Status::Ok);

    engine.set_policy([hash, key](VerdictContext& context) {
        return msg_redirect_hash(context.msg, *hash, key, BPF_F_INGRESS);
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("hash-route")).status, Status::Ok);
    SK_CHECK_EQ(to_string(engine.recv_all(peer->id())), std::string("hash-route"));
}

SK_TEST(engine_protocol_header_rewrite_via_pull_push) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3, 4));

    engine.set_policy([peer](VerdictContext& context) {
        const std::size_t length = context.msg.size();
        SK_CHECK(context.msg.pull_data(0, length));
        MutableByteView header = context.msg.push_data(0, 2);
        SK_CHECK_EQ(header.size(), static_cast<std::size_t>(2));
        header[0] = static_cast<Byte>('M');
        header[1] = static_cast<Byte>('1');
        return Verdict::redirect(peer->id());
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("payload")).status, Status::Ok);
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("M1payload"));
}

SK_TEST(engine_apply_bytes_exempts_subsequent_writes_across_sends) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3, 4));

    int policy_calls = 0;
    engine.set_policy([&](VerdictContext& context) {
        ++policy_calls;
        if (policy_calls == 1) {
            context.msg.apply_bytes(10);
        }
        return Verdict::redirect(peer->id());
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("AAAA")).status, Status::Ok);
    SK_CHECK_EQ(engine.send(sender->id(), view("BBB")).status, Status::Ok);
    SK_CHECK_EQ(engine.send(sender->id(), view("CCC")).status, Status::Ok);
    SK_CHECK_EQ(engine.send(sender->id(), view("DDDDD")).status, Status::Ok);

    SK_CHECK_EQ(policy_calls, 2);
    SK_CHECK_EQ(engine.stats().policy_invocations, static_cast<std::uint64_t>(2));
    SK_CHECK_EQ(engine.stats().apply_exempt_bytes, static_cast<std::uint64_t>(10));
    SK_CHECK_EQ(engine.apply_remaining(sender->id()), static_cast<std::uint64_t>(0));
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())),
                std::string("AAAABBBCCCDDDDD"));
}

SK_TEST(engine_apply_bytes_reuses_cached_drop_verdict) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2));

    int policy_calls = 0;
    engine.set_policy([&](VerdictContext& context) {
        ++policy_calls;
        context.msg.apply_bytes(6);
        return Verdict::drop();
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("x")).status, Status::Ok);
    SK_CHECK_EQ(engine.send(sender->id(), view("abc")).status, Status::Ok);
    SK_CHECK_EQ(engine.send(sender->id(), view("def")).status, Status::Ok);

    SK_CHECK_EQ(policy_calls, 1);
    SK_CHECK_EQ(engine.stats().apply_exempt_bytes, static_cast<std::uint64_t>(6));
    SK_CHECK_EQ(engine.stats().drop_bytes, static_cast<std::uint64_t>(7));
    SK_CHECK(engine.take_passed(sender->id()).empty());
}

SK_TEST(engine_cork_bytes_batches_half_packets_then_verdict) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3, 4));

    int policy_calls = 0;
    engine.set_policy([&](VerdictContext& context) {
        ++policy_calls;
        if (context.msg.size() < 8) {
            context.msg.cork_bytes(8);
            return Verdict::pass();
        }
        return Verdict::redirect(peer->id());
    });

    SendResult first = engine.send(sender->id(), view("abc"));
    SK_CHECK_EQ(first.status, Status::Corked);
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(0));
    SK_CHECK_EQ(engine.passed_bytes(sender->id()), static_cast<std::size_t>(0));

    SendResult second = engine.send(sender->id(), view("defgh"));
    SK_CHECK_EQ(second.status, Status::Ok);
    SK_CHECK_EQ(policy_calls, 2);
    SK_CHECK_EQ(engine.stats().cork_episodes, static_cast<std::uint64_t>(1));
    SK_CHECK_EQ(engine.stats().cork_flushes, static_cast<std::uint64_t>(1));
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("abcdefgh"));
}

SK_TEST(engine_cork_accumulates_across_three_writes) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3, 4));

    engine.set_policy([peer](VerdictContext& context) {
        if (context.msg.size() < 8) {
            context.msg.cork_bytes(8);
        }
        return Verdict::redirect(peer->id());
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("ab")).status, Status::Corked);
    SK_CHECK_EQ(engine.send(sender->id(), view("cd")).status, Status::Corked);
    SK_CHECK_EQ(engine.send(sender->id(), view("efgh")).status, Status::Ok);
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("abcdefgh"));
}

SK_TEST(engine_cork_close_flushes_remaining_bytes) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2));
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3, 4));

    engine.set_policy([peer](VerdictContext& context) {
        if (context.msg.size() < 16) {
            context.msg.cork_bytes(16);
        }
        return Verdict::redirect(peer->id());
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("leftover")).status, Status::Corked);
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(0));

    SK_CHECK(engine.close_socket(sender->id()));
    SK_CHECK_EQ(sender->state(), SocketState::TcpClose);
    SK_CHECK(engine.is_closed(sender->id()));
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("leftover"));
    SK_CHECK_EQ(engine.stats().cork_flushes, static_cast<std::uint64_t>(1));

    SendResult after_close = engine.send(sender->id(), view("x"));
    SK_CHECK_EQ(after_close.status, Status::NotFound);
    SK_CHECK(!engine.close_socket(sender->id())); // idempotent
}

SK_TEST(engine_cork_buffer_overflow_safely_flushes) {
    SocketConfig config;
    config.cork_max_bytes = 8;
    SockmapEngine engine(config);
    std::shared_ptr<SkSocket> sender = engine.create_socket(make_tuple(1, 2, 1, 2), config);
    std::shared_ptr<SkSocket> peer = engine.create_socket(make_tuple(3, 4, 3, 4));

    engine.set_policy([peer](VerdictContext& context) {
        context.msg.cork_bytes(16);
        return Verdict::redirect(peer->id());
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("abcd")).status, Status::Corked);
    SendResult overflowed = engine.send(sender->id(), view("ABCDEF"));
    SK_CHECK_EQ(overflowed.status, Status::Overflow);
    SK_CHECK_EQ(engine.stats().cork_overflow, static_cast<std::uint64_t>(1));
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("abcdABCDEF"));
}
