#include "nfa.hpp"

#include <algorithm>
#include <utility>

namespace alerteng {

namespace {

using Range = std::pair<unsigned char, unsigned char>;

std::vector<Range> digitRanges() { return {{48, 57}}; }
std::vector<Range> nonDigitRanges() { return {{0, 47}, {58, 255}}; }
std::vector<Range> wordRanges() {
    return {{48, 57}, {65, 90}, {95, 95}, {97, 122}};
}
std::vector<Range> nonWordRanges() {
    return {{0, 47}, {58, 64}, {91, 94}, {96, 96}, {123, 255}};
}
std::vector<Range> spaceRanges() {
    return {{9, 9}, {10, 10}, {12, 12}, {13, 13}, {32, 32}};
}
std::vector<Range> nonSpaceRanges() {
    return {{0, 8}, {11, 11}, {14, 31}, {33, 255}};
}

std::vector<Range> complementRanges(std::vector<Range> ranges) {
    std::sort(ranges.begin(), ranges.end());
    std::vector<Range> merged;
    for (const auto& range : ranges) {
        if (!merged.empty() && range.first <= merged.back().second + 1) {
            merged.back().second = std::max(merged.back().second, range.second);
        } else {
            merged.push_back(range);
        }
    }
    std::vector<Range> result;
    int next = 0;
    for (const auto& range : merged) {
        if (range.first > next) {
            result.push_back({static_cast<unsigned char>(next),
                              static_cast<unsigned char>(range.first - 1)});
        }
        next = static_cast<int>(range.second) + 1;
    }
    if (next <= 255) {
        result.push_back({static_cast<unsigned char>(next), 255});
    }
    return result;
}

}  // namespace

int Regex::newState() {
    states_.push_back(State{});
    return static_cast<int>(states_.size()) - 1;
}

int Regex::addEpsilon(int from, int to) {
    Edge edge;
    edge.kind = EdgeKind::Epsilon;
    edge.to = to;
    states_[static_cast<size_t>(from)].edges.push_back(edge);
    return to;
}

int Regex::addChar(int from, unsigned char ch) {
    int target = newState();
    Edge edge;
    edge.kind = EdgeKind::Char;
    edge.to = target;
    edge.ch = ch;
    states_[static_cast<size_t>(from)].edges.push_back(edge);
    return target;
}

int Regex::addClass(int from, bool negated, std::vector<Range> ranges) {
    int target = newState();
    Edge edge;
    edge.kind = EdgeKind::Class;
    edge.to = target;
    edge.negated = negated;
    edge.ranges = std::move(ranges);
    states_[static_cast<size_t>(from)].edges.push_back(edge);
    return target;
}

void Regex::patchExits(const std::vector<int>& exits, int target) {
    for (int state_id : exits) {
        addEpsilon(state_id, target);
    }
}

void Regex::fail(const std::string& message) {
    error_ = message;
    valid_ = false;
}

bool Regex::readEscapedChar(unsigned char& out) {
    if (pos_ >= pattern_.size()) {
        return false;
    }
    unsigned char ch = static_cast<unsigned char>(pattern_[pos_++]);
    switch (ch) {
        case 'n': out = '\n'; return true;
        case 't': out = '\t'; return true;
        case 'r': out = '\r'; return true;
        case 'f': out = '\f'; return true;
        case '0': out = '\0'; return true;
        default: out = ch; return true;
    }
}

bool Regex::readEscapedClass(bool& negated, std::vector<Range>& ranges) {
    if (pos_ + 1 >= pattern_.size() || pattern_[pos_] != '\\') {
        return false;
    }
    char kind = pattern_[pos_ + 1];
    switch (kind) {
        case 'd': ranges = digitRanges(); break;
        case 'D': ranges = nonDigitRanges(); break;
        case 'w': ranges = wordRanges(); break;
        case 'W': ranges = nonWordRanges(); break;
        case 's': ranges = spaceRanges(); break;
        case 'S': ranges = nonSpaceRanges(); break;
        default: return false;
    }
    negated = false;
    pos_ += 2;
    return true;
}

Regex::Fragment Regex::makeClass(bool negated, std::vector<Range> ranges) {
    int start = newState();
    int end = addClass(start, negated, std::move(ranges));
    return Fragment{start, {end}};
}

Regex::Fragment Regex::parseCharClass() {
    ++pos_;  // consume '['
    bool negated = false;
    if (pos_ < pattern_.size() && pattern_[pos_] == '^') {
        negated = true;
        ++pos_;
    }
    std::vector<Range> ranges;
    bool first = true;
    while (pos_ < pattern_.size()) {
        char ch = pattern_[pos_];
        if (ch == ']' && !first) {
            ++pos_;
            if (negated) {
                ranges = complementRanges(std::move(ranges));
            }
            return makeClass(false, std::move(ranges));
        }
        first = false;
        bool sub_negated = false;
        std::vector<Range> sub_ranges;
        if (readEscapedClass(sub_negated, sub_ranges)) {
            ranges.insert(ranges.end(), sub_ranges.begin(), sub_ranges.end());
            continue;
        }
        unsigned char low;
        if (ch == '\\') {
            ++pos_;
            if (!readEscapedChar(low)) {
                fail("dangling escape in character class");
                return Fragment{};
            }
        } else {
            low = static_cast<unsigned char>(pattern_[pos_++]);
        }
        if (pos_ + 1 < pattern_.size() && pattern_[pos_] == '-' &&
            pattern_[pos_ + 1] != ']') {
            ++pos_;  // consume '-'
            unsigned char high;
            if (pattern_[pos_] == '\\') {
                ++pos_;
                if (!readEscapedChar(high)) {
                    fail("dangling escape in character class range");
                    return Fragment{};
                }
            } else {
                high = static_cast<unsigned char>(pattern_[pos_++]);
            }
            if (high < low) {
                fail("inverted character class range");
                return Fragment{};
            }
            ranges.push_back({low, high});
        } else {
            ranges.push_back({low, low});
        }
    }
    fail("unterminated character class");
    return Fragment{};
}

Regex::Fragment Regex::parseAtom() {
    if (pos_ >= pattern_.size()) {
        fail("expected atom");
        return Fragment{};
    }
    char ch = pattern_[pos_];
    if (ch == '(') {
        ++pos_;
        if (pos_ < pattern_.size() && pattern_[pos_] == '?') {
            ++pos_;
            while (pos_ < pattern_.size() && pattern_[pos_] != ':') {
                ++pos_;
            }
            if (pos_ >= pattern_.size()) {
                fail("malformed group");
                return Fragment{};
            }
            ++pos_;
        }
        Fragment fragment = parseExpression();
        if (!valid_) {
            return Fragment{};
        }
        if (pos_ >= pattern_.size() || pattern_[pos_] != ')') {
            fail("unterminated group");
            return Fragment{};
        }
        ++pos_;
        return fragment;
    }
    if (ch == '[') {
        return parseCharClass();
    }
    if (ch == '.') {
        ++pos_;
        return makeClass(true, {{10, 10}});
    }
    if (ch == '^' || ch == '$') {
        ++pos_;
        int start = newState();
        int end = newState();
        addEpsilon(start, end);
        return Fragment{start, {end}};
    }
    bool sub_negated = false;
    std::vector<Range> sub_ranges;
    if (readEscapedClass(sub_negated, sub_ranges)) {
        return makeClass(sub_negated, std::move(sub_ranges));
    }
    if (ch == '\\') {
        ++pos_;
        unsigned char escaped;
        if (!readEscapedChar(escaped)) {
            fail("dangling escape");
            return Fragment{};
        }
        int start = newState();
        int end = addChar(start, escaped);
        return Fragment{start, {end}};
    }
    ++pos_;
    int start = newState();
    int end = addChar(start, static_cast<unsigned char>(ch));
    return Fragment{start, {end}};
}

Regex::Fragment Regex::parseQuantified() {
    if (pos_ >= pattern_.size()) {
        fail("expected quantified atom");
        return Fragment{};
    }
    char ch = pattern_[pos_];
    if (ch == '*' || ch == '+' || ch == '?' || ch == '|' || ch == ')') {
        fail("quantifier without atom");
        return Fragment{};
    }
    Fragment fragment = parseAtom();
    if (!valid_) {
        return Fragment{};
    }
    while (pos_ < pattern_.size() &&
           (pattern_[pos_] == '*' || pattern_[pos_] == '+' || pattern_[pos_] == '?')) {
        char quantifier = pattern_[pos_++];
        if (pos_ < pattern_.size() && pattern_[pos_] == '?') {
            ++pos_;  // non-greedy marker irrelevant under full-match semantics
        }
        int split = newState();
        int end = newState();
        if (quantifier == '*' || quantifier == '?' || quantifier == '+') {
            addEpsilon(split, end);
        }
        addEpsilon(split, fragment.start);
        if (quantifier == '*' || quantifier == '+') {
            patchExits(fragment.exits, split);
        } else {
            patchExits(fragment.exits, end);
        }
        Fragment result;
        result.start = (quantifier == '+') ? fragment.start : split;
        result.exits = {end};
        fragment = result;
    }
    return fragment;
}

Regex::Fragment Regex::parseAlternative() {
    Fragment result;
    bool has_atom = false;
    while (pos_ < pattern_.size() && pattern_[pos_] != '|' &&
           pattern_[pos_] != ')') {
        Fragment next = parseQuantified();
        if (!valid_) {
            return Fragment{};
        }
        if (!has_atom) {
            result = next;
            has_atom = true;
        } else {
            patchExits(result.exits, next.start);
            result.exits = next.exits;
        }
    }
    if (!has_atom) {
        int start = newState();
        int end = newState();
        addEpsilon(start, end);
        result = Fragment{start, {end}};
    }
    return result;
}

Regex::Fragment Regex::parseExpression() {
    Fragment result = parseAlternative();
    if (!valid_) {
        return Fragment{};
    }
    while (pos_ < pattern_.size() && pattern_[pos_] == '|') {
        ++pos_;
        Fragment right = parseAlternative();
        if (!valid_) {
            return Fragment{};
        }
        int split = newState();
        int end = newState();
        addEpsilon(split, result.start);
        addEpsilon(split, right.start);
        patchExits(result.exits, end);
        patchExits(right.exits, end);
        result = Fragment{split, {end}};
    }
    return result;
}

bool Regex::compile(const std::string& pattern, Regex& out, std::string* error) {
    out = Regex{};
    out.pattern_ = pattern;
    out.valid_ = true;
    Fragment fragment = out.parseExpression();
    if (!out.valid_) {
        if (error != nullptr) {
            *error = out.error_;
        }
        return false;
    }
    if (out.pos_ != pattern.size()) {
        if (error != nullptr) {
            *error = "unexpected character at position " + std::to_string(out.pos_);
        }
        return false;
    }
    out.accept_ = out.newState();
    out.patchExits(fragment.exits, out.accept_);
    out.start_ = fragment.start;
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void Regex::closure(std::vector<int>& states, std::vector<int>& stack,
                    std::vector<char>& mark) const {
    stack.clear();
    for (int state_id : states) {
        mark[static_cast<size_t>(state_id)] = 1;
        stack.push_back(state_id);
    }
    while (!stack.empty()) {
        int current = stack.back();
        stack.pop_back();
        for (const Edge& edge : states_[static_cast<size_t>(current)].edges) {
            if (edge.kind != EdgeKind::Epsilon || edge.to < 0) {
                continue;
            }
            if (mark[static_cast<size_t>(edge.to)] != 0) {
                continue;
            }
            mark[static_cast<size_t>(edge.to)] = 1;
            states.push_back(edge.to);
            stack.push_back(edge.to);
        }
    }
}

bool Regex::classAccepts(const Edge& edge, unsigned char ch) const {
    bool inside = false;
    for (const auto& range : edge.ranges) {
        if (ch >= range.first && ch <= range.second) {
            inside = true;
            break;
        }
    }
    return edge.negated ? !inside : inside;
}

bool Regex::fullMatch(const std::string& text) const {
    if (!valid_) {
        return false;
    }
    std::vector<int> current;
    std::vector<int> next;
    std::vector<int> stack;
    std::vector<char> mark(states_.size(), 0);
    std::vector<char> seen(states_.size(), 0);

    current.push_back(start_);
    closure(current, stack, mark);

    for (unsigned char ch : text) {
        next.clear();
        std::fill(seen.begin(), seen.end(), 0);
        for (int state_id : current) {
            for (const Edge& edge : states_[static_cast<size_t>(state_id)].edges) {
                bool accepts = false;
                if (edge.kind == EdgeKind::Char) {
                    accepts = edge.ch == ch;
                } else if (edge.kind == EdgeKind::Class) {
                    accepts = classAccepts(edge, ch);
                }
                if (accepts && !seen[static_cast<size_t>(edge.to)]) {
                    seen[static_cast<size_t>(edge.to)] = 1;
                    next.push_back(edge.to);
                }
            }
        }
        current.swap(next);
        if (current.empty()) {
            return false;
        }
        std::fill(mark.begin(), mark.end(), 0);
        closure(current, stack, mark);
    }

    for (int state_id : current) {
        if (state_id == accept_) {
            return true;
        }
    }
    return false;
}

}  // namespace alerteng
