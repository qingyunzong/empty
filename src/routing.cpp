#include "amqplite/routing.hpp"

#include <algorithm>
#include <utility>

namespace amqplite {

ExchangeType parse_exchange_type(const std::string& name) {
    if (name == "fanout") return ExchangeType::kFanout;
    if (name == "topic") return ExchangeType::kTopic;
    if (name == "headers") return ExchangeType::kHeaders;
    return ExchangeType::kDirect;
}

const char* exchange_type_name(ExchangeType type) {
    switch (type) {
        case ExchangeType::kFanout:
            return "fanout";
        case ExchangeType::kTopic:
            return "topic";
        case ExchangeType::kHeaders:
            return "headers";
        case ExchangeType::kDirect:
            return "direct";
    }
    return "direct";
}

std::vector<std::string> split_words(const std::string& routing_key) {
    std::vector<std::string> words;
    std::size_t start = 0;
    while (true) {
        std::size_t dot = routing_key.find('.', start);
        if (dot == std::string::npos) {
            words.push_back(routing_key.substr(start));
            break;
        }
        words.push_back(routing_key.substr(start, dot - start));
        start = dot + 1;
    }
    return words;
}

void TopicTrie::insert(const std::vector<std::string>& pattern,
                       const std::string& destination) {
    Node* node = &root_;
    for (const std::string& word : pattern) {
        auto& child = node->children[word];
        if (!child) child = std::make_unique<Node>();
        node = child.get();
    }
    node->destinations.insert(destination);
}

void TopicTrie::erase(const std::vector<std::string>& pattern,
                      const std::string& destination) {
    std::vector<Node*> path;
    path.push_back(&root_);
    Node* node = &root_;
    for (const std::string& word : pattern) {
        auto it = node->children.find(word);
        if (it == node->children.end()) return;
        node = it->second.get();
        path.push_back(node);
    }
    node->destinations.erase(destination);
    for (std::size_t i = path.size() - 1; i > 0; --i) {
        Node* cur = path[i];
        if (!cur->destinations.empty() || !cur->children.empty()) break;
        Node* parent = path[i - 1];
        const std::string& word = pattern[i - 1];
        parent->children.erase(word);
    }
}

void TopicTrie::match(const std::vector<std::string>& words,
                      std::set<std::string>& out) const {
    std::set<std::pair<const Node*, std::size_t>> visited;
    match_rec(root_, 0, words, out, visited);
}

void TopicTrie::match_rec(
    const Node& node, std::size_t word_index,
    const std::vector<std::string>& words, std::set<std::string>& out,
    std::set<std::pair<const Node*, std::size_t>>& visited) const {
    if (!visited.insert(std::make_pair(&node, word_index)).second) return;

    if (word_index == words.size()) {
        out.insert(node.destinations.begin(), node.destinations.end());
    }

    // '#' matches zero or more words; each continuation depth is a distinct
    // memoized (node, index) state, so repeated hashes stay polynomial.
    auto hash_it = node.children.find("#");
    if (hash_it != node.children.end()) {
        for (std::size_t k = word_index; k <= words.size(); ++k) {
            match_rec(*hash_it->second, k, words, out, visited);
        }
    }

    if (word_index < words.size()) {
        auto exact = node.children.find(words[word_index]);
        if (exact != node.children.end()) {
            match_rec(*exact->second, word_index + 1, words, out, visited);
        }
        auto star = node.children.find("*");
        if (star != node.children.end()) {
            match_rec(*star->second, word_index + 1, words, out, visited);
        }
    }
}

namespace {

bool same_arguments(const FieldTablePtr& a, const FieldTablePtr& b) {
    if (!a || !b) return !a && !b;
    return FieldTable::Equal(*a, *b);
}

}  // namespace

Router::Router() {
    ExchangeSpec def;
    def.name = "";
    def.type = ExchangeType::kDirect;
    declare_exchange(def);
}

Error Router::declare_exchange(const ExchangeSpec& spec) {
    auto it = exchanges_.find(spec.name);
    if (it != exchanges_.end()) {
        if (it->second.spec.type != spec.type) {
            return Error{ErrorCode::kPreconditionFailed,
                         ErrorScope::kChannel, 0,
                         "exchange redeclared with different type"};
        }
        it->second.spec = spec;
        return Error{};
    }
    ExchangeState state;
    state.spec = spec;
    exchanges_.emplace(spec.name, std::move(state));
    return Error{};
}

Error Router::delete_exchange(const std::string& name) {
    if (name.empty()) {
        return Error{ErrorCode::kNotAllowed, ErrorScope::kChannel, 0,
                     "default exchange cannot be deleted"};
    }
    auto it = exchanges_.find(name);
    if (it == exchanges_.end()) {
        return Error{ErrorCode::kNotFound, ErrorScope::kChannel, 0,
                     "exchange not found"};
    }
    if (!it->second.bindings.empty()) {
        return Error{ErrorCode::kPreconditionFailed, ErrorScope::kChannel, 0,
                     "exchange still has bindings"};
    }
    for (auto& [other_name, other] : exchanges_) {
        (void)other_name;
        other.bindings.erase(
            std::remove_if(other.bindings.begin(), other.bindings.end(),
                           [&](const Binding& b) {
                               return b.destination == name &&
                                      b.destination_is_exchange;
                           }),
            other.bindings.end());
        if (other.spec.type == ExchangeType::kTopic) {
            other.topic_trie.clear();
            for (const Binding& b : other.bindings) {
                other.topic_trie.insert(split_words(b.routing_key),
                                        b.destination);
            }
        }
    }
    exchanges_.erase(it);
    return Error{};
}

Error Router::declare_queue(const std::string& name) {
    queues_.insert(name);
    return Error{};
}

Error Router::delete_queue(const std::string& name) {
    auto it = queues_.find(name);
    if (it == queues_.end()) {
        return Error{ErrorCode::kNotFound, ErrorScope::kChannel, 0,
                     "queue not found"};
    }
    queues_.erase(it);
    for (auto& [ex_name, ex] : exchanges_) {
        (void)ex_name;
        remove_binding(ex, Binding{ex.spec.name, name, "", nullptr, false});
    }
    return Error{};
}

bool Router::exchange_exists(const std::string& name) const {
    return exchanges_.find(name) != exchanges_.end();
}

bool Router::queue_exists(const std::string& name) const {
    return queues_.find(name) != queues_.end();
}

void Router::add_binding(ExchangeState& ex, const Binding& b) {
    for (const Binding& existing : ex.bindings) {
        if (existing.destination == b.destination &&
            existing.routing_key == b.routing_key &&
            existing.destination_is_exchange ==
                b.destination_is_exchange &&
            same_arguments(existing.arguments, b.arguments)) {
            return;
        }
    }
    ex.bindings.push_back(b);
    if (ex.spec.type == ExchangeType::kTopic) {
        ex.topic_trie.insert(split_words(b.routing_key), b.destination);
    }
}

void Router::remove_binding(ExchangeState& ex, const Binding& candidate) {
    auto it = std::find_if(
        ex.bindings.begin(), ex.bindings.end(), [&](const Binding& b) {
            return b.destination == candidate.destination &&
                   (candidate.routing_key.empty() ||
                    b.routing_key == candidate.routing_key) &&
                   same_arguments(b.arguments, candidate.arguments);
        });
    if (it == ex.bindings.end()) return;
    if (ex.spec.type == ExchangeType::kTopic) {
        ex.topic_trie.erase(split_words(it->routing_key), it->destination);
    }
    ex.bindings.erase(it);
}

Error Router::bind_queue(const std::string& exchange,
                         const std::string& queue,
                         const std::string& routing_key,
                         FieldTablePtr arguments) {
    auto ex_it = exchanges_.find(exchange);
    if (ex_it == exchanges_.end()) {
        return Error{ErrorCode::kNotFound, ErrorScope::kChannel, 0,
                     "exchange not found"};
    }
    if (!queue_exists(queue)) {
        return Error{ErrorCode::kNotFound, ErrorScope::kChannel, 0,
                     "queue not found"};
    }
    add_binding(ex_it->second,
                Binding{exchange, queue, routing_key, std::move(arguments),
                        false});
    return Error{};
}

Error Router::bind_exchange(const std::string& source,
                            const std::string& destination_exchange,
                            const std::string& routing_key,
                            FieldTablePtr arguments) {
    if (source == destination_exchange) {
        return Error{ErrorCode::kPreconditionFailed, ErrorScope::kChannel, 0,
                     "refusing self-referential E2E binding"};
    }
    auto src = exchanges_.find(source);
    auto dst = exchanges_.find(destination_exchange);
    if (src == exchanges_.end() || dst == exchanges_.end()) {
        return Error{ErrorCode::kNotFound, ErrorScope::kChannel, 0,
                     "exchange not found"};
    }
    // Reject any binding that introduces a directed cycle.
    std::set<std::string> seen;
    std::vector<std::string> stack{destination_exchange};
    while (!stack.empty()) {
        std::string cur = stack.back();
        stack.pop_back();
        if (cur == source) {
            return Error{ErrorCode::kPreconditionFailed,
                         ErrorScope::kChannel, 0,
                         "refusing E2E binding that creates a cycle"};
        }
        if (!seen.insert(cur).second) continue;
        auto it = exchanges_.find(cur);
        if (it == exchanges_.end()) continue;
        for (const Binding& b : it->second.bindings) {
            if (b.destination_is_exchange) stack.push_back(b.destination);
        }
    }
    add_binding(src->second,
                Binding{source, destination_exchange, routing_key,
                        std::move(arguments), true});
    return Error{};
}

Error Router::unbind(const std::string& source,
                     const std::string& destination,
                     const std::string& routing_key,
                     FieldTablePtr arguments) {
    auto it = exchanges_.find(source);
    if (it == exchanges_.end()) {
        return Error{ErrorCode::kNotFound, ErrorScope::kChannel, 0,
                     "exchange not found"};
    }
    remove_binding(it->second,
                   Binding{source, destination, routing_key,
                           std::move(arguments), false});
    return Error{};
}

bool Router::headers_match(const FieldTable* message_headers,
                           const FieldTable& binding_args) const {
    bool any_mode = false;
    if (const FieldValue* xm = binding_args.find("x-match")) {
        if (const auto* mode = std::get_if<std::string>(xm)) {
            any_mode = (*mode == "any");
        }
    }
    std::size_t comparable = 0;
    std::size_t matched = 0;
    for (const auto& [key, wanted] : binding_args) {
        if (key.rfind("x-", 0) == 0) continue;
        ++comparable;
        if (!message_headers) continue;
        const FieldValue* actual = message_headers->find(key);
        if (actual && FieldTable::EqualValue(*actual, wanted)) ++matched;
    }
    if (any_mode) return matched > 0;
    return comparable == 0 || matched == comparable;
}

std::set<std::string> Router::match_one(const ExchangeState& ex,
                                        const RoutableMessage& msg) const {
    std::set<std::string> destinations;
    switch (ex.spec.type) {
        case ExchangeType::kFanout:
            for (const Binding& b : ex.bindings) {
                destinations.insert(b.destination);
            }
            break;
        case ExchangeType::kDirect:
            for (const Binding& b : ex.bindings) {
                if (b.routing_key == msg.routing_key) {
                    destinations.insert(b.destination);
                }
            }
            break;
        case ExchangeType::kTopic:
            ex.topic_trie.match(split_words(msg.routing_key), destinations);
            break;
        case ExchangeType::kHeaders:
            for (const Binding& b : ex.bindings) {
                if (headers_match(msg.headers.get(),
                                  b.arguments ? *b.arguments
                                              : FieldTable{})) {
                    destinations.insert(b.destination);
                }
            }
            break;
    }
    return destinations;
}

std::set<std::string> Router::direct_matches(
    const std::string& exchange, const std::string& routing_key,
    const FieldTable* headers) const {
    auto it = exchanges_.find(exchange);
    if (it == exchanges_.end()) return {};
    RoutableMessage msg{exchange, routing_key, nullptr};
    if (headers) {
        msg.headers = std::make_shared<FieldTable>(*headers);
    }
    return match_one(it->second, msg);
}

std::set<std::string> Router::route(const RoutableMessage& msg) const {
    std::set<std::string> queues;
    std::set<std::string> visited;
    route_rec(msg.exchange, msg, queues, visited);
    return queues;
}

void Router::route_rec(const std::string& exchange_name,
                       const RoutableMessage& msg,
                       std::set<std::string>& queues,
                       std::set<std::string>& visited_exchanges) const {
    auto it = exchanges_.find(exchange_name);
    if (it == exchanges_.end()) return;
    if (!visited_exchanges.insert(exchange_name).second) return;

    const ExchangeState& ex = it->second;
    std::set<std::string> destinations = match_one(ex, msg);

    std::size_t queues_before = queues.size();
    for (const std::string& dest : destinations) {
        auto queue_it = queues_.find(dest);
        if (queue_it != queues_.end()) {
            queues.insert(dest);  // global dedup across all paths
            continue;
        }
        route_rec(dest, msg, queues, visited_exchanges);
    }

    // Alternate exchange: only when this exchange produced no queue at all.
    if (queues.size() == queues_before && !ex.spec.alternate_exchange.empty()) {
        route_rec(ex.spec.alternate_exchange, msg, queues,
                  visited_exchanges);
    }
}

}  // namespace amqplite
