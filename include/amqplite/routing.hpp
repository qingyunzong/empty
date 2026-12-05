#ifndef AMQPLITE_ROUTING_HPP
#define AMQPLITE_ROUTING_HPP

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "amqplite/types.hpp"

namespace amqplite {

enum class ExchangeType : uint8_t {
    kDirect = 1,
    kFanout = 2,
    kTopic = 3,
    kHeaders = 4,
};

ExchangeType parse_exchange_type(const std::string& name);
const char* exchange_type_name(ExchangeType type);

// Routing key words are dot-separated; "*" and "#" only have wildcard
// meaning inside topic binding keys.
std::vector<std::string> split_words(const std::string& routing_key);

struct BindingSpec {
    std::string destination;          // queue name or exchange name (E2E)
    std::string routing_key;          // direct/topic key; ignored by fanout
    FieldTablePtr arguments;          // headers matching / x-match
};

struct ExchangeSpec {
    std::string name;
    ExchangeType type = ExchangeType::kDirect;
    std::string alternate_exchange;   // optional AE name
    bool durable = false;
};

struct RoutableMessage {
    std::string exchange;
    std::string routing_key;
    FieldTablePtr headers;
};

// Recursive-descent topic matcher over a word trie. Each (node, word-index)
// pair is evaluated at most once per lookup, so patterns such as "#.#"
// cannot trigger exponential backtracking.
class TopicTrie {
public:
    TopicTrie() = default;

    void insert(const std::vector<std::string>& pattern,
                const std::string& destination);
    void erase(const std::vector<std::string>& pattern,
               const std::string& destination);
    void clear() { root_ = Node{}; }
    bool empty() const { return root_.children.empty() && root_.destinations.empty(); }

    void match(const std::vector<std::string>& words,
               std::set<std::string>& out) const;

private:
    struct Node {
        std::map<std::string, std::unique_ptr<Node>> children;
        std::set<std::string> destinations;
    };

    void match_rec(const Node& node, std::size_t word_index,
                   const std::vector<std::string>& words,
                   std::set<std::string>& out,
                   std::set<std::pair<const Node*, std::size_t>>& visited)
        const;

    Node root_;
};

// Pure routing topology: exchanges, queues and bindings including E2E.
class Router {
public:
    Router();
    Error declare_exchange(const ExchangeSpec& spec);
    Error delete_exchange(const std::string& name);
    Error declare_queue(const std::string& name);
    Error delete_queue(const std::string& name);

    Error bind_queue(const std::string& exchange, const std::string& queue,
                     const std::string& routing_key,
                     FieldTablePtr arguments = nullptr);
    Error bind_exchange(const std::string& source,
                        const std::string& destination_exchange,
                        const std::string& routing_key,
                        FieldTablePtr arguments = nullptr);
    Error unbind(const std::string& source, const std::string& destination,
                 const std::string& routing_key,
                 FieldTablePtr arguments = nullptr);

    bool exchange_exists(const std::string& name) const;
    bool queue_exists(const std::string& name) const;

    // Returns the deduplicated set of queue names reached. Exchange cycles
    // are pruned via a per-publish visited-exchange set.
    std::set<std::string> route(const RoutableMessage& msg) const;

    // Test/inspection helper: destinations bound directly on an exchange.
    std::set<std::string> direct_matches(
        const std::string& exchange, const std::string& routing_key,
        const FieldTable* headers) const;

private:
    struct Binding {
        std::string source;
        std::string destination;
        std::string routing_key;
        FieldTablePtr arguments;
        bool destination_is_exchange = false;
    };

    struct ExchangeState {
        ExchangeSpec spec;
        std::vector<Binding> bindings;
        TopicTrie topic_trie;
    };

    bool headers_match(const FieldTable* message_headers,
                       const FieldTable& binding_args) const;
    std::set<std::string> match_one(const ExchangeState& ex,
                                    const RoutableMessage& msg) const;
    void route_rec(const std::string& exchange_name,
                   const RoutableMessage& msg,
                   std::set<std::string>& queues,
                   std::set<std::string>& visited_exchanges) const;
    void add_binding(ExchangeState& ex, const Binding& b);
    void remove_binding(ExchangeState& ex, const Binding& candidate);

    std::map<std::string, ExchangeState> exchanges_;
    std::set<std::string> queues_;
};

}  // namespace amqplite

#endif  // AMQPLITE_ROUTING_HPP
