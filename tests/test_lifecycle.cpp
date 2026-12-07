// SPDX-License-Identifier: MIT
#include "test_framework.hpp"
#include "test_helpers.hpp"

#include "skmap/engine.hpp"

#include <chrono>
#include <cstdint>
#include <string>

using namespace skmap;
using skmap_test::to_string;
using skmap_test::view;

namespace {

Tuple4 key(std::uint32_t local, std::uint32_t remote, std::uint16_t lp,
           std::uint16_t rp) {
    return Tuple4{local, remote, lp, rp};
}

} // namespace

SK_TEST(lifecycle_close_unbinds_socket_from_all_maps_and_hash) {
    SockmapEngine engine;
    std::shared_ptr<SockMap> map = engine.create_sockmap(8);
    std::shared_ptr<SockMap> second_map = engine.create_sockmap(8);
    std::shared_ptr<SockHash> hash = engine.create_sockhash();

    std::shared_ptr<SkSocket> closing = engine.create_socket(key(1, 2, 100, 200));
    std::shared_ptr<SkSocket> survivor = engine.create_socket(key(3, 4, 300, 400));
    const Tuple4 closing_key = key(1, 2, 100, 200);

    SK_CHECK(map->set(0, closing));
    SK_CHECK(map->set(3, closing));
    SK_CHECK(second_map->set(7, closing));
    SK_CHECK(map->set(1, survivor));
    SK_CHECK_EQ(hash->insert(closing_key, closing), Status::Ok);
    SK_CHECK_EQ(hash->insert(key(3, 4, 300, 400), survivor), Status::Ok);

    SK_CHECK(engine.close_socket(closing->id()));
    SK_CHECK_EQ(closing->state(), SocketState::TcpClose);
    SK_CHECK(engine.is_closed(closing->id()));

    SK_CHECK_EQ(map->size(), static_cast<std::size_t>(1));
    SK_CHECK_EQ(second_map->size(), static_cast<std::size_t>(0));
    SK_CHECK_EQ(hash->size(), static_cast<std::size_t>(1));
    SK_CHECK(map->get(0) == nullptr);
    SK_CHECK(map->get(3) == nullptr);
    SK_CHECK(map->get(1) != nullptr);
    SK_CHECK(hash->lookup(closing_key) == nullptr);
    SK_CHECK(hash->lookup(key(3, 4, 300, 400)) != nullptr);
    SK_CHECK_EQ(engine.stats().bindings_removed, static_cast<std::uint64_t>(4));

    // Idempotent: a second close removes nothing and reports false.
    SK_CHECK(!engine.close_socket(closing->id()));
    SK_CHECK_EQ(engine.stats().bindings_removed, static_cast<std::uint64_t>(4));
}

SK_TEST(lifecycle_error_state_also_unbinds) {
    SockmapEngine engine;
    std::shared_ptr<SockMap> map = engine.create_sockmap(4);
    std::shared_ptr<SockHash> hash = engine.create_sockhash();
    std::shared_ptr<SkSocket> socket = engine.create_socket(key(9, 9, 9, 9));
    const Tuple4 k = key(9, 9, 9, 9);

    SK_CHECK(map->set(2, socket));
    SK_CHECK_EQ(hash->insert(k, socket), Status::Ok);

    SK_CHECK(engine.fail_socket(socket->id()));
    SK_CHECK_EQ(socket->state(), SocketState::Error);
    SK_CHECK_EQ(map->size(), static_cast<std::size_t>(0));
    SK_CHECK_EQ(hash->size(), static_cast<std::size_t>(0));
    SK_CHECK(!engine.fail_socket(socket->id()));
}

SK_TEST(lifecycle_close_cancels_pending_redirects_targeting_socket) {
    SocketConfig target_config;
    target_config.rx_capacity_bytes = 4;

    SockmapEngine engine;
    std::shared_ptr<SkSocket> sender = engine.create_socket(key(1, 1, 1, 1));
    std::shared_ptr<SkSocket> target =
        engine.create_socket(key(2, 2, 2, 2), target_config);

    engine.set_policy([target](VerdictContext&) {
        return Verdict::redirect_ingress(target->id());
    });

    SK_CHECK_EQ(engine.send(sender->id(), view("aaaa")).status, Status::Ok);
    SK_CHECK_EQ(engine.send(sender->id(), view("bbbb")).status, Status::Again);
    SK_CHECK_EQ(engine.pending_count(target->id(), QueueKind::Rx),
                static_cast<std::size_t>(1));
    SK_CHECK_EQ(engine.stats().backpressure_pending, static_cast<std::uint64_t>(1));

    SK_CHECK(engine.close_socket(target->id()));
    SK_CHECK_EQ(engine.stats().pending_cancelled, static_cast<std::uint64_t>(1));
    SK_CHECK(engine.wait_pending_drained(std::chrono::milliseconds(500)));

    // Further redirects to the closed target fail safely instead of dangling.
    SK_CHECK_EQ(engine.send(sender->id(), view("cccc")).status, Status::Ok);
    SK_CHECK_EQ(engine.stats().failed_deliveries, static_cast<std::uint64_t>(1));
}

SK_TEST(lifecycle_unknown_socket_operations_are_safe) {
    SockmapEngine engine;
    SK_CHECK_EQ(engine.send(0xDEADU, view("x")).status, Status::NotFound);
    std::vector<Byte> buffer(8);
    SK_CHECK_EQ(engine.recv(0xDEADU, MutableByteView(buffer.data(), buffer.size())),
                static_cast<std::size_t>(0));
    SK_CHECK_EQ(engine.drain_tx(0xDEADU, 4), static_cast<std::size_t>(0));
    SK_CHECK_EQ(engine.queue_bytes(0xDEADU, QueueKind::Tx), static_cast<std::size_t>(0));
    SK_CHECK(!engine.close_socket(0xDEADU));
    SK_CHECK(engine.take_passed(0xDEADU).empty());
}

SK_TEST(lifecycle_closed_socket_cannot_accept_writes) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> socket = engine.create_socket(key(1, 2, 3, 4));
    engine.set_policy([](VerdictContext&) { return Verdict::pass(); });
    SK_CHECK(engine.close_socket(socket->id()));
    SendResult result = engine.send(socket->id(), view("nope"));
    SK_CHECK_EQ(result.status, Status::NotFound);
    SK_CHECK_EQ(engine.stats().send_calls, static_cast<std::uint64_t>(0));
}
