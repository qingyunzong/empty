#include "eigrp/dual.hpp"
#include "eigrp/simulator.hpp"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using eigrp::DualConfig;
using eigrp::DualRouter;
using eigrp::Metric;
using eigrp::NetworkSimulator;
using eigrp::PrefixId;
using eigrp::QueryOrigin;
using eigrp::RouteSnapshot;
using eigrp::RouteState;
using eigrp::RoutingMessage;
using eigrp::kUnreachable;

constexpr PrefixId kPrefix = 100;

[[noreturn]] void fail(const char* expression, const char* file, int line,
                       const std::string& detail = {}) {
    std::cerr << file << ':' << line << ": check failed: " << expression;
    if (!detail.empty()) {
        std::cerr << " (" << detail << ')';
    }
    std::cerr << '\n';
    std::exit(1);
}

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fail(#condition, __FILE__, __LINE__); \
        } \
    } while (false)

#define CHECK_DETAIL(condition, detail) \
    do { \
        if (!(condition)) { \
            fail(#condition, __FILE__, __LINE__, detail); \
        } \
    } while (false)

bool has_message(const std::vector<RoutingMessage>& messages,
                 eigrp::MessageType type) {
    for (const RoutingMessage& message : messages) {
        if (message.type == type) {
            return true;
        }
    }
    return false;
}

std::size_t count_messages(const std::vector<RoutingMessage>& messages,
                           eigrp::MessageType type) {
    std::size_t result = 0;
    for (const RoutingMessage& message : messages) {
        if (message.type == type) {
            ++result;
        }
    }
    return result;
}

const eigrp::TopologyEntry* find_entry(const RouteSnapshot& route,
                                       eigrp::RouterId neighbor) {
    for (const auto& entry : route.topology) {
        if (entry.neighbor == neighbor) {
            return &entry;
        }
    }
    return nullptr;
}

void test_local_feasible_successor_switch() {
    eigrp::VirtualClock clock(10);
    DualRouter router(1, clock);
    CHECK(router.add_neighbor(2, 1));
    CHECK(router.add_neighbor(3, 3));

    router.receive_update(2, kPrefix, 1); // CD 2 -> successor, FD 2
    router.receive_update(3, kPrefix, 1); // AD 1 < FD 2, CD 4 -> feasible
    router.clear_outbox();

    auto before = router.route(kPrefix);
    CHECK(before.has_value());
    CHECK(before->state == RouteState::PASSIVE);
    CHECK(before->successor == 2);
    CHECK(before->fd == 2);
    const eigrp::TopologyEntry* feasible = find_entry(*before, 3);
    CHECK(feasible != nullptr);
    CHECK(feasible->ad == 1);
    CHECK(feasible->cd == 4);
    CHECK(feasible->ad < before->fd); // strict feasibility

    router.neighbor_link_down(2);
    std::vector<RoutingMessage> messages = router.take_outbox();
    auto after = router.route(kPrefix);
    CHECK(after.has_value());
    CHECK(after->state == RouteState::PASSIVE);
    CHECK(after->successor == 3);
    CHECK(after->fd == 4);
    CHECK(after->reply_bitmap == 0);
    CHECK(!has_message(messages, eigrp::MessageType::QUERY));
    CHECK(router.stats().active_transitions == 0);
    CHECK(router.stats().local_feasible_switches == 1);
}

void test_non_feasible_alternate_goes_active() {
    eigrp::VirtualClock clock(0);
    DualRouter router(1, clock);
    CHECK(router.add_neighbor(2, 1));
    CHECK(router.add_neighbor(3, 1));
    router.receive_update(2, kPrefix, 1); // CD 2, FD 2
    router.receive_update(3, kPrefix, 2); // AD 2, not feasible (2 !< 2)
    router.clear_outbox();
    router.neighbor_link_down(2);

    auto route = router.route(kPrefix);
    CHECK(route.has_value());
    CHECK(route->state == RouteState::ACTIVE);
    CHECK(route->origin == QueryOrigin::LOCAL_ORIGIN);
    CHECK(route->pending_replies == 1);
    CHECK(route->reply_bitmap != 0);
    CHECK(has_message(router.outbox(), eigrp::MessageType::QUERY));
}

void test_primary_metric_increase_selects_feasible_successor() {
    eigrp::VirtualClock clock(0);
    DualRouter router(1, clock);
    CHECK(router.add_neighbor(2, 1));
    CHECK(router.add_neighbor(3, 4));
    router.receive_update(2, kPrefix, 1); // successor, CD 2, FD 2
    router.receive_update(3, kPrefix, 1); // AD 1 < FD 2, CD 5
    router.clear_outbox();

    CHECK(router.set_link_metric(2, 10)); // CD jumps from 2 to 11
    auto route = router.route(kPrefix);
    CHECK(route.has_value());
    CHECK(route->state == RouteState::PASSIVE);
    CHECK(route->successor == 3);
    CHECK(route->computed_distance == 5);
    CHECK(!has_message(router.take_outbox(), eigrp::MessageType::QUERY));
    CHECK(router.stats().active_transitions == 0);
}

void test_query_from_successor_split_horizon() {
    eigrp::VirtualClock clock(0);
    DualRouter router(1, clock);
    CHECK(router.add_neighbor(2, 1));
    CHECK(router.add_neighbor(3, 1));
    router.receive_update(2, kPrefix, 1); // successor, FD 2
    router.receive_update(3, kPrefix, 5); // CD 6, not feasible
    router.clear_outbox();

    router.receive_query(2, kPrefix); // successor QUERY, no feasible successor
    auto active = router.route(kPrefix);
    CHECK(active.has_value());
    CHECK(active->state == RouteState::ACTIVE);
    CHECK(active->origin == QueryOrigin::SUCCESSOR_QUERY);
    CHECK(active->pending_replies == 1);
    CHECK(active->reply_bitmap != 0);

    const auto* source = find_entry(*active, 2);
    const auto* downstream = find_entry(*active, 3);
    CHECK(source != nullptr && downstream != nullptr);
    CHECK(source->adjacency_up);
    CHECK(!source->reply_pending);
    CHECK(downstream->reply_pending);

    std::vector<RoutingMessage> messages = router.take_outbox();
    std::size_t queries = count_messages(messages, eigrp::MessageType::QUERY);
    CHECK(queries == 1);
    for (const RoutingMessage& message : messages) {
        CHECK(message.destination != 2); // split horizon toward old successor
    }

    router.receive_reply(3, kPrefix, 5);
    auto complete = router.route(kPrefix);
    CHECK(complete.has_value());
    CHECK(complete->state == RouteState::PASSIVE);
    CHECK(complete->successor == 3);
    CHECK(complete->fd == 6);
    CHECK(has_message(router.outbox(), eigrp::MessageType::REPLY));
}

void test_successor_metric_improvement_is_advertised() {
    eigrp::VirtualClock clock(0);
    DualRouter router(1, clock);
    CHECK(router.add_neighbor(2, 1));
    CHECK(router.add_neighbor(3, 1));
    router.receive_update(2, kPrefix, 1); // CD 2
    router.receive_update(3, kPrefix, 5); // CD 6
    router.clear_outbox();

    router.receive_update(2, kPrefix, 0); // CD 1
    auto route = router.route(kPrefix);
    CHECK(route.has_value());
    CHECK(route->state == RouteState::PASSIVE);
    CHECK(route->successor == 2);
    CHECK(route->fd == 1);
    CHECK(route->computed_distance == 1);
    const auto& messages = router.outbox();
    CHECK(count_messages(messages, eigrp::MessageType::UPDATE) == 1);
    CHECK(messages.front().destination == 3);
    CHECK(messages.front().distance == 1);
}

void test_multihop_diffusion_and_loop_free_result() {
    DualConfig config;
    config.active_timer = 1000;
    NetworkSimulator network(config, 1, 0);
    eigrp::RouterId origin = network.add_router();
    eigrp::RouterId r2 = network.add_router();
    eigrp::RouterId r3 = network.add_router();
    eigrp::RouterId r4 = network.add_router();
    eigrp::RouterId r5 = network.add_router();

    CHECK(network.add_link(origin, r2, 1));
    CHECK(network.add_link(r2, r3, 1));
    CHECK(network.add_link(r3, r4, 1));
    CHECK(network.add_link(origin, r5, 1));
    CHECK(network.add_link(r5, r4, 1));
    network.originate(origin, kPrefix, 0);
    network.run_until_idle();
    CHECK(network.idle());

    {
        auto r2_route = network.router(r2).route(kPrefix);
        CHECK(r2_route.has_value());
        CHECK(r2_route->successor == origin);
        CHECK(r2_route->computed_distance == 1);
    }

    CHECK(network.fail_link(origin, r2));
    network.run_until_idle();
    CHECK(network.idle());

    auto r2_route = network.router(r2).route(kPrefix);
    auto r3_route = network.router(r3).route(kPrefix);
    auto r4_route = network.router(r4).route(kPrefix);
    auto r5_route = network.router(r5).route(kPrefix);
    CHECK(r2_route.has_value() && r3_route.has_value() &&
          r4_route.has_value() && r5_route.has_value());

    CHECK(r2_route->state == RouteState::PASSIVE);
    CHECK(r3_route->state == RouteState::PASSIVE);
    CHECK(r2_route->successor == r3);
    CHECK(r3_route->successor == r4);
    CHECK(r4_route->successor == r5);
    CHECK(r5_route->successor == origin);
    CHECK(r2_route->computed_distance == 4);
    CHECK(r3_route->computed_distance == 3);
    CHECK(r4_route->computed_distance == 2);
    CHECK(r5_route->computed_distance == 1);

    CHECK(network.router(r2).stats().active_transitions == 1);
    CHECK(network.router(r3).stats().active_transitions == 1);
    CHECK(network.router(r4).stats().active_transitions == 0);
    CHECK(network.stats().messages_delivered > 0);

    // Walk every successor chain to the origin.  There must be no cycle and
    // each final hop must terminate at the locally originated prefix.
    for (eigrp::RouterId start : {r2, r3, r4, r5}) {
        std::set<eigrp::RouterId> visited;
        eigrp::RouterId current = start;
        while (current != origin) {
            CHECK(visited.insert(current).second);
            auto route = network.router(current).route(kPrefix);
            CHECK_DETAIL(route.has_value() && route->successor.has_value(),
                         "successor chain terminated early");
            current = *route->successor;
        }
        CHECK(visited.size() <= 4);
    }

    // Every selected passive route still satisfies the feasibility condition
    // against the paths that were used after the diffusing computation.
    for (eigrp::RouterId id : {r2, r3, r4, r5}) {
        auto route = network.router(id).route(kPrefix);
        CHECK(route->successor.has_value());
        const auto* entry = find_entry(*route, *route->successor);
        CHECK(entry != nullptr);
        CHECK(entry->ad < route->fd);
    }
}

void test_simulator_local_feasible_successor_switch() {
    NetworkSimulator network({}, 1, 0);
    eigrp::RouterId origin = network.add_router();
    eigrp::RouterId successor = network.add_router();
    eigrp::RouterId feasible = network.add_router();
    eigrp::RouterId router = network.add_router();

    CHECK(network.add_link(origin, successor, 1));
    CHECK(network.add_link(successor, router, 1));
    CHECK(network.add_link(origin, feasible, 1));
    CHECK(network.add_link(feasible, router, 3));
    network.originate(origin, kPrefix, 0);
    network.run_until_idle();

    auto before = network.router(router).route(kPrefix);
    CHECK(before.has_value());
    CHECK(before->successor == successor);
    CHECK(before->fd == 2);
    const auto* feasible_entry = find_entry(*before, feasible);
    CHECK(feasible_entry != nullptr);
    CHECK(feasible_entry->ad == 1);
    CHECK(feasible_entry->ad < before->fd);

    CHECK(network.fail_link(successor, router));
    network.run_until_idle();
    auto after = network.router(router).route(kPrefix);
    CHECK(after.has_value());
    CHECK(after->state == RouteState::PASSIVE);
    CHECK(after->successor == feasible);
    CHECK(after->computed_distance == 4);
    CHECK(network.router(router).stats().active_transitions == 0);
    CHECK(network.router(router).stats().queries_sent == 0);
}

void test_active_second_failure_is_deferred() {
    eigrp::VirtualClock clock(0);
    DualConfig config;
    config.active_timer = 1000;
    DualRouter router(10, clock, config);
    CHECK(router.add_neighbor(1, 1));
    CHECK(router.add_neighbor(2, 1));
    CHECK(router.add_neighbor(3, 1));
    router.receive_update(1, kPrefix, 1); // CD 2, successor/FD 2
    router.receive_update(2, kPrefix, 5); // non-feasible
    router.receive_update(3, kPrefix, 6); // non-feasible
    router.clear_outbox();

    router.neighbor_link_down(1);
    auto first = router.route(kPrefix);
    CHECK(first.has_value());
    CHECK(first->state == RouteState::ACTIVE);
    CHECK(first->origin == QueryOrigin::LOCAL_ORIGIN);
    CHECK(first->pending_replies == 2);
    CHECK(first->fd == 6); // current computed distance at activation
    CHECK(router.stats().active_transitions == 1);

    // A second fault arrives before either outstanding reply.  The origin
    // flag changes, but the route must not be re-selected yet.
    router.neighbor_link_down(2);
    auto second = router.route(kPrefix);
    CHECK(second.has_value());
    CHECK(second->state == RouteState::ACTIVE);
    CHECK(second->origin == QueryOrigin::METRIC_INCREASE_DURING_ACTIVE);
    CHECK(second->pending_replies == 1);
    CHECK(second->reply_bitmap != 0);
    CHECK(second->computed_distance == 7);
    CHECK(router.stats().active_transitions == 1);

    router.receive_reply(3, kPrefix, 6);
    auto complete = router.route(kPrefix);
    CHECK(complete.has_value());
    CHECK(complete->state == RouteState::PASSIVE);
    CHECK(complete->successor == 3);
    CHECK(complete->fd == 7);
    CHECK(complete->reply_bitmap == 0);
}

void test_simulator_active_second_failure() {
    DualConfig config;
    config.active_timer = 1000;
    NetworkSimulator network(config, 10, 0);
    eigrp::RouterId origin = network.add_router();
    eigrp::RouterId primary = network.add_router();
    eigrp::RouterId second = network.add_router();
    eigrp::RouterId third = network.add_router();
    eigrp::RouterId router = network.add_router();

    CHECK(network.add_link(origin, primary, 1));
    CHECK(network.add_link(primary, router, 1));
    CHECK(network.add_link(origin, second, 2));
    CHECK(network.add_link(second, router, 1));
    CHECK(network.add_link(origin, third, 2));
    CHECK(network.add_link(third, router, 1));
    network.originate(origin, kPrefix, 0);
    network.run_until_idle();

    auto settled = network.router(router).route(kPrefix);
    CHECK(settled.has_value());
    CHECK(settled->successor == primary);
    CHECK(settled->fd == 2);

    CHECK(network.fail_link(primary, router));
    auto during = network.router(router).route(kPrefix);
    CHECK(during.has_value());
    CHECK(during->state == RouteState::ACTIVE);
    CHECK(during->origin == QueryOrigin::LOCAL_ORIGIN);
    CHECK(during->pending_replies == 2);

    // No run_until_idle() in between: the second failure arrives while both
    // QUERY packets are still in flight.
    CHECK(network.fail_link(second, router));
    auto after_second = network.router(router).route(kPrefix);
    CHECK(after_second.has_value());
    CHECK(after_second->state == RouteState::ACTIVE);
    CHECK(after_second->origin ==
          QueryOrigin::METRIC_INCREASE_DURING_ACTIVE);
    CHECK(after_second->pending_replies == 1);
    CHECK(network.router(router).stats().active_transitions == 1);

    network.run_until_idle();
    auto complete = network.router(router).route(kPrefix);
    CHECK(complete.has_value());
    CHECK(complete->state == RouteState::PASSIVE);
    CHECK(complete->successor == third);
    CHECK(complete->computed_distance == 3);
    CHECK(complete->fd == 3);
}

void test_sia_probe_reset_and_recovery() {
    DualConfig config;
    config.active_timer = 100;
    config.sia_interval = 50;
    config.active_timeout = 200;
    config.max_sia_queries = 3;

    eigrp::VirtualClock clock(0);
    DualRouter router(20, clock, config);
    CHECK(router.add_neighbor(1, 1));
    CHECK(router.add_neighbor(2, 1));
    router.receive_update(1, kPrefix, 1); // successor
    router.clear_outbox();
    router.neighbor_link_down(1);
    router.clear_outbox();
    CHECK(router.route(kPrefix)->state == RouteState::ACTIVE);
    CHECK(router.route(kPrefix)->pending_replies == 1);

    clock.advance_to(49);
    router.tick();
    CHECK(router.stats().sia_queries_sent == 0);

    clock.advance_to(50);
    router.tick();
    CHECK(router.stats().sia_queries_sent == 1);
    CHECK(has_message(router.take_outbox(), eigrp::MessageType::SIA_QUERY));
    CHECK(router.route(kPrefix)->state == RouteState::ACTIVE);

    clock.advance_to(100);
    router.tick();
    CHECK(router.stats().sia_queries_sent == 2);
    router.clear_outbox();

    clock.advance_to(150);
    router.tick();
    CHECK(router.stats().sia_queries_sent == 3);
    CHECK(router.stats().sia_neighbor_resets == 1);
    CHECK(router.route(kPrefix)->state == RouteState::PASSIVE);
    CHECK(router.route(kPrefix)->reply_bitmap == 0);
    CHECK(router.route(kPrefix)->computed_distance == kUnreachable);
    CHECK(!router.is_neighbor_up(2));

    std::vector<eigrp::SiaResetEvent> resets = router.take_sia_resets();
    CHECK(resets.size() == 1);
    CHECK(resets.front().neighbor == 2);
    CHECK(resets.front().prefix == kPrefix);
    CHECK(resets.front().time == 150);

    // Restoring the adjacency and receiving an fresh update proves that the
    // route can recover after the SIA reset.
    CHECK(router.set_neighbor_up(2, true));
    router.receive_update(2, kPrefix, 1);
    auto recovered = router.route(kPrefix);
    CHECK(recovered.has_value());
    CHECK(recovered->state == RouteState::PASSIVE);
    CHECK(recovered->successor == 2);
    CHECK(recovered->fd == 2);
}

void test_sia_query_keeps_active_route_unresolved() {
    DualConfig config;
    config.active_timer = 100;
    config.sia_interval = 50;
    config.active_timeout = 200;

    eigrp::VirtualClock clock(0);
    DualRouter router(21, clock, config);
    CHECK(router.add_neighbor(1, 1));
    CHECK(router.add_neighbor(2, 1));
    router.receive_update(1, kPrefix, 1);
    router.clear_outbox();
    router.neighbor_link_down(1);
    router.clear_outbox();
    CHECK(router.route(kPrefix)->state == RouteState::ACTIVE);

    clock.advance_to(50);
    router.tick();
    CHECK(router.stats().sia_queries_sent == 1);
    auto before = router.route(kPrefix);
    CHECK(before->state == RouteState::ACTIVE);
    CHECK(before->pending_replies == 1);
    const auto* entry = find_entry(*before, 2);
    CHECK(entry != nullptr && entry->sia_probe_outstanding);
    router.clear_outbox();

    // A peer answering SIA-QUERY is alive but has not supplied the REPLY
    // needed to finish the diffusing computation.
    router.receive_sia_query(2, kPrefix);
    CHECK(router.route(kPrefix)->state == RouteState::ACTIVE);
    CHECK(router.route(kPrefix)->pending_replies == 1);
    const auto messages = router.take_outbox();
    CHECK(messages.size() == 1);
    CHECK(messages.front().type == eigrp::MessageType::SIA_REPLY);
    CHECK(messages.front().still_active);

    router.receive_sia_reply(2, kPrefix, true);
    CHECK(router.route(kPrefix)->state == RouteState::ACTIVE);
    CHECK(router.route(kPrefix)->pending_replies == 1);
}

void test_simulator_sia_reset_and_recovery() {
    DualConfig config;
    config.active_timer = 100;
    config.sia_interval = 50;
    config.active_timeout = 200;
    config.max_sia_queries = 3;

    NetworkSimulator network(config, 1, 0);
    eigrp::RouterId origin = network.add_router();
    eigrp::RouterId primary = network.add_router();
    eigrp::RouterId alternate = network.add_router();
    eigrp::RouterId router = network.add_router();

    CHECK(network.add_link(origin, primary, 1));
    CHECK(network.add_link(primary, router, 1));
    CHECK(network.add_link(origin, alternate, 2));
    CHECK(network.add_link(alternate, router, 1));
    network.originate(origin, kPrefix, 0);
    network.run_until_idle();

    auto before = network.router(router).route(kPrefix);
    CHECK(before.has_value());
    CHECK(before->successor == primary);
    CHECK(before->fd == 2);

    network.set_router_silent(alternate, true);
    CHECK(network.fail_link(primary, router));
    auto active = network.router(router).route(kPrefix);
    CHECK(active.has_value());
    CHECK(active->state == RouteState::ACTIVE);
    CHECK(active->pending_replies == 1);

    network.run_until_idle();
    CHECK(network.idle());
    auto stuck = network.router(router).route(kPrefix);
    CHECK(stuck.has_value());
    CHECK(stuck->state == RouteState::PASSIVE);
    CHECK(stuck->reply_bitmap == 0);
    CHECK(stuck->computed_distance == kUnreachable);
    CHECK(network.router(router).stats().sia_neighbor_resets == 1);
    CHECK(network.stats().adjacency_resets == 1);
    CHECK(!network.is_link_up(router, alternate));

    // The SIA reset tore down the adjacency; restoring it lets the alternate
    // path converge again.
    network.set_router_silent(alternate, false);
    CHECK(network.restore_link(router, alternate));
    network.run_until_idle();
    auto recovered = network.router(router).route(kPrefix);
    CHECK(recovered.has_value());
    CHECK(recovered->state == RouteState::PASSIVE);
    CHECK(recovered->successor == alternate);
    CHECK(recovered->computed_distance == 3);
    CHECK(recovered->fd == 3);
}

void test_sia_total_timeout() {
    DualConfig config;
    config.active_timer = 100;
    config.sia_interval = 50;
    config.active_timeout = 101;
    config.max_sia_queries = 3;

    eigrp::VirtualClock clock(0);
    DualRouter router(30, clock, config);
    CHECK(router.add_neighbor(1, 1));
    CHECK(router.add_neighbor(2, 1));
    router.receive_update(1, kPrefix, 1);
    router.clear_outbox();
    router.neighbor_link_down(1);
    router.clear_outbox();

    clock.advance_to(50);
    router.tick();
    CHECK(router.stats().sia_queries_sent == 1);
    // Liveness replies keep the consecutive probe counter at zero, but the
    // hard active timeout still breaks the deadlock.
    router.receive_sia_reply(2, kPrefix, true);
    clock.advance_to(101);
    router.tick();
    CHECK(router.stats().sia_neighbor_resets == 1);
    CHECK(router.route(kPrefix)->state == RouteState::PASSIVE);
    CHECK(router.route(kPrefix)->reply_bitmap == 0);
}

} // namespace

int main() {
    try {
        test_local_feasible_successor_switch();
        test_non_feasible_alternate_goes_active();
        test_primary_metric_increase_selects_feasible_successor();
        test_query_from_successor_split_horizon();
        test_successor_metric_improvement_is_advertised();
        test_multihop_diffusion_and_loop_free_result();
        test_simulator_local_feasible_successor_switch();
        test_active_second_failure_is_deferred();
        test_simulator_active_second_failure();
        test_sia_probe_reset_and_recovery();
        test_sia_query_keeps_active_route_unresolved();
        test_simulator_sia_reset_and_recovery();
        test_sia_total_timeout();
        std::cout << "all DUAL tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "unexpected exception: " << error.what() << '\n';
        return 1;
    }
}
