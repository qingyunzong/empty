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

Tuple4 chain_key(std::uint32_t id) {
    return Tuple4{id, id + 100U, static_cast<std::uint16_t>(id),
                   static_cast<std::uint16_t>(id + 1000U)};
}

} // namespace

SK_TEST(chain_guard_detects_cycle_and_enforces_depth) {
    RedirectChainGuard guard(4);

    ChainState a;
    a.path = {1};
    a.depth = 0;

    SK_CHECK(guard.allows(a, 2));
    ChainState ab = guard.advance(a, 2);
    SK_CHECK_EQ(ab.depth, 1);
    SK_CHECK(guard.allows(ab, 3));
    ChainState abc = guard.advance(ab, 3);
    SK_CHECK(guard.allows(abc, 4));
    ChainState abcd = guard.advance(abc, 4);

    // A -> B -> A is a cycle.
    SK_CHECK(guard.is_cycle(ab, 1));
    SK_CHECK(!guard.allows(ab, 1));
    SK_CHECK(!guard.allows(abcd, 1));

    // The depth-4 guard still allows a chain at depth 2.
    SK_CHECK(!guard.depth_exceeded(guard.advance(guard.advance(a, 2), 3)));

    // Depth limit: max depth 2 rejects the third hop.
    RedirectChainGuard shallow(2);
    ChainState at_depth = shallow.advance(shallow.advance(a, 2), 3);
    SK_CHECK(at_depth.depth == 2);
    SK_CHECK(shallow.depth_exceeded(at_depth));
    SK_CHECK(!shallow.allows(at_depth, 4));
}

SK_TEST(deadlock_mutual_redirect_ab_terminates_with_cycle_break) {
    SockmapEngine engine;
    engine.set_chain_max_depth(8);

    std::shared_ptr<SkSocket> a = engine.create_socket(chain_key(1));
    std::shared_ptr<SkSocket> b = engine.create_socket(chain_key(2));

    engine.set_policy([&](VerdictContext& context) -> Verdict {
        if (context.socket.id() == a->id()) {
            return Verdict::redirect(b->id(), 0);
        }
        return Verdict::redirect(a->id(), 0);
    });

    const std::string payload = "mutual-redirect-payload";
    engine.begin_hop_chain(a->id(), view(payload));

    // Guard + async queue must make the A->B->A chain settle quickly.
    const std::size_t processed = engine.run(10000);
    SK_CHECK(processed < static_cast<std::size_t>(100));
    SK_CHECK_EQ(engine.scheduler_queue_size(), static_cast<std::size_t>(0));

    const EngineStats stats = engine.stats();
    SK_CHECK(stats.cycles_detected >= 1);
    SK_CHECK_EQ(stats.depth_limits, static_cast<std::uint64_t>(0));
    SK_CHECK(stats.async_hops >= 1);

    // The broken cycle edge is delivered once to A's default (tx) queue.
    SK_CHECK_EQ(engine.queue_bytes(a->id(), QueueKind::Tx), payload.size());
    SK_CHECK_EQ(to_string(engine.drain_tx_all(a->id())), payload);
    SK_CHECK_EQ(engine.queue_bytes(b->id(), QueueKind::Tx), static_cast<std::size_t>(0));
}

SK_TEST(deadlock_self_redirect_is_broken_and_delivered) {
    SockmapEngine engine;
    std::shared_ptr<SkSocket> a = engine.create_socket(chain_key(7));
    engine.set_policy([a](VerdictContext&) { return Verdict::redirect(a->id()); });

    engine.begin_hop_chain(a->id(), view("self-loop"));
    const std::size_t processed = engine.run(1000);
    SK_CHECK(processed <= static_cast<std::size_t>(2));
    SK_CHECK_EQ(engine.stats().cycles_detected, static_cast<std::uint64_t>(1));
    SK_CHECK_EQ(engine.scheduler_queue_size(), static_cast<std::size_t>(0));
    SK_CHECK_EQ(to_string(engine.drain_tx_all(a->id())), std::string("self-loop"));
}

SK_TEST(deadlock_long_distinct_chain_hits_depth_limit) {
    SockmapEngine engine;
    engine.set_chain_max_depth(2);

    constexpr std::size_t count = 6;
    std::vector<std::shared_ptr<SkSocket>> sockets;
    for (std::uint32_t i = 0; i < count; ++i) {
        sockets.push_back(engine.create_socket(chain_key(100U + i)));
    }

    engine.set_policy([&](VerdictContext& context) -> Verdict {
        for (std::size_t i = 0; i < sockets.size(); ++i) {
            if (context.socket.id() == sockets[i]->id() && i + 1 < sockets.size()) {
                return Verdict::redirect(sockets[i + 1]->id());
            }
        }
        return Verdict::pass();
    });

    engine.begin_hop_chain(sockets[0]->id(), view("chain-depth"));
    const std::size_t processed = engine.run(10000);
    SK_CHECK(processed < static_cast<std::size_t>(100));

    const EngineStats stats = engine.stats();
    SK_CHECK_EQ(stats.cycles_detected, static_cast<std::uint64_t>(0));
    SK_CHECK(stats.depth_limits >= 1);

    // With max depth 2 the chain A0->A1->A2 is allowed, the A2->A3 edge is
    // depth-broken and delivered terminally to A3's tx queue.
    SK_CHECK_EQ(engine.queue_bytes(sockets[3]->id(), QueueKind::Tx),
                std::string("chain-depth").size());
    SK_CHECK_EQ(to_string(engine.drain_tx_all(sockets[3]->id())), std::string("chain-depth"));
    SK_CHECK_EQ(engine.scheduler_queue_size(), static_cast<std::size_t>(0));
}

SK_TEST(deadlock_chain_with_ingress_flag_breaks_to_rx) {
    SockmapEngine engine;
    engine.set_chain_max_depth(8);
    std::shared_ptr<SkSocket> a = engine.create_socket(chain_key(21));
    std::shared_ptr<SkSocket> b = engine.create_socket(chain_key(22));

    engine.set_policy([&](VerdictContext& context) -> Verdict {
        if (context.socket.id() == a->id()) {
            return Verdict::redirect_ingress(b->id());
        }
        return Verdict::redirect_ingress(a->id());
    });

    engine.begin_hop_chain(a->id(), view("ingress-cycle"));
    engine.run(10000);

    SK_CHECK(engine.stats().cycles_detected >= 1);
    // Break edge from B back to A carries BPF_F_INGRESS -> A.rx.
    SK_CHECK_EQ(to_string(engine.recv_all(a->id())), std::string("ingress-cycle"));
}
