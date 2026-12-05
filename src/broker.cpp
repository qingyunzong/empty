#include "amqplite/broker.hpp"

#include <algorithm>
#include <stdexcept>

namespace amqplite {

const char* dead_letter_reason_name(DeadLetterReason reason) {
    switch (reason) {
        case DeadLetterReason::kRejected:
            return "rejected";
        case DeadLetterReason::kMaxLen:
            return "maxlen";
        case DeadLetterReason::kExpired:
            return "expired";
    }
    return "rejected";
}

namespace {

bool parse_uint64(const std::string& s, uint64_t& out) {
    if (s.empty()) return false;
    try {
        std::size_t consumed = 0;
        unsigned long long v = std::stoull(s, &consumed, 10);
        if (consumed != s.size()) return false;
        out = static_cast<uint64_t>(v);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

}  // namespace

Error Broker::declare_queue(const std::string& name, QueueOptions options) {
    Error err = router_.declare_queue(name);
    if (err) return err;
    QueueState state;
    state.options = std::move(options);
    // Keep options if the queue was declared earlier.
    auto it = queues_.find(name);
    if (it != queues_.end()) {
        it->second.options = state.options;
    } else {
        queues_.emplace(name, std::move(state));
    }
    return Error{};
}

bool Broker::queue_exists(const std::string& name) const {
    return queues_.find(name) != queues_.end();
}

const QueueOptions& Broker::queue_options(const std::string& name) const {
    static const QueueOptions kDefault;
    auto it = queues_.find(name);
    return it == queues_.end() ? kDefault : it->second.options;
}

std::size_t Broker::queue_depth(const std::string& name) const {
    auto it = queues_.find(name);
    return it == queues_.end() ? 0 : it->second.messages.size();
}

std::shared_ptr<StoredMessage> Broker::peek(
    const std::string& queue) const {
    auto it = queues_.find(queue);
    if (it == queues_.end() || it->second.messages.empty()) return nullptr;
    return it->second.messages.front();
}

std::shared_ptr<StoredMessage> Broker::get(const std::string& queue) {
    auto it = queues_.find(queue);
    if (it == queues_.end() || it->second.messages.empty()) return nullptr;
    auto msg = it->second.messages.front();
    it->second.messages.pop_front();
    return msg;
}

std::shared_ptr<StoredMessage> Broker::copy_message(
    const StoredMessage& src, const std::string& queue_name) {
    (void)queue_name;
    auto out = std::make_shared<StoredMessage>();
    ++sequence_;
    out->id = src.id + "#" + std::to_string(sequence_);
    out->exchange = src.exchange;
    out->routing_key = src.routing_key;
    out->properties = src.properties;
    if (src.properties.headers) {
        out->properties.headers = src.properties.headers->clone();
    }
    out->body = src.body;
    out->enqueue_time_ms = now_ms_;
    out->auto_dl_visited = src.auto_dl_visited;
    out->redeliveries = src.redeliveries;
    return out;
}

void Broker::enqueue(const std::string& queue_name,
                     std::shared_ptr<StoredMessage> msg) {
    auto it = queues_.find(queue_name);
    if (it == queues_.end()) return;
    msg->enqueue_time_ms = now_ms_;
    it->second.messages.push_back(std::move(msg));

    // Drop-head overflow policy: oldest messages are dead-lettered.
    const QueueOptions& opts = it->second.options;
    if (opts.max_length >= 0) {
        while (static_cast<int64_t>(it->second.messages.size()) >
               opts.max_length) {
            auto oldest = it->second.messages.front();
            it->second.messages.pop_front();
            dead_letter(queue_name, oldest, DeadLetterReason::kMaxLen, true);
        }
    }
}

bool Broker::is_expired(const StoredMessage& msg,
                        const QueueOptions& opts) const {
    uint64_t ttl = 0;
    bool has_ttl = false;
    if (opts.message_ttl_ms >= 0) {
        ttl = static_cast<uint64_t>(opts.message_ttl_ms);
        has_ttl = true;
    }
    if (!msg.properties.expiration.empty()) {
        uint64_t per_msg = 0;
        if (parse_uint64(msg.properties.expiration, per_msg)) {
            if (!has_ttl || per_msg < ttl) ttl = per_msg;
            has_ttl = true;
        }
    }
    if (!has_ttl) return false;
    uint64_t deadline = msg.enqueue_time_ms + ttl;
    return now_ms_ >= deadline;
}

void Broker::append_x_death(StoredMessage& msg,
                            const std::string& source_queue,
                            const QueueOptions& opts,
                            DeadLetterReason reason) {
    if (!msg.properties.headers) {
        msg.properties.headers = make_table();
    }
    FieldTable& headers = *msg.properties.headers;

    std::shared_ptr<FieldArray> x_death;
    if (FieldValue* existing = headers.find("x-death")) {
        x_death = std::get<std::shared_ptr<FieldArray>>(*existing);
    } else {
        x_death = std::make_shared<FieldArray>();
        headers.set("x-death", x_death);
    }

    const char* reason_name = dead_letter_reason_name(reason);
    for (FieldValue& entry_value : x_death->items) {
        auto entry = std::get<FieldTablePtr>(entry_value);
        const FieldValue* q = entry->find("queue");
        const FieldValue* r = entry->find("reason");
        if (q && r && *std::get_if<std::string>(q) == source_queue &&
            *std::get_if<std::string>(r) == reason_name) {
            FieldValue* count_value = entry->find("count");
            int32_t count = count_value
                                ? std::get<int32_t>(*count_value)
                                : 0;
            entry->set("count", static_cast<int32_t>(count + 1));
            FieldValue* time_value = entry->find("time");
            if (time_value) entry->set("time", now_ms_);
            return;
        }
    }

    // First dead-lettering of this message: record x-first-death-* fields.
    if (x_death->items.empty()) {
        headers.set("x-first-death-reason", std::string(reason_name));
        headers.set("x-first-death-queue", source_queue);
        headers.set("x-first-death-exchange",
                    std::string(opts.dead_letter_exchange));
    }

    auto entry = make_table();
    entry->set("queue", source_queue);
    entry->set("reason", std::string(reason_name));
    entry->set("time", now_ms_);
    entry->set("exchange", msg.exchange);
    auto routing_keys = std::make_shared<FieldArray>();
    routing_keys->items.push_back(FieldValue{msg.routing_key});
    entry->set("routing-keys", routing_keys);
    entry->set("count", static_cast<int32_t>(1));
    x_death->items.insert(x_death->items.begin(), entry);
}

Broker::DlResult Broker::dead_letter(const std::string& source_queue,
                                     std::shared_ptr<StoredMessage> msg,
                                     DeadLetterReason reason,
                                     bool automatic) {
    auto qit = queues_.find(source_queue);
    if (qit == queues_.end()) {
        ++total_discarded_;
        return DlResult::kNoDlx;
    }
    const QueueOptions& opts = qit->second.options;

    if (automatic) {
        if (msg->auto_dl_visited.count(source_queue) != 0) {
            // Automatic dead-letter cycle: the message already died in this
            // queue without a human reject in between. Drop it safely.
            ++total_discarded_;
            return DlResult::kCycleDiscarded;
        }
        msg->auto_dl_visited.insert(source_queue);
    } else {
        // A human reject breaks any previously tracked automatic cycle.
        msg->auto_dl_visited.clear();
        msg->auto_dl_visited.insert(source_queue);
    }

    append_x_death(*msg, source_queue, opts, reason);

    if (opts.dead_letter_exchange.empty()) {
        ++total_discarded_;
        return DlResult::kNoDlx;
    }

    const std::string& dl_routing_key =
        opts.dead_letter_routing_key.empty()
            ? msg->routing_key
            : opts.dead_letter_routing_key;
    RoutableMessage routed;
    routed.exchange = opts.dead_letter_exchange;
    routed.routing_key = dl_routing_key;
    routed.headers = msg->properties.headers;

    std::set<std::string> targets = router_.route(routed);
    if (targets.empty()) {
        ++total_discarded_;
        return DlResult::kUnroutable;
    }
    for (const std::string& target_queue : targets) {
        auto copy = copy_message(*msg, target_queue);
        enqueue(target_queue, copy);
    }
    return DlResult::kDelivered;
}

NackOutcome Broker::nack(
    const std::string& queue,
    const std::shared_ptr<StoredMessage>& msg, bool requeue) {
    auto it = queues_.find(queue);
    if (it == queues_.end() || !msg) {
        return NackOutcome::kAckedNoMessage;
    }
    if (requeue) {
        msg->redeliveries += 1;
        it->second.messages.push_back(msg);
        return NackOutcome::kRequeued;
    }
    DlResult result =
        dead_letter(queue, msg, DeadLetterReason::kRejected, false);
    switch (result) {
        case DlResult::kDelivered:
            return NackOutcome::kDeadLettered;
        case DlResult::kCycleDiscarded:
            return NackOutcome::kDiscardedCycle;
        case DlResult::kNoDlx:
        case DlResult::kUnroutable:
            return NackOutcome::kDiscardedNoDlx;
    }
    return NackOutcome::kDiscardedNoDlx;
}

TickReport Broker::tick() {
    TickReport report;
    for (auto& [name, state] : queues_) {
        while (!state.messages.empty()) {
            auto head = state.messages.front();
            if (!is_expired(*head, state.options)) break;
            state.messages.pop_front();
            ++report.expired;
            DlResult result =
                dead_letter(name, head, DeadLetterReason::kExpired, true);
            if (result == DlResult::kDelivered) {
                ++report.dead_lettered;
            } else {
                ++report.discarded;
            }
        }
    }
    return report;
}

PublishOutcome Broker::publish(
    const std::string& exchange, const std::string& routing_key,
    BasicProperties properties, const std::vector<uint8_t>& body) {
    RoutableMessage routed;
    routed.exchange = exchange;
    routed.routing_key = routing_key;
    routed.headers = properties.headers;

    std::set<std::string> targets = router_.route(routed);
    if (targets.empty()) return PublishOutcome::kUnroutable;

    StoredMessage seed;
    ++sequence_;
    seed.id = "m" + std::to_string(sequence_);
    seed.exchange = exchange;
    seed.routing_key = routing_key;
    seed.properties = std::move(properties);
    seed.body = body;

    for (const std::string& queue_name : targets) {
        auto copy = copy_message(seed, queue_name);
        enqueue(queue_name, copy);
    }
    return PublishOutcome::kRouted;
}

}  // namespace amqplite
