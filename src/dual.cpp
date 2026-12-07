#include "eigrp/dual.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace eigrp {
namespace {

Metric add_metric(Metric left, Metric right) {
    if (left == kUnreachable || right == kUnreachable) {
        return kUnreachable;
    }
    if (left > kUnreachable - right) {
        return kUnreachable;
    }
    const Metric result = left + right;
    return result == kUnreachable ? kUnreachable - 1 : result;
}

TimePoint normalised_timer(TimePoint value, TimePoint fallback) {
    return value == 0 ? fallback : value;
}

TimePoint add_time(TimePoint left, TimePoint right) {
    const TimePoint limit = std::numeric_limits<TimePoint>::max();
    return right > limit - left ? limit : left + right;
}

} // namespace

struct DualRouter::Impl {
    struct Adjacency {
        Metric link_metric = 1;
        bool up = true;
        std::uint32_t slot = 0;
    };

    struct NeighborState {
        bool up = true;
        bool has_advertisement = false;
        Metric ad = kUnreachable;
        Metric cd = kUnreachable;
        bool reply_pending = false;
        bool sia_probe_outstanding = false;
        std::uint8_t consecutive_sia_probes = 0;
        TimePoint next_sia_probe = 0;
        bool advertisement_valid = false;
        Metric last_advertised = kUnreachable;
    };

    struct Route {
        PrefixId prefix = 0;
        RouteState state = RouteState::PASSIVE;
        QueryOrigin origin = QueryOrigin::LOCAL_ORIGIN;
        Metric fd = kUnreachable;
        std::optional<RouterId> successor;
        bool local_route = false;
        Metric local_metric = kUnreachable;
        TimePoint active_since = 0;
        std::optional<RouterId> active_old_successor;
        std::optional<RouterId> reply_origin;
        std::set<RouterId> deferred_replies;
        std::uint64_t reply_bitmap = 0;
        std::map<RouterId, NeighborState> neighbors;
    };

    Impl(RouterId router_id, VirtualClock& virtual_clock, DualConfig cfg)
        : id(router_id), clock(&virtual_clock), config(cfg) {
        config.active_timer = std::max<TimePoint>(config.active_timer, 2);
        config.sia_interval =
            normalised_timer(config.sia_interval, config.active_timer / 2);
        if (config.sia_interval == 0) {
            config.sia_interval = 1;
        }
        config.active_timeout = normalised_timer(
            config.active_timeout, add_time(config.active_timer,
                                            config.active_timer));
        if (config.active_timeout < config.sia_interval) {
            config.active_timeout = config.sia_interval;
        }
        if (config.max_sia_queries == 0) {
            config.max_sia_queries = 1;
        }
    }

    RouterId id;
    VirtualClock* clock;
    DualConfig config;
    std::map<RouterId, Adjacency> adjacencies;
    std::map<PrefixId, Route> routes;
    std::vector<RoutingMessage> outbox;
    std::vector<SiaResetEvent> sia_resets;
    DualStats stats;
    std::function<void(const SiaResetEvent&)> reset_callback;
    std::uint32_t next_slot = 0;

    static std::uint64_t slot_bit(std::uint32_t slot) {
        return slot < 64 ? (std::uint64_t{1} << slot) : 0;
    }

    Metric current_distance(const Route& route) const {
        if (route.local_route && route.local_metric != kUnreachable) {
            return route.local_metric;
        }
        Metric best = kUnreachable;
        for (const auto& item : route.neighbors) {
            const NeighborState& neighbor = item.second;
            if (!neighbor.up || !neighbor.has_advertisement ||
                neighbor.ad == kUnreachable) {
                continue;
            }
            best = std::min(best, neighbor.cd);
        }
        return best;
    }

    std::optional<RouterId> best_neighbor(const Route& route,
                                          std::optional<RouterId> exclude = std::nullopt,
                                          bool feasible_only = false,
                                          Metric feasible_distance = kUnreachable) const {
        std::optional<RouterId> best_id;
        Metric best_cd = kUnreachable;
        for (const auto& item : route.neighbors) {
            const RouterId neighbor_id = item.first;
            const NeighborState& neighbor = item.second;
            if (!neighbor.up || !neighbor.has_advertisement ||
                neighbor.ad == kUnreachable) {
                continue;
            }
            if (exclude && *exclude == neighbor_id) {
                continue;
            }
            if (feasible_only && !(neighbor.ad < feasible_distance)) {
                continue;
            }
            if (neighbor.cd < best_cd ||
                (neighbor.cd == best_cd && (!best_id || neighbor_id < *best_id))) {
                best_cd = neighbor.cd;
                best_id = neighbor_id;
            }
        }
        return best_id;
    }

    bool is_feasible(const Route& route, RouterId neighbor_id,
                     Metric feasible_distance) const {
        auto found = route.neighbors.find(neighbor_id);
        if (found == route.neighbors.end()) {
            return false;
        }
        const NeighborState& neighbor = found->second;
        return neighbor.up && neighbor.has_advertisement &&
               neighbor.ad != kUnreachable &&
               neighbor.ad < feasible_distance;
    }

    void clear_pending(Route& route, RouterId neighbor_id) {
        auto found = route.neighbors.find(neighbor_id);
        if (found == route.neighbors.end()) {
            return;
        }
        NeighborState& neighbor = found->second;
        neighbor.reply_pending = false;
        neighbor.sia_probe_outstanding = false;
        neighbor.consecutive_sia_probes = 0;
        neighbor.next_sia_probe = 0;
        auto adjacency = adjacencies.find(neighbor_id);
        if (adjacency != adjacencies.end()) {
            route.reply_bitmap &= ~slot_bit(adjacency->second.slot);
        }
    }

    void clear_all_pending(Route& route) {
        route.reply_bitmap = 0;
        for (auto& item : route.neighbors) {
            NeighborState& neighbor = item.second;
            neighbor.reply_pending = false;
            neighbor.sia_probe_outstanding = false;
            neighbor.consecutive_sia_probes = 0;
            neighbor.next_sia_probe = 0;
        }
    }

    void set_pending(Route& route, RouterId neighbor_id) {
        auto found = route.neighbors.find(neighbor_id);
        if (found == route.neighbors.end() || !found->second.up) {
            return;
        }
        NeighborState& neighbor = found->second;
        neighbor.reply_pending = true;
        neighbor.sia_probe_outstanding = false;
        neighbor.consecutive_sia_probes = 0;
        neighbor.next_sia_probe = add_time(clock->now(), config.sia_interval);
        auto adjacency = adjacencies.find(neighbor_id);
        if (adjacency != adjacencies.end()) {
            route.reply_bitmap |= slot_bit(adjacency->second.slot);
        }
    }

    void emit(Route& route, MessageType type, RouterId destination,
              Metric distance, bool still_active = false) {
        auto adjacency = adjacencies.find(destination);
        if (adjacency == adjacencies.end() || !adjacency->second.up) {
            return;
        }
        RoutingMessage message;
        message.type = type;
        message.source = id;
        message.destination = destination;
        message.prefix = route.prefix;
        message.distance = distance;
        message.still_active = still_active;
        outbox.push_back(message);
    }

    void emit_update(Route& route, std::optional<RouterId> exclude = std::nullopt) {
        const Metric distance = current_distance(route);
        for (auto& item : route.neighbors) {
            RouterId neighbor_id = item.first;
            NeighborState& neighbor = item.second;
            if (!neighbor.up || (exclude && *exclude == neighbor_id)) {
                continue;
            }
            if (neighbor.advertisement_valid && neighbor.last_advertised == distance) {
                continue;
            }
            emit(route, MessageType::UPDATE, neighbor_id, distance);
            neighbor.advertisement_valid = true;
            neighbor.last_advertised = distance;
            ++stats.updates_sent;
        }
    }

    void emit_query(Route& route, RouterId destination, bool sia) {
        const Metric distance = current_distance(route);
        emit(route, sia ? MessageType::SIA_QUERY : MessageType::QUERY, destination,
             distance);
        if (sia) {
            ++stats.sia_queries_sent;
        } else {
            ++stats.queries_sent;
        }
    }

    void emit_reply(Route& route, RouterId destination) {
        emit(route, MessageType::REPLY, destination, current_distance(route));
        ++stats.replies_sent;
    }

    void emit_sia_reply(Route& route, RouterId destination, bool still_active) {
        emit(route, MessageType::SIA_REPLY, destination, current_distance(route),
             still_active);
        ++stats.sia_replies_sent;
    }

    void note_metric_increase(Route& route) {
        if (route.state != RouteState::ACTIVE) {
            return;
        }
        if (route.origin == QueryOrigin::LOCAL_ORIGIN) {
            route.origin = QueryOrigin::METRIC_INCREASE_DURING_ACTIVE;
        } else if (route.origin == QueryOrigin::SUCCESSOR_QUERY) {
            route.origin = QueryOrigin::SUCCESSOR_CHANGE_DURING_ACTIVE;
        }
    }

    void note_query_from_successor(Route& route) {
        if (route.state != RouteState::ACTIVE) {
            return;
        }
        if (route.origin == QueryOrigin::LOCAL_ORIGIN ||
            route.origin == QueryOrigin::SUCCESSOR_QUERY ||
            route.origin == QueryOrigin::SUCCESSOR_CHANGE_DURING_ACTIVE) {
            route.origin = QueryOrigin::SUCCESSOR_CHANGE_DURING_ACTIVE;
        }
    }

    void begin_active(Route& route, QueryOrigin origin,
                      std::optional<RouterId> reply_origin = std::nullopt) {
        if (route.state == RouteState::ACTIVE) {
            return;
        }

        route.active_old_successor = route.successor;
        route.state = RouteState::ACTIVE;
        route.origin = origin;
        route.active_since = clock->now();
        route.fd = current_distance(route);
        route.successor.reset();
        route.reply_origin = reply_origin;
        route.deferred_replies.clear();
        clear_all_pending(route);
        ++stats.active_transitions;

        for (const auto& item : route.neighbors) {
            RouterId neighbor_id = item.first;
            if (!item.second.up) {
                continue;
            }
            // RFC 7868 FSM step (3): split horizon excludes the successor
            // that originated the QUERY.
            if (origin == QueryOrigin::SUCCESSOR_QUERY && reply_origin &&
                *reply_origin == neighbor_id) {
                continue;
            }
            set_pending(route, neighbor_id);
            emit_query(route, neighbor_id, false);
        }

        if (route.reply_bitmap == 0) {
            finish_active(route);
        }
    }

    void finish_active(Route& route) {
        if (route.state != RouteState::ACTIVE) {
            return;
        }

        const std::optional<RouterId> excluded_origin = route.reply_origin;
        std::optional<RouterId> next_hop =
            best_neighbor(route, excluded_origin);
        route.successor = next_hop;
        route.fd = next_hop ? route.neighbors[*next_hop].cd : kUnreachable;
        route.state = RouteState::PASSIVE;
        route.origin = QueryOrigin::LOCAL_ORIGIN;
        route.active_since = 0;
        route.active_old_successor.reset();
        clear_all_pending(route);

        std::vector<RouterId> replies;
        replies.insert(replies.end(), route.deferred_replies.begin(),
                       route.deferred_replies.end());
        if (route.reply_origin) {
            replies.push_back(*route.reply_origin);
        }
        route.reply_origin.reset();
        route.deferred_replies.clear();

        emit_update(route, excluded_origin);
        for (RouterId destination : replies) {
            emit_reply(route, destination);
        }
    }

    bool switch_to_feasible(Route& route, Metric feasible_distance,
                            std::optional<RouterId> exclude,
                            std::optional<RouterId> reply_destination = std::nullopt) {
        auto replacement = best_neighbor(route, exclude, true, feasible_distance);
        if (!replacement) {
            return false;
        }

        route.successor = replacement;
        route.fd = route.neighbors[*replacement].cd;
        route.state = RouteState::PASSIVE;
        route.origin = QueryOrigin::LOCAL_ORIGIN;
        clear_all_pending(route);
        ++stats.local_feasible_switches;

        emit_update(route, reply_destination);
        if (reply_destination) {
            emit_reply(route, *reply_destination);
        }
        return true;
    }

    Route& ensure_route(PrefixId prefix) {
        auto found = routes.find(prefix);
        if (found != routes.end()) {
            return found->second;
        }

        Route route;
        route.prefix = prefix;
        for (const auto& item : adjacencies) {
            NeighborState neighbor;
            neighbor.up = item.second.up;
            route.neighbors.emplace(item.first, neighbor);
        }
        auto inserted = routes.emplace(prefix, std::move(route));
        return inserted.first->second;
    }

    bool route_successor_worsened(const Route& route, RouterId neighbor_id,
                                  const NeighborState& before) const {
        if (!route.successor || *route.successor != neighbor_id) {
            return false;
        }
        auto found = route.neighbors.find(neighbor_id);
        if (found == route.neighbors.end()) {
            return false;
        }
        const NeighborState& after = found->second;
        if (!before.has_advertisement) {
            return false;
        }
        if (!after.up || !after.has_advertisement || after.ad == kUnreachable) {
            return true;
        }
        return after.ad > before.ad || after.cd > before.cd;
    }

    void handle_passive_update(Route& route, RouterId neighbor_id,
                                 const NeighborState& before,
                                 bool from_query) {
        if (route.local_route) {
            return;
        }

        const bool successor_affected =
            route_successor_worsened(route, neighbor_id, before);
        if (successor_affected) {
            const Metric old_fd = route.fd;
            const std::optional<RouterId> old_successor = route.successor;
            const std::optional<RouterId> reply_to =
                from_query ? std::optional<RouterId>(neighbor_id) : std::nullopt;
            (void)old_fd;
            if (!switch_to_feasible(route, old_fd, old_successor, reply_to)) {
                begin_active(route,
                             from_query ? QueryOrigin::SUCCESSOR_QUERY
                                        : QueryOrigin::LOCAL_ORIGIN,
                             reply_to);
            }
            return;
        }

        if (from_query) {
            // A query from a non-successor does not disturb a valid path.
            // Recompute only to notice an improved alternate.
            const auto best = best_neighbor(route);
            if (best && (!route.successor || route.neighbors[*best].cd <
                                              route.neighbors[*route.successor].cd)) {
                route.successor = best;
                route.fd = route.neighbors[*best].cd;
            } else if (best && !route.successor) {
                route.successor = best;
                route.fd = route.neighbors[*best].cd;
            }
            emit_reply(route, neighbor_id);
            emit_update(route, neighbor_id);
            return;
        }

        Metric old_distance = kUnreachable;
        if (route.successor) {
            if (*route.successor == neighbor_id) {
                old_distance =
                    before.has_advertisement ? before.cd : kUnreachable;
            } else {
                old_distance = route.neighbors[*route.successor].cd;
            }
        }
        const auto best = best_neighbor(route);
        const Metric new_distance = best ? route.neighbors[*best].cd : kUnreachable;

        const bool switches_to_different =
            best && route.successor && *best != *route.successor &&
            is_feasible(route, *best, route.fd);
        if (best && (!route.successor ||
                     new_distance < old_distance ||
                     switches_to_different)) {
            route.successor = best;
            route.fd = new_distance;
            emit_update(route, neighbor_id);
        } else if (!best && route.successor) {
            route.successor.reset();
            route.fd = kUnreachable;
            emit_update(route, neighbor_id);
        } else if (best && route.successor && *best == *route.successor) {
            route.fd = new_distance;
            if (new_distance != old_distance) {
                emit_update(route, neighbor_id);
            }
        }
    }

    void apply_active_metric_event(Route& route, RouterId neighbor_id,
                                   const NeighborState& before,
                                   bool from_query, bool is_reply) {
        auto found = route.neighbors.find(neighbor_id);
        if (found == route.neighbors.end()) {
            return;
        }
        const NeighborState& after = found->second;
        const bool increased =
            before.has_advertisement &&
            (!after.has_advertisement || after.ad == kUnreachable ||
             after.ad > before.ad || after.cd > before.cd);

        if (increased) {
            note_metric_increase(route);
        }
        if (from_query && route.active_old_successor &&
            *route.active_old_successor == neighbor_id) {
            note_query_from_successor(route);
        }

        if (is_reply ||
            (increased && before.reply_pending && route.active_old_successor &&
             *route.active_old_successor == neighbor_id)) {
            clear_pending(route, neighbor_id);
        }
        if (route.reply_bitmap == 0) {
            finish_active(route);
        }
    }

    void apply_received_metric(Route& route, RouterId neighbor_id, Metric ad,
                               bool from_query, bool is_reply,
                               bool apply_policy = true) {
        auto inserted = route.neighbors.find(neighbor_id);
        if (inserted == route.neighbors.end()) {
            NeighborState neighbor;
            auto adjacency = adjacencies.find(neighbor_id);
            neighbor.up = adjacency != adjacencies.end() && adjacency->second.up;
            auto result = route.neighbors.emplace(neighbor_id, neighbor);
            inserted = result.first;
        }

        NeighborState& neighbor = inserted->second;
        const NeighborState before = neighbor;
        neighbor.up = true;
        neighbor.has_advertisement = true;
        neighbor.ad = ad;
        neighbor.cd = add_metric(adjacency_metric(neighbor_id), ad);

        if (!apply_policy) {
            return;
        }
        if (route.state == RouteState::ACTIVE) {
            apply_active_metric_event(route, neighbor_id, before, from_query,
                                      is_reply);
        } else {
            handle_passive_update(route, neighbor_id, before, from_query);
        }
    }

    Metric adjacency_metric(RouterId neighbor_id) const {
        auto adjacency = adjacencies.find(neighbor_id);
        return adjacency == adjacencies.end() ? 1 : adjacency->second.link_metric;
    }

    void handle_link_change(Route& route, RouterId neighbor_id,
                            Metric old_link_metric, Metric new_link_metric) {
        auto found = route.neighbors.find(neighbor_id);
        if (found == route.neighbors.end()) {
            return;
        }
        NeighborState& neighbor = found->second;
        if (neighbor.has_advertisement && neighbor.ad != kUnreachable) {
            neighbor.cd = add_metric(new_link_metric, neighbor.ad);
        } else {
            neighbor.cd = kUnreachable;
        }

        if (route.state == RouteState::ACTIVE) {
            if (new_link_metric > old_link_metric) {
                note_metric_increase(route);
                if (route.active_old_successor &&
                    *route.active_old_successor == neighbor_id &&
                    neighbor.reply_pending) {
                    clear_pending(route, neighbor_id);
                    if (route.reply_bitmap == 0) {
                        finish_active(route);
                    }
                }
            }
            return;
        }

        if (route.local_route) {
            return;
        }

        const bool successor_affected =
            route.successor && *route.successor == neighbor_id &&
            new_link_metric > old_link_metric;
        if (successor_affected) {
            const Metric old_fd = route.fd;
            const std::optional<RouterId> old_successor = route.successor;
            if (!switch_to_feasible(route, old_fd, old_successor)) {
                begin_active(route, QueryOrigin::LOCAL_ORIGIN);
            }
            return;
        }

        if (route.successor && *route.successor == neighbor_id) {
            // A link-cost decrease is a normal metric improvement.
            route.fd = neighbor.cd;
            emit_update(route);
            return;
        }

        auto best = best_neighbor(route);
        if (best && !route.local_route) {
            const Metric new_distance = route.neighbors[*best].cd;
            if (!route.successor ||
                new_distance < route.neighbors[*route.successor].cd ||
                (*best != *route.successor &&
                 is_feasible(route, *best, route.fd))) {
                route.successor = best;
                route.fd = new_distance;
                emit_update(route);
            }
        }
    }

    void apply_neighbor_down(RouterId neighbor_id, bool finish_routes) {
        auto adjacency = adjacencies.find(neighbor_id);
        if (adjacency != adjacencies.end()) {
            adjacency->second.up = false;
        }

        for (auto& route_item : routes) {
            Route& route = route_item.second;
            auto found = route.neighbors.find(neighbor_id);
            if (found == route.neighbors.end()) {
                continue;
            }
            NeighborState& neighbor = found->second;
            neighbor.up = false;
            neighbor.has_advertisement = false;
            neighbor.ad = kUnreachable;
            neighbor.cd = kUnreachable;
            neighbor.advertisement_valid = false;
            neighbor.last_advertised = kUnreachable;
            clear_pending(route, neighbor_id);

            if (route.state == RouteState::ACTIVE) {
                note_metric_increase(route);
                if (route.active_old_successor &&
                    *route.active_old_successor == neighbor_id) {
                    // RFC 7868 treats a failed successor while ACTIVE as an
                    // implicit REPLY from that successor.
                    clear_pending(route, neighbor_id);
                }
            } else if (!route.local_route && route.successor &&
                       *route.successor == neighbor_id) {
                const Metric old_fd = route.fd;
                const std::optional<RouterId> old_successor = route.successor;
                if (!switch_to_feasible(route, old_fd, old_successor)) {
                    begin_active(route, QueryOrigin::LOCAL_ORIGIN);
                }
            }
        }

        if (finish_routes) {
            finish_all_active();
        }
    }

    void finish_all_active() {
        for (auto& item : routes) {
            Route& route = item.second;
            if (route.state == RouteState::ACTIVE && route.reply_bitmap == 0) {
                finish_active(route);
            }
        }
    }

    void reset_sia_neighbor(RouterId neighbor_id, PrefixId triggering_prefix) {
        ++stats.sia_neighbor_resets;
        apply_neighbor_down(neighbor_id, false);

        SiaResetEvent event;
        event.neighbor = neighbor_id;
        event.prefix = triggering_prefix;
        event.time = clock->now();
        sia_resets.push_back(event);
        if (reset_callback) {
            reset_callback(event);
        }
    }

    void tick(TimePoint at) {
        struct PendingReset {
            RouterId neighbor;
            PrefixId prefix;
        };
        std::vector<PendingReset> resets;

        for (auto& route_item : routes) {
            Route& route = route_item.second;
            if (route.state != RouteState::ACTIVE) {
                continue;
            }

            const TimePoint active_deadline =
                add_time(route.active_since, config.active_timeout);
            const bool total_expired = at >= active_deadline;

            for (auto& neighbor_item : route.neighbors) {
                RouterId neighbor_id = neighbor_item.first;
                NeighborState& neighbor = neighbor_item.second;
                if (!neighbor.reply_pending) {
                    continue;
                }
                if (total_expired) {
                    resets.push_back({neighbor_id, route.prefix});
                    continue;
                }
                while (neighbor.consecutive_sia_probes <
                           config.max_sia_queries &&
                       at >= neighbor.next_sia_probe) {
                    neighbor.sia_probe_outstanding = true;
                    emit_query(route, neighbor_id, true);
                    ++neighbor.consecutive_sia_probes;
                    neighbor.next_sia_probe =
                        add_time(neighbor.next_sia_probe, config.sia_interval);
                    if (neighbor.consecutive_sia_probes >=
                        config.max_sia_queries) {
                        resets.push_back({neighbor_id, route.prefix});
                        break;
                    }
                }
            }
        }

        std::set<RouterId> reset_ids;
        for (const PendingReset& reset : resets) {
            reset_ids.insert(reset.neighbor);
        }
        for (RouterId neighbor_id : reset_ids) {
            PrefixId trigger = 0;
            for (const PendingReset& reset : resets) {
                if (reset.neighbor == neighbor_id) {
                    trigger = reset.prefix;
                    break;
                }
            }
            reset_sia_neighbor(neighbor_id, trigger);
        }
        finish_all_active();
    }

    std::optional<TimePoint> next_deadline() const {
        std::optional<TimePoint> deadline;
        for (const auto& route_item : routes) {
            const Route& route = route_item.second;
            if (route.state != RouteState::ACTIVE) {
                continue;
            }
            const TimePoint total =
                add_time(route.active_since, config.active_timeout);
            deadline = deadline ? std::min(*deadline, total) : total;
            for (const auto& neighbor_item : route.neighbors) {
                const NeighborState& neighbor = neighbor_item.second;
                if (!neighbor.reply_pending) {
                    continue;
                }
                TimePoint candidate = total;
                if (neighbor.consecutive_sia_probes <
                    config.max_sia_queries) {
                    candidate = std::min(candidate, neighbor.next_sia_probe);
                }
                deadline = deadline ? std::min(*deadline, candidate) : candidate;
            }
        }
        return deadline;
    }

    RouteSnapshot snapshot(const Route& route) const {
        RouteSnapshot result;
        result.prefix = route.prefix;
        result.state = route.state;
        result.origin = route.origin;
        result.fd = route.fd;
        result.computed_distance = current_distance(route);
        result.successor = route.successor;
        result.local_route = route.local_route;
        result.local_metric = route.local_metric;
        result.reply_bitmap = route.reply_bitmap;
        result.active_since = route.active_since;
        result.pending_replies = 0;
        for (const auto& item : route.neighbors) {
            const NeighborState& neighbor = item.second;
            TopologyEntry entry;
            entry.neighbor = item.first;
            auto adjacency = adjacencies.find(item.first);
            entry.reply_slot =
                adjacency == adjacencies.end() ? 0 : adjacency->second.slot;
            entry.ad = neighbor.ad;
            entry.cd = neighbor.cd;
            entry.has_advertisement = neighbor.has_advertisement;
            entry.adjacency_up = neighbor.up;
            entry.reply_pending = neighbor.reply_pending;
            entry.sia_probe_outstanding = neighbor.sia_probe_outstanding;
            entry.consecutive_sia_probes = neighbor.consecutive_sia_probes;
            result.topology.push_back(entry);
            if (neighbor.reply_pending) {
                ++result.pending_replies;
            }
        }
        return result;
    }

    void record_query_reply_obligation(Route& route, RouterId from) {
        if (route.reply_origin && *route.reply_origin == from) {
            return;
        }
        route.deferred_replies.insert(from);
    }
};

DualRouter::DualRouter(RouterId id, VirtualClock& clock, DualConfig config)
    : impl_(std::make_unique<Impl>(id, clock, config)) {}

DualRouter::~DualRouter() = default;
DualRouter::DualRouter(DualRouter&&) noexcept = default;
DualRouter& DualRouter::operator=(DualRouter&&) noexcept = default;

RouterId DualRouter::id() const noexcept { return impl_->id; }

const DualConfig& DualRouter::config() const noexcept { return impl_->config; }

VirtualClock& DualRouter::clock() noexcept { return *impl_->clock; }

const VirtualClock& DualRouter::clock() const noexcept { return *impl_->clock; }

bool DualRouter::add_neighbor(RouterId neighbor, Metric metric) {
    auto found = impl_->adjacencies.find(neighbor);
    if (found != impl_->adjacencies.end()) {
        found->second.link_metric = metric;
        found->second.up = true;
        for (auto& route_item : impl_->routes) {
            auto& state = route_item.second.neighbors[neighbor];
            state.up = true;
            state.advertisement_valid = false;
        }
        return true;
    }
    if (impl_->next_slot >= 64) {
        return false;
    }

    Impl::Adjacency adjacency;
    adjacency.link_metric = metric;
    adjacency.up = true;
    adjacency.slot = impl_->next_slot++;
    impl_->adjacencies.emplace(neighbor, adjacency);
    for (auto& route_item : impl_->routes) {
        Impl::NeighborState state;
        state.up = true;
        route_item.second.neighbors.emplace(neighbor, state);
    }
    return true;
}

bool DualRouter::remove_neighbor(RouterId neighbor) {
    auto adjacency = impl_->adjacencies.find(neighbor);
    if (adjacency == impl_->adjacencies.end()) {
        return false;
    }
    impl_->apply_neighbor_down(neighbor, true);
    impl_->adjacencies.erase(neighbor);
    for (auto& route_item : impl_->routes) {
        route_item.second.neighbors.erase(neighbor);
    }
    return true;
}

bool DualRouter::set_link_metric(RouterId neighbor, Metric metric) {
    auto adjacency = impl_->adjacencies.find(neighbor);
    if (adjacency == impl_->adjacencies.end()) {
        return false;
    }
    if (metric == kUnreachable) {
        return set_neighbor_up(neighbor, false);
    }
    const Metric old_metric = adjacency->second.link_metric;
    adjacency->second.link_metric = metric;
    for (auto& route_item : impl_->routes) {
        impl_->handle_link_change(route_item.second, neighbor, old_metric, metric);
    }
    return true;
}

bool DualRouter::set_neighbor_up(RouterId neighbor, bool up) {
    auto adjacency = impl_->adjacencies.find(neighbor);
    if (adjacency == impl_->adjacencies.end()) {
        return false;
    }
    if (adjacency->second.up == up) {
        return true;
    }
    if (up) {
        adjacency->second.up = true;
        for (auto& route_item : impl_->routes) {
            auto found = route_item.second.neighbors.find(neighbor);
            if (found != route_item.second.neighbors.end()) {
                found->second.up = true;
                found->second.advertisement_valid = false;
            }
        }
        advertise_to(neighbor);
    } else {
        impl_->apply_neighbor_down(neighbor, true);
    }
    return true;
}

bool DualRouter::is_neighbor_up(RouterId neighbor) const {
    auto found = impl_->adjacencies.find(neighbor);
    return found != impl_->adjacencies.end() && found->second.up;
}

Metric DualRouter::link_metric(RouterId neighbor) const {
    auto found = impl_->adjacencies.find(neighbor);
    return found == impl_->adjacencies.end() ? kUnreachable
                                             : found->second.link_metric;
}

void DualRouter::neighbor_link_down(RouterId neighbor) {
    (void)set_neighbor_up(neighbor, false);
}

void DualRouter::neighbor_link_up(RouterId neighbor, Metric metric) {
    auto found = impl_->adjacencies.find(neighbor);
    if (found == impl_->adjacencies.end()) {
        if (!add_neighbor(neighbor, metric)) {
            return;
        }
        advertise_to(neighbor);
        return;
    }
    found->second.link_metric = metric;
    if (!found->second.up) {
        (void)set_neighbor_up(neighbor, true);
    } else {
        advertise_to(neighbor);
    }
}

void DualRouter::advertise_to(RouterId neighbor) {
    auto adjacency = impl_->adjacencies.find(neighbor);
    if (adjacency == impl_->adjacencies.end() || !adjacency->second.up) {
        return;
    }
    for (auto& route_item : impl_->routes) {
        auto found = route_item.second.neighbors.find(neighbor);
        if (found == route_item.second.neighbors.end() || !found->second.up) {
            continue;
        }
        found->second.advertisement_valid = false;
        impl_->emit(route_item.second, MessageType::UPDATE, neighbor,
                    impl_->current_distance(route_item.second));
        found->second.advertisement_valid = true;
        found->second.last_advertised =
            impl_->current_distance(route_item.second);
        ++impl_->stats.updates_sent;
    }
}

void DualRouter::originate(PrefixId prefix, Metric local_metric) {
    auto& route = impl_->ensure_route(prefix);
    route.local_route = true;
    route.local_metric = local_metric;
    route.fd = local_metric;
    route.successor.reset();
    if (route.state == RouteState::ACTIVE) {
        route.state = RouteState::PASSIVE;
        route.origin = QueryOrigin::LOCAL_ORIGIN;
        route.reply_origin.reset();
        route.deferred_replies.clear();
        impl_->clear_all_pending(route);
    }
    impl_->emit_update(route);
}

void DualRouter::withdraw(PrefixId prefix) {
    auto found = impl_->routes.find(prefix);
    if (found == impl_->routes.end() || !found->second.local_route) {
        return;
    }
    Impl::Route& route = found->second;
    const Metric old_fd = route.fd;
    route.local_route = false;
    route.local_metric = kUnreachable;
    route.fd = old_fd;
    route.successor.reset();
    if (impl_->switch_to_feasible(route, old_fd, std::nullopt)) {
        return;
    }
    if (impl_->best_neighbor(route) || !route.neighbors.empty()) {
        impl_->begin_active(route, QueryOrigin::LOCAL_ORIGIN);
    } else {
        route.fd = kUnreachable;
        impl_->emit_update(route);
    }
}

void DualRouter::set_local_metric(PrefixId prefix, Metric local_metric) {
    auto found = impl_->routes.find(prefix);
    if (found == impl_->routes.end() || !found->second.local_route) {
        originate(prefix, local_metric);
        return;
    }
    found->second.local_metric = local_metric;
    found->second.fd = local_metric;
    impl_->emit_update(found->second);
}

void DualRouter::receive(const RoutingMessage& message) {
    RouterId from = message.source;
    switch (message.type) {
    case MessageType::UPDATE:
        receive_update(from, message.prefix, message.distance);
        break;
    case MessageType::QUERY:
        receive_query(from, message.prefix, message.distance);
        break;
    case MessageType::REPLY:
        receive_reply(from, message.prefix, message.distance);
        break;
    case MessageType::SIA_QUERY:
        receive_sia_query(from, message.prefix, message.distance);
        break;
    case MessageType::SIA_REPLY:
        receive_sia_reply(from, message.prefix, message.still_active,
                          message.distance);
        break;
    }
}

void DualRouter::receive_update(RouterId from, PrefixId prefix, Metric ad) {
    auto& route = impl_->ensure_route(prefix);
    impl_->apply_received_metric(route, from, ad, false, false);
}

void DualRouter::receive_query(RouterId from, PrefixId prefix, Metric ad) {
    auto& route = impl_->ensure_route(prefix);
    // QUERY packets carry topology information in RFC 7868.  kUnreachable
    // means the sender has no remaining path, so stale AD/CD must be cleared.
    impl_->apply_received_metric(route, from, ad, true, false, false);

    if (route.local_route) {
        impl_->emit_reply(route, from);
        return;
    }

    if (route.state == RouteState::ACTIVE) {
        if (route.active_old_successor &&
            *route.active_old_successor == from) {
            impl_->note_query_from_successor(route);
        }
        impl_->record_query_reply_obligation(route, from);
        return;
    }

    const bool from_successor =
        route.successor && *route.successor == from;
    if (from_successor) {
        const Metric old_fd = route.fd;
        const std::optional<RouterId> old_successor = route.successor;
        if (impl_->switch_to_feasible(route, old_fd, old_successor, from)) {
            return;
        }
        impl_->begin_active(route, QueryOrigin::SUCCESSOR_QUERY, from);
        return;
    }

    // A QUERY from a non-successor is answered with the current successor
    // information; no diffusing computation is needed.
    const auto best = impl_->best_neighbor(route);
    if (best &&
        (!route.successor ||
         route.neighbors[*best].cd < route.neighbors[*route.successor].cd ||
         (*best != *route.successor &&
          impl_->is_feasible(route, *best, route.fd)))) {
        route.successor = best;
        route.fd = route.neighbors[*best].cd;
    }
    impl_->emit_reply(route, from);
    impl_->emit_update(route, from);
}

void DualRouter::receive_reply(RouterId from, PrefixId prefix, Metric ad) {
    auto& route = impl_->ensure_route(prefix);
    impl_->apply_received_metric(route, from, ad, false, true);
}

void DualRouter::receive_sia_query(RouterId from, PrefixId prefix, Metric ad) {
    auto& route = impl_->ensure_route(prefix);
    if (ad != kUnreachable) {
        impl_->apply_received_metric(route, from, ad, true, false, false);
    }
    if (route.state == RouteState::ACTIVE) {
        impl_->emit_sia_reply(route, from, true);
    } else {
        impl_->emit_reply(route, from);
    }
}

void DualRouter::receive_sia_reply(RouterId from, PrefixId prefix,
                                   bool still_active, Metric ad) {
    auto& route = impl_->ensure_route(prefix);
    if (ad != kUnreachable) {
        impl_->apply_received_metric(route, from, ad, false, false);
    }
    if (route.state != RouteState::ACTIVE) {
        return;
    }

    auto found = route.neighbors.find(from);
    if (found == route.neighbors.end() || !found->second.reply_pending) {
        return;
    }
    Impl::NeighborState& neighbor = found->second;
    neighbor.sia_probe_outstanding = false;
    if (still_active) {
        neighbor.consecutive_sia_probes = 0;
        neighbor.next_sia_probe =
            add_time(clock().now(), impl_->config.sia_interval);
        return;
    }

    neighbor.reply_pending = false;
    auto adjacency = impl_->adjacencies.find(from);
    if (adjacency != impl_->adjacencies.end()) {
            route.reply_bitmap &= ~Impl::slot_bit(adjacency->second.slot);
    }
    if (route.reply_bitmap == 0) {
        impl_->finish_active(route);
    }
}

void DualRouter::tick() { impl_->tick(clock().now()); }

void DualRouter::tick(TimePoint at) {
    impl_->clock->advance_to(at);
    impl_->tick(impl_->clock->now());
}

std::optional<TimePoint> DualRouter::next_deadline() const {
    return impl_->next_deadline();
}

const std::vector<RoutingMessage>& DualRouter::outbox() const noexcept {
    return impl_->outbox;
}

std::vector<RoutingMessage> DualRouter::take_outbox() {
    std::vector<RoutingMessage> result = std::move(impl_->outbox);
    impl_->outbox.clear();
    return result;
}

void DualRouter::clear_outbox() { impl_->outbox.clear(); }

std::vector<SiaResetEvent> DualRouter::take_sia_resets() {
    std::vector<SiaResetEvent> result = std::move(impl_->sia_resets);
    impl_->sia_resets.clear();
    return result;
}

std::optional<RouteSnapshot> DualRouter::route(PrefixId prefix) const {
    auto found = impl_->routes.find(prefix);
    if (found == impl_->routes.end()) {
        return std::nullopt;
    }
    return impl_->snapshot(found->second);
}

std::vector<RouteSnapshot> DualRouter::routes() const {
    std::vector<RouteSnapshot> result;
    result.reserve(impl_->routes.size());
    for (const auto& item : impl_->routes) {
        result.push_back(impl_->snapshot(item.second));
    }
    return result;
}

Metric DualRouter::route_distance(PrefixId prefix) const {
    auto found = impl_->routes.find(prefix);
    return found == impl_->routes.end() ? kUnreachable
                                        : impl_->current_distance(found->second);
}

std::uint64_t DualRouter::reply_bitmap(PrefixId prefix) const {
    auto found = impl_->routes.find(prefix);
    return found == impl_->routes.end() ? 0 : found->second.reply_bitmap;
}

const DualStats& DualRouter::stats() const noexcept { return impl_->stats; }

void DualRouter::set_sia_reset_callback(
    std::function<void(const SiaResetEvent&)> callback) {
    impl_->reset_callback = std::move(callback);
}

} // namespace eigrp
