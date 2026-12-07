#include "eigrp/simulator.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace eigrp {
namespace {

struct LinkKey {
    RouterId first = 0;
    RouterId second = 0;

    bool operator<(const LinkKey& other) const {
        if (first != other.first) {
            return first < other.first;
        }
        return second < other.second;
    }
};

LinkKey make_link_key(RouterId a, RouterId b) {
    return a < b ? LinkKey{a, b} : LinkKey{b, a};
}

} // namespace

struct NetworkSimulator::Impl {
    struct Link {
        Metric metric = 1;
        TimePoint delay = 1;
        bool carrier_up = true;
        bool adjacency_up = true;
    };

    struct Delivery {
        TimePoint at = 0;
        std::uint64_t sequence = 0;
        RouterId from = 0;
        RouterId to = 0;
        RoutingMessage message;
    };

    struct DeliveryOrder {
        bool operator()(const Delivery& left, const Delivery& right) const {
            if (left.at != right.at) {
                return left.at > right.at;
            }
            return left.sequence > right.sequence;
        }
    };

    Impl(DualConfig cfg, TimePoint delay, TimePoint start)
        : config(cfg), default_delay(delay), virtual_clock(start) {}

    DualConfig config;
    TimePoint default_delay;
    VirtualClock virtual_clock;
    std::map<RouterId, std::unique_ptr<DualRouter>> routers;
    std::map<LinkKey, Link> links;
    std::set<RouterId> silent;
    std::priority_queue<Delivery, std::vector<Delivery>, DeliveryOrder> queue;
    std::uint64_t next_sequence = 0;
    RouterId next_router_id = 1;
    SimulationStats stats;

    DualRouter& router_ref(RouterId id) {
        auto found = routers.find(id);
        if (found == routers.end()) {
            throw std::out_of_range("unknown router id");
        }
        return *found->second;
    }

    const DualRouter& router_cref(RouterId id) const {
        auto found = routers.find(id);
        if (found == routers.end()) {
            throw std::out_of_range("unknown router id");
        }
        return *found->second;
    }

    Link* link_ref(RouterId a, RouterId b) {
        auto found = links.find(make_link_key(a, b));
        return found == links.end() ? nullptr : &found->second;
    }

    const Link* link_cref(RouterId a, RouterId b) const {
        auto found = links.find(make_link_key(a, b));
        return found == links.end() ? nullptr : &found->second;
    }

    void schedule(Delivery delivery) {
        delivery.sequence = next_sequence++;
        queue.push(std::move(delivery));
    }

    void handle_sia_reset(RouterId resetting_router, const SiaResetEvent& event) {
        Link* link = link_ref(resetting_router, event.neighbor);
        if (!link || !link->adjacency_up) {
            return;
        }
        link->adjacency_up = false;
        ++stats.adjacency_resets;
        // The resetting router has already marked its own side down.  Bring
        // the peer's side down through the normal link-failure path.
        router_ref(event.neighbor).neighbor_link_down(resetting_router);
        drain_router(event.neighbor);
    }

    void drain_router(RouterId id) {
        auto found = routers.find(id);
        if (found == routers.end()) {
            return;
        }
        std::vector<RoutingMessage> packets = found->second->take_outbox();
        for (const RoutingMessage& packet : packets) {
            if (silent.count(packet.source)) {
                ++stats.messages_dropped;
                continue;
            }
            Link* link = link_ref(packet.source, packet.destination);
            if (!link || !link->carrier_up || !link->adjacency_up) {
                ++stats.messages_dropped;
                continue;
            }
            Delivery delivery;
            delivery.at = virtual_clock.now() + link->delay;
            delivery.from = packet.source;
            delivery.to = packet.destination;
            delivery.message = packet;
            schedule(std::move(delivery));
        }

        std::vector<SiaResetEvent> resets = found->second->take_sia_resets();
        for (const SiaResetEvent& event : resets) {
            handle_sia_reset(id, event);
        }
    }

    void deliver_due(TimePoint now, std::size_t& work) {
        while (!queue.empty() && queue.top().at <= now) {
            Delivery delivery = queue.top();
            queue.pop();
            ++work;
            const Link* link = link_cref(delivery.from, delivery.to);
            if (!link || !link->carrier_up || !link->adjacency_up ||
                silent.count(delivery.from)) {
                ++stats.messages_dropped;
                continue;
            }
            router_ref(delivery.to).receive(delivery.message);
            ++stats.messages_delivered;
            drain_router(delivery.to);
        }
    }

    void run_timers(TimePoint now, std::size_t& work) {
        std::vector<RouterId> due;
        for (const auto& item : routers) {
            const auto deadline = item.second->next_deadline();
            if (deadline && *deadline <= now) {
                due.push_back(item.first);
            }
        }
        for (RouterId id : due) {
            ++work;
            router_ref(id).tick(now);
            drain_router(id);
        }
    }

    std::optional<TimePoint> next_event_time() const {
        std::optional<TimePoint> next;
        if (!queue.empty()) {
            next = queue.top().at;
        }
        for (const auto& item : routers) {
            const auto deadline = item.second->next_deadline();
            if (deadline) {
                next = next ? std::min(*next, *deadline) : *deadline;
            }
        }
        return next;
    }

    void process_until(TimePoint target, std::size_t max_work) {
        std::size_t work = 0;
        while (work < max_work) {
            const auto next = next_event_time();
            if (!next || *next > target) {
                break;
            }
            virtual_clock.advance_to(std::max(virtual_clock.now(), *next));
            const TimePoint now = virtual_clock.now();
            deliver_due(now, work);
            run_timers(now, work);
        }
        if (target != std::numeric_limits<TimePoint>::max()) {
            virtual_clock.advance_to(std::max(virtual_clock.now(), target));
        }
    }
};

NetworkSimulator::NetworkSimulator(DualConfig config,
                                   TimePoint propagation_delay,
                                   TimePoint start_time)
    : impl_(std::make_unique<Impl>(config, propagation_delay, start_time)) {}

NetworkSimulator::~NetworkSimulator() = default;
NetworkSimulator::NetworkSimulator(NetworkSimulator&&) noexcept = default;
NetworkSimulator& NetworkSimulator::operator=(NetworkSimulator&&) noexcept =
    default;

RouterId NetworkSimulator::add_router() {
    RouterId id = impl_->next_router_id;
    while (impl_->routers.find(id) != impl_->routers.end()) {
        ++id;
    }
    impl_->next_router_id = id + 1;
    add_router(id);
    return id;
}

bool NetworkSimulator::add_router(RouterId id) {
    if (impl_->routers.find(id) != impl_->routers.end()) {
        return false;
    }
    impl_->routers.emplace(
        id, std::make_unique<DualRouter>(id, impl_->virtual_clock, impl_->config));
    if (id >= impl_->next_router_id) {
        impl_->next_router_id = id + 1;
    }
    return true;
}

bool NetworkSimulator::has_router(RouterId id) const {
    return impl_->routers.find(id) != impl_->routers.end();
}

DualRouter& NetworkSimulator::router(RouterId id) { return impl_->router_ref(id); }

const DualRouter& NetworkSimulator::router(RouterId id) const {
    return impl_->router_cref(id);
}

bool NetworkSimulator::add_link(RouterId a, RouterId b, Metric metric,
                                std::optional<TimePoint> delay) {
    if (a == b || !has_router(a) || !has_router(b)) {
        return false;
    }
    LinkKey key = make_link_key(a, b);
    auto found = impl_->links.find(key);
    if (found != impl_->links.end()) {
        const Metric old_metric = found->second.metric;
        found->second.metric = metric;
        found->second.delay = delay.value_or(impl_->default_delay);
        found->second.carrier_up = true;
        found->second.adjacency_up = true;
        if (old_metric != metric) {
            impl_->router_ref(a).set_link_metric(b, metric);
            impl_->router_ref(b).set_link_metric(a, metric);
        }
        if (!impl_->router_ref(a).is_neighbor_up(b)) {
            impl_->router_ref(a).neighbor_link_up(b, metric);
        } else {
            impl_->router_ref(a).advertise_to(b);
        }
        if (!impl_->router_ref(b).is_neighbor_up(a)) {
            impl_->router_ref(b).neighbor_link_up(a, metric);
        } else {
            impl_->router_ref(b).advertise_to(a);
        }
        impl_->drain_router(a);
        impl_->drain_router(b);
        return true;
    } else {
        Impl::Link link;
        link.metric = metric;
        link.delay = delay.value_or(impl_->default_delay);
        impl_->links.emplace(key, link);
    }

    impl_->router_ref(a).add_neighbor(b, metric);
    impl_->router_ref(b).add_neighbor(a, metric);
    impl_->router_ref(a).advertise_to(b);
    impl_->router_ref(b).advertise_to(a);
    impl_->drain_router(a);
    impl_->drain_router(b);
    return true;
}

bool NetworkSimulator::set_link_metric(RouterId a, RouterId b, Metric metric) {
    if (!has_router(a) || !has_router(b)) {
        return false;
    }
    Impl::Link* link = impl_->link_ref(a, b);
    if (!link) {
        return false;
    }
    if (metric == kUnreachable) {
        return fail_link(a, b);
    }
    link->metric = metric;
    impl_->router_ref(a).set_link_metric(b, metric);
    impl_->router_ref(b).set_link_metric(a, metric);
    impl_->drain_router(a);
    impl_->drain_router(b);
    return true;
}

Metric NetworkSimulator::link_metric(RouterId a, RouterId b) const {
    const Impl::Link* link = impl_->link_cref(a, b);
    return link ? link->metric : kUnreachable;
}

bool NetworkSimulator::fail_link(RouterId a, RouterId b) {
    if (!has_router(a) || !has_router(b)) {
        return false;
    }
    Impl::Link* link = impl_->link_ref(a, b);
    if (!link) {
        return false;
    }
    link->carrier_up = false;
    link->adjacency_up = false;
    impl_->router_ref(a).neighbor_link_down(b);
    impl_->router_ref(b).neighbor_link_down(a);
    impl_->drain_router(a);
    impl_->drain_router(b);
    return true;
}

bool NetworkSimulator::restore_link(RouterId a, RouterId b) {
    if (!has_router(a) || !has_router(b)) {
        return false;
    }
    Impl::Link* link = impl_->link_ref(a, b);
    if (!link) {
        return false;
    }
    link->carrier_up = true;
    link->adjacency_up = true;
    impl_->router_ref(a).neighbor_link_up(b, link->metric);
    impl_->router_ref(b).neighbor_link_up(a, link->metric);
    impl_->drain_router(a);
    impl_->drain_router(b);
    return true;
}

bool NetworkSimulator::is_link_up(RouterId a, RouterId b) const {
    const Impl::Link* link = impl_->link_cref(a, b);
    return link && link->carrier_up && link->adjacency_up;
}

void NetworkSimulator::originate(RouterId router_id, PrefixId prefix,
                                 Metric local_metric) {
    impl_->router_ref(router_id).originate(prefix, local_metric);
    impl_->drain_router(router_id);
}

void NetworkSimulator::withdraw(RouterId router_id, PrefixId prefix) {
    impl_->router_ref(router_id).withdraw(prefix);
    impl_->drain_router(router_id);
}

void NetworkSimulator::set_router_silent(RouterId id, bool silent) {
    if (!has_router(id)) {
        return;
    }
    if (silent) {
        impl_->silent.insert(id);
    } else {
        impl_->silent.erase(id);
    }
}

bool NetworkSimulator::is_router_silent(RouterId id) const {
    return impl_->silent.count(id) != 0;
}

void NetworkSimulator::run_until_idle(std::size_t max_work_units) {
    impl_->process_until(std::numeric_limits<TimePoint>::max(),
                         max_work_units);
}

void NetworkSimulator::advance(TimePoint duration) {
    const TimePoint limit = std::numeric_limits<TimePoint>::max();
    advance_to(duration > limit - impl_->virtual_clock.now()
                   ? limit
                   : impl_->virtual_clock.now() + duration);
}

void NetworkSimulator::advance_to(TimePoint absolute_time) {
    impl_->process_until(absolute_time, 1'000'000);
}

bool NetworkSimulator::idle() const {
    return !impl_->next_event_time().has_value();
}

VirtualClock& NetworkSimulator::clock() noexcept { return impl_->virtual_clock; }

const VirtualClock& NetworkSimulator::clock() const noexcept {
    return impl_->virtual_clock;
}

std::size_t NetworkSimulator::queued_messages() const {
    return impl_->queue.size();
}

const SimulationStats& NetworkSimulator::stats() const noexcept {
    return impl_->stats;
}

} // namespace eigrp
