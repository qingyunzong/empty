#pragma once

#include "eigrp/virtual_clock.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

namespace eigrp {

using RouterId = std::uint32_t;
using PrefixId = std::uint32_t;
using Metric = std::uint64_t;

inline constexpr Metric kUnreachable = std::numeric_limits<Metric>::max();
inline constexpr Metric kInfiniteMetric = kUnreachable;

enum class RouteState : std::uint8_t {
    PASSIVE = 0,
    ACTIVE = 1,
    Passive = PASSIVE,
    Active = ACTIVE,
};

// RFC 7868, Section 3.5: the QUERY origin flag.
enum class QueryOrigin : std::uint8_t {
    METRIC_INCREASE_DURING_ACTIVE = 0,
    LOCAL_ORIGIN = 1,
    SUCCESSOR_CHANGE_DURING_ACTIVE = 2,
    SUCCESSOR_QUERY = 3,

    MetricIncreaseDuringActive = METRIC_INCREASE_DURING_ACTIVE,
    LocalOrigin = LOCAL_ORIGIN,
    SuccessorChangeDuringActive = SUCCESSOR_CHANGE_DURING_ACTIVE,
    SuccessorQuery = SUCCESSOR_QUERY,
};

enum class MessageType : std::uint8_t {
    UPDATE = 0,
    QUERY = 1,
    REPLY = 2,
    SIA_QUERY = 3,
    SIA_REPLY = 4,

    Update = UPDATE,
    Query = QUERY,
    Reply = REPLY,
    SiaQuery = SIA_QUERY,
    SiaReply = SIA_REPLY,
};

struct DualConfig {
    // The SIA probe cadence is active_timer / 2.  active_timeout is a hard
    // cap on a route's active lifetime (defaults to 2 * active_timer) and
    // catches peers that answer SIA probes but never send the actual REPLY.
    TimePoint active_timer = 3000;
    TimePoint sia_interval = 0;
    TimePoint active_timeout = 0;
    std::uint8_t max_sia_queries = 3;
};

struct RoutingMessage {
    MessageType type = MessageType::UPDATE;
    RouterId source = 0;
    RouterId destination = 0;
    PrefixId prefix = 0;
    // Advertised distance for UPDATE/REPLY and the sender's current metric in
    // QUERY/SIA_QUERY packets.
    Metric distance = kUnreachable;
    // Used only by SIA_REPLY.  A true value means the peer is still ACTIVE.
    bool still_active = false;
};

// A read-only view of one neighbor topology entry.  ad and cd are the
// advertised distance and the locally computed distance respectively.
struct TopologyEntry {
    RouterId neighbor = 0;
    std::uint32_t reply_slot = 0;
    Metric ad = kUnreachable;
    Metric cd = kUnreachable;
    bool has_advertisement = false;
    bool adjacency_up = false;
    bool reply_pending = false;
    bool sia_probe_outstanding = false;
    std::uint8_t consecutive_sia_probes = 0;
};

struct RouteSnapshot {
    PrefixId prefix = 0;
    RouteState state = RouteState::PASSIVE;
    QueryOrigin origin = QueryOrigin::LOCAL_ORIGIN;
    Metric fd = kUnreachable;
    Metric computed_distance = kUnreachable;
    std::optional<RouterId> successor;
    bool local_route = false;
    Metric local_metric = kUnreachable;
    std::uint64_t reply_bitmap = 0;
    std::size_t pending_replies = 0;
    TimePoint active_since = 0;
    std::vector<TopologyEntry> topology;
};

struct SiaResetEvent {
    RouterId neighbor = 0;
    PrefixId prefix = 0;
    TimePoint time = 0;
};

struct DualStats {
    std::uint64_t updates_sent = 0;
    std::uint64_t queries_sent = 0;
    std::uint64_t replies_sent = 0;
    std::uint64_t sia_queries_sent = 0;
    std::uint64_t sia_replies_sent = 0;
    std::uint64_t active_transitions = 0;
    std::uint64_t local_feasible_switches = 0;
    std::uint64_t sia_neighbor_resets = 0;
};

class DualRouter {
public:
    DualRouter(RouterId id, VirtualClock& clock, DualConfig config = {});
    ~DualRouter();

    DualRouter(const DualRouter&) = delete;
    DualRouter& operator=(const DualRouter&) = delete;
    DualRouter(DualRouter&&) noexcept;
    DualRouter& operator=(DualRouter&&) noexcept;

    RouterId id() const noexcept;
    const DualConfig& config() const noexcept;
    VirtualClock& clock() noexcept;
    const VirtualClock& clock() const noexcept;

    // Adjacency management.  link_metric is the local cost of the edge to
    // this neighbor; CD is recomputed as link_metric + AD.
    bool add_neighbor(RouterId neighbor, Metric link_metric = 1);
    bool remove_neighbor(RouterId neighbor);
    bool set_link_metric(RouterId neighbor, Metric link_metric);
    bool set_neighbor_up(RouterId neighbor, bool up);
    bool is_neighbor_up(RouterId neighbor) const;
    Metric link_metric(RouterId neighbor) const;

    // Convenience aliases used by link-state simulators.
    void neighbor_link_down(RouterId neighbor);
    void neighbor_link_up(RouterId neighbor, Metric link_metric = 1);
    void advertise_to(RouterId neighbor);

    // Locally originated (connected/external) destinations.
    void originate(PrefixId prefix, Metric local_metric = 0);
    void withdraw(PrefixId prefix);
    void set_local_metric(PrefixId prefix, Metric local_metric);

    // Inbound DUAL packets.  receive() dispatches using message.type.
    void receive(const RoutingMessage& message);
    void receive_update(RouterId from, PrefixId prefix, Metric advertised_distance);
    void receive_query(RouterId from, PrefixId prefix, Metric advertised_distance = kUnreachable);
    void receive_reply(RouterId from, PrefixId prefix, Metric advertised_distance);
    void receive_sia_query(RouterId from, PrefixId prefix, Metric advertised_distance = kUnreachable);
    void receive_sia_reply(RouterId from, PrefixId prefix, bool still_active, Metric advertised_distance = kUnreachable);

    // Timer processing.  tick() uses clock().now(); tick(at) is provided for
    // simulators that keep their own event scheduler.
    void tick();
    void tick(TimePoint at);
    std::optional<TimePoint> next_deadline() const;

    // Outbound packets are buffered so that the engine remains independent
    // of any particular sockets/event-loop implementation.
    const std::vector<RoutingMessage>& outbox() const noexcept;
    std::vector<RoutingMessage> take_outbox();
    void clear_outbox();

    std::vector<SiaResetEvent> take_sia_resets();

    std::optional<RouteSnapshot> route(PrefixId prefix) const;
    std::vector<RouteSnapshot> routes() const;
    Metric route_distance(PrefixId prefix) const;
    std::uint64_t reply_bitmap(PrefixId prefix) const;

    const DualStats& stats() const noexcept;

    // Called whenever a neighbor is reset because a prefix stayed SIA.  An
    // embedding can use this to tear down the adjacency at the transport
    // layer.  The engine itself already marks the adjacency down.
    void set_sia_reset_callback(std::function<void(const SiaResetEvent&)> callback);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

using DualEngine = DualRouter;

} // namespace eigrp
