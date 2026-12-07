#include "profmerge/folded_stack.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <stdexcept>

namespace profmerge {

namespace {

constexpr char kUnitSep = '\x1f';

std::string unescape(const std::string& token);

std::string escapeToken(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char ch : raw) {
        if (ch == ';' || ch == '|' || ch == '\\') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    return out;
}

struct ParsedEntity {
    std::string function;
    std::string file;
    int line = 0;
};

ParsedEntity parseEntity(const std::string& token) {
    ParsedEntity entity;
    std::size_t bracket = token.find('[');
    if (bracket == std::string::npos) {
        entity.function = unescape(token);
        return entity;
    }
    if (token.empty() || token.back() != ']') {
        throw std::invalid_argument("malformed frame location in: " + token);
    }
    entity.function = unescape(token.substr(0, bracket));
    std::string location = token.substr(bracket + 1, token.size() - bracket - 2);
    std::size_t colon = location.rfind(':');
    if (colon == std::string::npos) {
        entity.file = unescape(location);
        return entity;
    }
    entity.file = unescape(location.substr(0, colon));
    try {
        entity.line = std::stoi(location.substr(colon + 1));
    } catch (const std::exception&) {
        throw std::invalid_argument("malformed line number in: " + token);
    }
    return entity;
}

// Splits at unescaped occurrences of delim. A backslash that escapes this
// delim is consumed; a backslash escaping any other character is retained so
// an inner split (frames ';' then entities '|') can still observe it.
std::vector<std::string> splitUnescaped(const std::string& line, char delim) {
    std::vector<std::string> parts;
    std::string current;
    bool escaped = false;
    for (char ch : line) {
        if (escaped) {
            if (ch != delim) {
                current.push_back('\\');
            }
            current.push_back(ch);
            escaped = false;
        } else if (ch == '\\') {
            escaped = true;
        } else if (ch == delim) {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    if (escaped) {
        throw std::invalid_argument("dangling escape in: " + line);
    }
    parts.push_back(current);
    return parts;
}

std::string unescape(const std::string& token) {
    std::string result;
    bool escaped = false;
    for (char ch : token) {
        if (escaped) {
            result.push_back(ch);
            escaped = false;
        } else if (ch == '\\') {
            escaped = true;
        } else {
            result.push_back(ch);
        }
    }
    if (escaped) {
        throw std::invalid_argument("dangling escape in: " + token);
    }
    return result;
}

}  // namespace

std::string ProfileTree::makeKey(const std::string& function,
                                 const std::string& file, int line) {
    std::string key;
    key.reserve(function.size() + file.size() + 16);
    key.append(function);
    key.push_back(kUnitSep);
    key.append(file);
    key.push_back(kUnitSep);
    key.append(std::to_string(line));
    return key;
}

ProfileTree::ProfileTree(InlineView view) : view_(view) {
    Node root;
    root.id = 0;
    root.parent = -1;
    root.depth = 0;
    root.function = "<root>";
    root.canonical_key = makeKey(root.function, "", 0);
    nodes_.push_back(std::move(root));
}

std::vector<ProfileTree::PathEntry> ProfileTree::expandView(
        const FoldedSample& sample) const {
    std::vector<PathEntry> path;
    for (const PhysicalFrame& frame : sample.frames) {
        if (view_ == InlineView::Expanded) {
            for (const PhysicalFrame::InlineFrame& inlined : frame.inline_frames) {
                path.push_back({inlined.function, inlined.file, inlined.line,
                                makeKey(inlined.function, inlined.file, inlined.line)});
            }
        }
        path.push_back({frame.function, frame.file, frame.line,
                        makeKey(frame.function, frame.file, frame.line)});
    }
    return path;
}

int ProfileTree::getOrCreate(int parent, const PathEntry& entry) {
    const Node& owner = nodes_.at(static_cast<std::size_t>(parent));
    auto found = owner.children.find(entry.key);
    if (found != owner.children.end()) {
        return found->second;
    }
    Node node;
    node.id = static_cast<int>(nodes_.size());
    node.parent = parent;
    node.depth = owner.depth + 1;
    node.function = entry.function;
    node.file = entry.file;
    node.line = entry.line;
    node.canonical_key = entry.key;
    int id = node.id;
    nodes_.push_back(std::move(node));
    nodes_.at(static_cast<std::size_t>(parent)).children.emplace(entry.key, id);
    return id;
}

bool ProfileTree::keyOnPath(int start_node, const std::string& key) const {
    int current = start_node;
    while (current > 0) {
        if (nodes_.at(static_cast<std::size_t>(current)).canonical_key == key) {
            return true;
        }
        current = nodes_.at(static_cast<std::size_t>(current)).parent;
    }
    return false;
}

void ProfileTree::addSample(const FoldedSample& sample) {
    if (!(sample.weight > 0.0)) {
        throw std::invalid_argument("sample weight must be positive");
    }
    std::vector<PathEntry> path = expandView(sample);
    if (path.empty()) {
        return;
    }

    nodes_[0].inclusive_weight += sample.weight;

    int current = 0;
    int deepest_first_occurrence = 0;
    std::string leaf_function;
    for (std::size_t i = 0; i < path.size(); ++i) {
        const PathEntry& entry = path[i];
        leaf_function = entry.function;
        bool recursive = keyOnPath(current, entry.key);
        int next = getOrCreate(current, entry);
        Node& node = nodes_.at(static_cast<std::size_t>(next));

        node.inclusive_weight += sample.weight;
        if (recursive) {
            node.recursive_occurrence = true;
            node.recursive_weight += sample.weight;
        } else {
            ++node.hit_count;
            deepest_first_occurrence = next;
        }
        current = next;
    }

    // Self time of a recursive re-entry leaf belongs to the deepest
    // first-occurrence node on the same sample path, which keeps total self
    // time conserved across the non-recursive part of the trie.
    Node& leaf = nodes_.at(static_cast<std::size_t>(deepest_first_occurrence));
    leaf.self_weight += sample.weight;
    if (leaf_function != leaf.function) {
        leaf.leaf_self_weight[leaf_function] += sample.weight;
    }
}

const ProfileTree::Node* ProfileTree::findChild(int parent,
                                   const std::string& canonical_key) const {
    const Node& owner = nodes_.at(static_cast<std::size_t>(parent));
    auto found = owner.children.find(canonical_key);
    if (found == owner.children.end()) {
        return nullptr;
    }
    return &nodes_.at(static_cast<std::size_t>(found->second));
}

InvariantReport ProfileTree::checkInvariants(double relative_eps) const {
    InvariantReport report;
    double conserved_self = 0.0;
    for (const Node& node : nodes_) {
        if (node.id != 0 && !node.recursive_occurrence) {
            conserved_self += node.self_weight;
        }
        double children_sum = 0.0;
        for (const auto& child : node.children) {
            const Node& child_node =
                    nodes_.at(static_cast<std::size_t>(child.second));
            if (!child_node.recursive_occurrence) {
                children_sum += child_node.inclusive_weight;
            }
        }
        double expected = node.self_weight + children_sum;
        double tolerance =
                relative_eps * std::max(1.0, std::fabs(expected));
        // For a non-recursive node, inclusive == self + sum(non-recursive
        // children inclusive): recursive subtrees divert their self time to
        // the deepest first-occurrence node and are never summed twice.
        // A recursive re-entry node is the target of a back-edge; its
        // recorded weight must simply contain the re-entry contribution.
        bool violated = node.recursive_occurrence
                ? node.inclusive_weight < expected - tolerance ||
                          node.recursive_weight <= 0.0
                : std::fabs(expected - node.inclusive_weight) > tolerance;
        if (violated) {
            report.ok = false;
            report.violated_node = node.id;
            report.expected = expected;
            report.actual = node.inclusive_weight;
            report.tolerance = tolerance;
            return report;
        }
    }
    double root_tolerance =
            relative_eps * std::max(1.0, std::fabs(nodes_[0].inclusive_weight));
    if (std::fabs(conserved_self - nodes_[0].inclusive_weight) >
        root_tolerance) {
        report.ok = false;
        report.violated_node = 0;
        report.expected = nodes_[0].inclusive_weight;
        report.actual = conserved_self;
        report.tolerance = root_tolerance;
    }
    return report;
}

std::map<std::string, FunctionAggregate> ProfileTree::aggregateByFunction() const {
    std::map<std::string, FunctionAggregate> result;
    for (const Node& node : nodes_) {
        if (node.id == 0) {
            continue;
        }
        FunctionAggregate& aggregate = result[node.function];
        aggregate.function = node.function;
        if (!node.recursive_occurrence) {
            aggregate.inclusive_weight += node.inclusive_weight;
        }
        double own_self = node.self_weight;
        for (const auto& redirected : node.leaf_self_weight) {
            own_self -= redirected.second;
            result[redirected.first].function = redirected.first;
            result[redirected.first].self_weight += redirected.second;
        }
        aggregate.self_weight += own_self;
        aggregate.recursive_weight += node.recursive_weight;
        aggregate.recursive = aggregate.recursive || node.recursive_occurrence;
        if (!node.recursive_occurrence) {
            aggregate.hit_count += node.hit_count;
        }
    }
    return result;
}

namespace {

std::string buildPath(const ProfileTree& tree, int node_id) {
    const ProfileTree::Node& node = tree.node(node_id);
    if (node.parent <= 0) {
        return escapeToken(node.function);
    }
    std::ostringstream stream;
    stream << buildPath(tree, node.parent) << ';' << escapeToken(node.function);
    return stream.str();
}

}  // namespace

std::unordered_map<std::string, double> ProfileTree::flatInclusiveWeights() const {
    std::unordered_map<std::string, double> weights;
    for (const Node& node : nodes_) {
        // Recursive re-entries are omitted to keep total proportions
        // conserved; their weight stays on the first occurrence path.
        if (node.id == 0 || node.recursive_occurrence) {
            continue;
        }
        weights.emplace(buildPath(*this, node.id), node.inclusive_weight);
    }
    return weights;
}

std::unordered_map<std::string, double> ProfileTree::flatSelfWeights() const {
    std::unordered_map<std::string, double> weights;
    for (const Node& node : nodes_) {
        if (node.id == 0 || node.recursive_occurrence) {
            continue;
        }
        weights.emplace(buildPath(*this, node.id), node.self_weight);
    }
    return weights;
}

std::vector<FoldedSample> parseFolded(const std::string& text) {
    std::vector<FoldedSample> samples;
    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::size_t first_non_space = line.find_first_not_of(" \t");
        if (first_non_space == std::string::npos || line[first_non_space] == '#') {
            continue;
        }

        std::string stack_part = line;
        double weight = 1.0;
        // Split off a numeric weight suffix only when the separating
        // whitespace is itself unescaped.
        std::size_t separator = std::string::npos;
        {
            bool escaped = false;
            for (std::size_t i = 0; i < line.size(); ++i) {
                char ch = line[i];
                if (escaped) {
                    escaped = false;
                } else if (ch == '\\') {
                    escaped = true;
                } else if (ch == ' ' || ch == '\t') {
                    separator = i;
                }
            }
        }
        if (separator != std::string::npos) {
            std::size_t i = separator;
            const std::string tail = line.substr(i + 1);
            bool numeric = !tail.empty();
            bool has_digit = false;
            std::size_t dot_count = 0;
            for (std::size_t k = 0; k < tail.size(); ++k) {
                char tail_ch = tail[k];
                if (std::isdigit(static_cast<unsigned char>(tail_ch))) {
                    has_digit = true;
                } else if (tail_ch == '.') {
                    ++dot_count;
                } else if (!(k == 0 && (tail_ch == '+' || tail_ch == '-'))) {
                    numeric = false;
                    break;
                }
            }
            if (numeric && has_digit && dot_count <= 1) {
                try {
                    weight = std::stod(tail);
                    stack_part = line.substr(0, i);
                } catch (const std::exception&) {
                    numeric = false;
                }
            }
        }

        FoldedSample sample;
        sample.weight = weight;
        for (const std::string& frame_token : splitUnescaped(stack_part, ';')) {
            if (frame_token.empty()) {
                throw std::invalid_argument("empty frame in: " + line);
            }
            std::vector<std::string> entities = splitUnescaped(frame_token, '|');
            PhysicalFrame frame;
            for (std::size_t i = 0; i < entities.size(); ++i) {
                ParsedEntity entity = parseEntity(entities[i]);
                if (i + 1 == entities.size()) {
                    frame.function = std::move(entity.function);
                    frame.file = std::move(entity.file);
                    frame.line = entity.line;
                } else {
                    frame.inline_frames.push_back(
                            {std::move(entity.function), std::move(entity.file),
                             entity.line});
                }
            }
            sample.frames.push_back(std::move(frame));
        }
        samples.push_back(std::move(sample));
    }
    return samples;
}

}  // namespace profmerge
