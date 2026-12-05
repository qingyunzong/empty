#ifndef AMQPLITE_BROKER_HPP
#define AMQPLITE_BROKER_HPP

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "amqplite/frame.hpp"
#include "amqplite/routing.hpp"
#include "amqplite/types.hpp"

namespace amqplite {

enum class DeadLetterReason : uint8_t {
    kRejected,       // nack/reject with requeue=false
    kMaxLen,         // queue overflow
    kExpired,        // queue head / message TTL
};

const char* dead_letter_reason_name(DeadLetterReason reason);

struct QueueOptions {
    int64_t max_length = -1;                 // x-max-length, -1 = unbounded
    int64_t message_ttl_ms = -1;             // x-message-ttl, -1 = disabled
    std::string dead_letter_exchange;        // x-dead-letter-exchange
    std::string dead_letter_routing_key;     // x-dead-letter-routing-key
};

struct StoredMessage {
    std::string id;                          // broker-assigned unique id
    std::string exchange;                    // publishing exchange
    std::string routing_key;
    BasicProperties properties;
    std::vector<uint8_t> body;
    uint64_t enqueue_time_ms = 0;
    // Automatic DL-cycle detection state: queues visited by this message
    // through machine-generated dead-lettering since the last human reject.
    std::set<std::string> auto_dl_visited;
    uint64_t redeliveries = 0;
};

enum class PublishOutcome : uint8_t {
    kRouted,
    kUnroutable,
    kRejectedOverflow,
};

enum class NackOutcome : uint8_t {
    kRequeued,
    kDeadLettered,
    kAckedNoMessage,
    kDiscardedNoDlx,
    kDiscardedCycle,
};

struct TickReport {
    std::size_t expired = 0;
    std::size_t dead_lettered = 0;
    std::size_t discarded = 0;
};

class Broker {
public:
    explicit Broker(uint64_t now_ms = 0) : now_ms_(now_ms) {}

    void set_clock(uint64_t now_ms) { now_ms_ = now_ms; }
    uint64_t clock() const { return now_ms_; }

    Router& router() { return router_; }
    const Router& router() const { return router_; }

    Error declare_queue(const std::string& name, QueueOptions options);
    std::size_t queue_depth(const std::string& name) const;
    bool queue_exists(const std::string& name) const;
    const QueueOptions& queue_options(const std::string& name) const;

    // Publishes an already-assembled message. Every target queue gets its
    // own deep copy so DL bookkeeping stays per-queue independent.
    PublishOutcome publish(const std::string& exchange,
                           const std::string& routing_key,
                           BasicProperties properties,
                           const std::vector<uint8_t>& body);

    // Pops the head message for inspection/consumption.
    std::shared_ptr<StoredMessage> get(const std::string& queue);

    // Consumer negative acknowledgement. requeue=true restores the message
    // to the tail; requeue=false triggers the DLX path (reason=rejected).
    NackOutcome nack(const std::string& queue,
                     const std::shared_ptr<StoredMessage>& msg,
                     bool requeue);

    // Expires TTL-dead head messages and runs the DLX path.
    TickReport tick();

    // Test/inspection helpers.
    std::shared_ptr<StoredMessage> peek(const std::string& queue) const;
    std::size_t total_discarded() const { return total_discarded_; }

private:
    struct QueueState {
        QueueOptions options;
        std::deque<std::shared_ptr<StoredMessage>> messages;
    };

    enum class DlResult : uint8_t {
        kDelivered,
        kNoDlx,
        kUnroutable,
        kCycleDiscarded,
    };

    std::shared_ptr<StoredMessage> copy_message(
        const StoredMessage& src, const std::string& queue_name);
    void enqueue(const std::string& queue_name,
                 std::shared_ptr<StoredMessage> msg);
    DlResult dead_letter(const std::string& source_queue,
                         std::shared_ptr<StoredMessage> msg,
                         DeadLetterReason reason, bool automatic);
    void append_x_death(StoredMessage& msg,
                        const std::string& source_queue,
                        const QueueOptions& opts,
                        DeadLetterReason reason);
    bool is_expired(const StoredMessage& msg,
                    const QueueOptions& opts) const;

    Router router_;
    std::map<std::string, QueueState> queues_;
    uint64_t now_ms_ = 0;
    uint64_t sequence_ = 0;
    std::size_t total_discarded_ = 0;
};

}  // namespace amqplite

#endif  // AMQPLITE_BROKER_HPP
