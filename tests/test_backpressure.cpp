// SPDX-License-Identifier: MIT
#include "test_framework.hpp"
#include "test_helpers.hpp"

#include "skmap/engine.hpp"

#include <cstdint>
#include <string>
#include <vector>

using namespace skmap;
using skmap_test::to_string;
using skmap_test::view;

namespace {

Tuple4 tuple_for(std::uint32_t id) {
    return Tuple4{id, id + 1U, static_cast<std::uint16_t>(1000U + id),
                   static_cast<std::uint16_t>(2000U + id)};
}

} // namespace

SK_TEST(backpressure_tx_full_suspends_fifo_and_resumes_in_order) {
    SocketConfig peer_config;
    peer_config.tx_capacity_bytes = 8;

    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(tuple_for(1));
    std::shared_ptr<SkSocket> peer = engine.create_socket(tuple_for(2), peer_config);

    engine.set_policy([peer](VerdictContext&) { return Verdict::redirect(peer->id()); });

    SK_CHECK_EQ(engine.send(sender->id(), view("11111")).status, Status::Ok);
    SendResult second = engine.send(sender->id(), view("22222"));
    SK_CHECK_EQ(second.status, Status::Again);
    SK_CHECK(second.backpressured);
    SendResult third = engine.send(sender->id(), view("33333"));
    SK_CHECK_EQ(third.status, Status::Again);

    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(5));
    SK_CHECK_EQ(engine.pending_count(peer->id(), QueueKind::Tx), static_cast<std::size_t>(2));

    // Consume the accepted head message: one pending message resumes FIFO.
    std::string received = to_string(engine.drain_tx_all(peer->id()));
    SK_CHECK_EQ(received, std::string("11111"));
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(5));
    SK_CHECK_EQ(engine.pending_count(peer->id(), QueueKind::Tx), static_cast<std::size_t>(1));
    SK_CHECK_EQ(engine.stats().pending_resumed, static_cast<std::uint64_t>(1));

    // Consume again: the last pending message resumes.
    received += to_string(engine.drain_tx_all(peer->id()));
    SK_CHECK_EQ(received, std::string("1111122222"));
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(5));
    SK_CHECK_EQ(engine.pending_count(peer->id(), QueueKind::Tx), static_cast<std::size_t>(0));
    SK_CHECK_EQ(engine.stats().pending_resumed, static_cast<std::uint64_t>(2));

    received += to_string(engine.drain_tx_all(peer->id()));
    SK_CHECK_EQ(received, std::string("111112222233333"));
    SK_CHECK_EQ(engine.stats().backpressure_pending, static_cast<std::uint64_t>(2));
}

SK_TEST(backpressure_rx_ingress_full_resumes_on_recv) {
    SocketConfig peer_config;
    peer_config.rx_capacity_bytes = 6;

    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(tuple_for(3));
    std::shared_ptr<SkSocket> peer = engine.create_socket(tuple_for(4), peer_config);

    engine.set_policy([peer](VerdictContext&) {
        return Verdict::redirect_ingress(peer->id());
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("aaaa")).status, Status::Ok);
    SK_CHECK_EQ(engine.send(sender->id(), view("bbbb")).status, Status::Again);
    SK_CHECK_EQ(engine.send(sender->id(), view("cccc")).status, Status::Again);
    SK_CHECK_EQ(engine.pending_count(peer->id(), QueueKind::Rx), static_cast<std::size_t>(2));

    SK_CHECK_EQ(to_string(engine.recv_all(peer->id())), std::string("aaaa"));
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Rx), static_cast<std::size_t>(4));
    SK_CHECK_EQ(to_string(engine.recv_all(peer->id())), std::string("bbbb"));
    SK_CHECK_EQ(to_string(engine.recv_all(peer->id())), std::string("cccc"));
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Rx), static_cast<std::size_t>(0));
    SK_CHECK_EQ(engine.pending_count(peer->id(), QueueKind::Rx), static_cast<std::size_t>(0));
}

SK_TEST(backpressure_pump_while_full_keeps_pending) {
    SocketConfig peer_config;
    peer_config.tx_capacity_bytes = 4;
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(tuple_for(5));
    std::shared_ptr<SkSocket> peer = engine.create_socket(tuple_for(6), peer_config);
    engine.set_policy([peer](VerdictContext&) { return Verdict::redirect(peer->id()); });

    SK_CHECK_EQ(engine.send(sender->id(), view("abcd")).status, Status::Ok);
    SK_CHECK_EQ(engine.send(sender->id(), view("wxyz")).status, Status::Again);

    // No consumer freed space: pumping tasks cannot move the pending message.
    SK_CHECK_EQ(engine.pump(), static_cast<std::size_t>(0));
    SK_CHECK_EQ(engine.pending_count(peer->id(), QueueKind::Tx), static_cast<std::size_t>(1));
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(4));

    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("abcd"));
    SK_CHECK_EQ(to_string(engine.drain_tx_all(peer->id())), std::string("wxyz"));
}

SK_TEST(backpressure_many_messages_fifo_order_never_lost) {
    SocketConfig peer_config;
    peer_config.tx_capacity_bytes = 10;
    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(tuple_for(7));
    std::shared_ptr<SkSocket> peer = engine.create_socket(tuple_for(8), peer_config);
    engine.set_policy([peer](VerdictContext&) { return Verdict::redirect(peer->id()); });

    std::string expected;
    for (int i = 1; i <= 10; ++i) {
        const std::string label = "M" + std::string(1, static_cast<char>('A' + (i - 1)));
        // Three-byte frames: M A 0 style using a digit-free deterministic tag.
        const std::string frame = label + std::string(1, static_cast<char>('0' + (i % 10)));
        expected += frame;
        const SendResult result = engine.send(sender->id(), view(frame));
        if (i <= 3) {
            SK_CHECK_EQ(result.status, Status::Ok);
        } else {
            SK_CHECK_EQ(result.status, Status::Again);
        }
    }

    std::string received;
    for (int round = 0; round < 6; ++round) {
        received += to_string(engine.drain_tx_all(peer->id()));
        if (engine.queue_bytes(peer->id(), QueueKind::Tx) == 0 &&
            engine.pending_count(peer->id(), QueueKind::Tx) == 0) {
            break;
        }
    }
    SK_CHECK_EQ(received, expected);
    SK_CHECK_EQ(engine.queue_bytes(peer->id(), QueueKind::Tx), static_cast<std::size_t>(0));
    SK_CHECK_EQ(engine.pending_count(peer->id(), QueueKind::Tx), static_cast<std::size_t>(0));
}
