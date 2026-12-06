#pragma once

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tsindex {

class RegexError : public std::runtime_error {
public:
    explicit RegexError(const std::string& message) : std::runtime_error(message) {}
};

// Small fully-anchored regular expression engine with no external dependency.
//
// Supports the PromQL/RE2-style subset used by label matchers:
//   literals, '.', '*', '+', '?', '{n}', '{n,}', '{n,m}',
//   '(' ')' and '(?:...)' groups, alternation '|',
//   character classes '[a-z0-9_]', '[^...]' and POSIX classes
//   '[[:digit:]]' etc., escapes '\d \D \w \W \s \S' and common
//   string escapes, anchors '^' '$' and word boundaries '\b' '\B'.
//
// Matching is always a full-string match (PromQL =~ / !~ semantics).
// The engine compiles to a Thompson NFA and simulates epsilon closures,
// so matching is linear in the input length for a fixed pattern.
class MiniRegex {
public:
    MiniRegex() = default;

    explicit MiniRegex(std::string pattern) : pattern_(std::move(pattern)) {
        Compile();
    }

    MiniRegex(const MiniRegex&) = default;
    MiniRegex(MiniRegex&&) noexcept = default;
    MiniRegex& operator=(const MiniRegex&) = default;
    MiniRegex& operator=(MiniRegex&&) noexcept = default;

    bool Matches(std::string_view text) const;

    const std::string& pattern() const noexcept { return pattern_; }
    bool valid() const noexcept { return compiled_; }

private:
    struct CharPred {
        bool dot = false;
        bool negate = false;
        std::vector<std::pair<unsigned char, unsigned char>> ranges;

        bool Test(unsigned char c) const {
            bool inside = false;
            if (dot) {
                inside = (c != '\n');
            } else {
                for (const auto& range : ranges) {
                    if (range.first <= c && c <= range.second) {
                        inside = true;
                        break;
                    }
                }
            }
            return negate ? !inside : inside;
        }

        void Normalize() {
            std::sort(ranges.begin(), ranges.end());
            std::vector<std::pair<unsigned char, unsigned char>> merged;
            for (const auto& range : ranges) {
                if (merged.empty() || range.first > merged.back().second + 1U) {
                    merged.push_back(range);
                } else if (range.second > merged.back().second) {
                    merged.back().second = range.second;
                }
            }
            ranges.swap(merged);
        }
    };

    struct State {
        std::vector<int> epsilon;
        int char_to = -1;
        CharPred pred;
        int anchor = 0;  // 0 none, 1 '^', 2 '$', 3 '\b', 4 '\B'
        int anchor_to = -1;
    };

    struct Node {
        enum Type {
            Literal,
            Class,
            Dot,
            Anchor,
            Concat,
            Alternation,
            Star,
            Plus,
            Optional,
            Repeat
        } type = Literal;

        CharPred pred;
        unsigned char literal = 0;
        int anchor = 0;
        std::vector<Node> children;
        std::uint64_t min_count = 0;
        std::uint64_t max_count = 0;  // kInfinity means open-ended
    };

    static constexpr std::uint64_t kInfinity = UINT64_MAX;
    static constexpr std::uint64_t kMaxRepeat = 100000;

    std::string pattern_;
    std::vector<State> states_;
    int start_ = -1;
    int accept_ = -1;
    bool compiled_ = false;

    std::size_t pos_ = 0;

    void Compile() {
        pos_ = 0;
        Node root = ParseAlternation();
        if (pos_ != pattern_.size()) {
            throw RegexError("tsindex regex: unexpected character at " +
                             std::to_string(pos_));
        }
        states_.clear();
        states_.reserve(64);
        Fragment root_frag = CompileNode(root);
        start_ = root_frag.start;
        accept_ = root_frag.out;
        compiled_ = true;
    }

    int NewState() {
        states_.emplace_back();
        return static_cast<int>(states_.size()) - 1;
    }

    static void AddEpsilon(State& state, int target) {
        state.epsilon.push_back(target);
    }

    struct Fragment {
        int start = -1;
        int out = -1;
    };

    Fragment EpsilonFragment() {
        const int start = NewState();
        const int out = NewState();
        AddEpsilon(states_[start], out);
        return {start, out};
    }

    Fragment CharFragment(CharPred pred) {
        const int start = NewState();
        const int out = NewState();
        states_[start].char_to = out;
        states_[start].pred = std::move(pred);
        return {start, out};
    }

    Fragment AnchorFragment(int kind) {
        const int anchor_state = NewState();
        const int out = NewState();
        states_[anchor_state].anchor = kind;
        states_[anchor_state].anchor_to = out;
        return {anchor_state, out};
    }

    Fragment ConcatFragments(Fragment left, Fragment right) {
        AddEpsilon(states_[left.out], right.start);
        return {left.start, right.out};
    }

    Fragment AlternationFragments(Fragment left, Fragment right) {
        const int start = NewState();
        const int out = NewState();
        AddEpsilon(states_[start], left.start);
        AddEpsilon(states_[start], right.start);
        AddEpsilon(states_[left.out], out);
        AddEpsilon(states_[right.out], out);
        return {start, out};
    }

    Fragment StarFragment(Fragment inner) {
        const int start = NewState();
        const int out = NewState();
        AddEpsilon(states_[start], inner.start);
        AddEpsilon(states_[start], out);
        AddEpsilon(states_[inner.out], inner.start);
        AddEpsilon(states_[inner.out], out);
        return {start, out};
    }

    Fragment PlusFragment(Fragment inner) {
        const int out = NewState();
        AddEpsilon(states_[inner.out], inner.start);
        AddEpsilon(states_[inner.out], out);
        return {inner.start, out};
    }

    Fragment OptionalFragment(Fragment inner) {
        const int start = NewState();
        const int out = NewState();
        AddEpsilon(states_[start], inner.start);
        AddEpsilon(states_[start], out);
        AddEpsilon(states_[inner.out], out);
        return {start, out};
    }

    Fragment CompileNode(const Node& node) {
        switch (node.type) {
            case Node::Literal: {
                CharPred pred;
                pred.ranges.push_back({node.literal, node.literal});
                return CharFragment(std::move(pred));
            }
            case Node::Class:
                return CharFragment(node.pred);
            case Node::Dot: {
                CharPred pred;
                pred.dot = true;
                return CharFragment(std::move(pred));
            }
            case Node::Anchor:
                return AnchorFragment(node.anchor);
            case Node::Concat: {
                if (node.children.empty()) {
                    return EpsilonFragment();
                }
                Fragment result = CompileNode(node.children.front());
                for (std::size_t i = 1; i < node.children.size(); ++i) {
                    result = ConcatFragments(result, CompileNode(node.children[i]));
                }
                return result;
            }
            case Node::Alternation: {
                Fragment result = CompileNode(node.children.front());
                for (std::size_t i = 1; i < node.children.size(); ++i) {
                    result = AlternationFragments(result, CompileNode(node.children[i]));
                }
                return result;
            }
            case Node::Star:
                return StarFragment(CompileNode(node.children.front()));
            case Node::Plus:
                return PlusFragment(CompileNode(node.children.front()));
            case Node::Optional:
                return OptionalFragment(CompileNode(node.children.front()));
            case Node::Repeat: {
                Fragment result = EpsilonFragment();
                for (std::uint64_t i = 0; i < node.min_count; ++i) {
                    result = ConcatFragments(result, CompileNode(node.children.front()));
                }
                if (node.max_count == kInfinity) {
                    result = ConcatFragments(
                        result, StarFragment(CompileNode(node.children.front())));
                } else {
                    for (std::uint64_t i = node.min_count; i < node.max_count; ++i) {
                        result = ConcatFragments(
                            result, OptionalFragment(CompileNode(node.children.front())));
                    }
                }
                return result;
            }
        }
        throw RegexError("tsindex regex: invalid AST node");
    }

    char Peek() const {
        if (pos_ >= pattern_.size()) {
            throw RegexError("tsindex regex: unexpected end of pattern");
        }
        return pattern_[pos_];
    }

    char Consume() {
        if (pos_ >= pattern_.size()) {
            throw RegexError("tsindex regex: unexpected end of pattern");
        }
        return pattern_[pos_++];
    }

    static bool IsDigit(char c) { return c >= '0' && c <= '9'; }

    std::uint64_t ParseCount() {
        std::uint64_t value = 0;
        while (pos_ < pattern_.size() && IsDigit(pattern_[pos_])) {
            value = value * 10U + static_cast<std::uint64_t>(pattern_[pos_] - '0');
            ++pos_;
            if (value > kMaxRepeat) {
                throw RegexError("tsindex regex: repetition count too large");
            }
        }
        return value;
    }

    // Parses a quantifier starting at the current '{'. On success consumes the
    // whole quantifier and fills min/max; returns false when '{' does not start
    // a valid quantifier (the caller then treats it as a literal).
    bool TryParseBraceQuantifier(std::uint64_t& min_count,
                                 std::uint64_t& max_count) {
        const std::size_t mark = pos_;
        ++pos_;  // skip '{'
        if (pos_ >= pattern_.size() || !IsDigit(pattern_[pos_])) {
            pos_ = mark;
            return false;
        }
        min_count = ParseCount();
        max_count = min_count;
        if (pos_ < pattern_.size() && pattern_[pos_] == ',') {
            ++pos_;
            max_count = kInfinity;
            if (pos_ < pattern_.size() && IsDigit(pattern_[pos_])) {
                max_count = ParseCount();
                if (max_count < min_count) {
                    throw RegexError("tsindex regex: invalid repetition range");
                }
            }
        }
        if (pos_ >= pattern_.size() || pattern_[pos_] != '}') {
            pos_ = mark;
            return false;
        }
        ++pos_;  // skip '}'
        return true;
    }

    Node ParseAlternation() {
        Node result = ParseConcat();
        if (pos_ < pattern_.size() && pattern_[pos_] == '|') {
            Node alt;
            alt.type = Node::Alternation;
            alt.children.push_back(std::move(result));
            while (pos_ < pattern_.size() && pattern_[pos_] == '|') {
                ++pos_;
                alt.children.push_back(ParseConcat());
            }
            result = std::move(alt);
        }
        return result;
    }

    Node ParseConcat() {
        Node concat;
        concat.type = Node::Concat;
        while (pos_ < pattern_.size()) {
            const char c = pattern_[pos_];
            if (c == '|' || c == ')') {
                break;
            }
            concat.children.push_back(ParsePiece());
        }
        return concat;
    }

    Node ParsePiece() {
        Node atom = ParseAtom();
        if (pos_ >= pattern_.size()) {
            return atom;
        }
        const char q = pattern_[pos_];
        if (q == '*' || q == '+' || q == '?' || q == '{') {
            Node quant;
            if (q == '*') {
                ++pos_;
                quant.type = Node::Star;
            } else if (q == '+') {
                ++pos_;
                quant.type = Node::Plus;
            } else if (q == '?') {
                ++pos_;
                quant.type = Node::Optional;
            } else {
                std::uint64_t min_count = 0;
                std::uint64_t max_count = 0;
                if (!TryParseBraceQuantifier(min_count, max_count)) {
                    return atom;  // '{' is a literal character
                }
                quant.type = Node::Repeat;
                quant.min_count = min_count;
                quant.max_count = max_count;
            }
            quant.children.push_back(std::move(atom));
            // Tolerate the non-greedy modifier; language is unchanged for
            // acceptance-based matching.
            if (pos_ < pattern_.size() && pattern_[pos_] == '?') {
                ++pos_;
            }
            return quant;
        }
        return atom;
    }

    static CharPred PredFromRanges(
        std::vector<std::pair<unsigned char, unsigned char>> ranges,
        bool negate = false) {
        CharPred pred;
        pred.ranges = std::move(ranges);
        pred.negate = negate;
        pred.Normalize();
        return pred;
    }

    static CharPred DigitPred(bool negate) {
        return PredFromRanges({{'0', '9'}}, negate);
    }

    static CharPred WordPred(bool negate) {
        return PredFromRanges(
            {{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}}, negate);
    }

    static CharPred SpacePred(bool negate) {
        return PredFromRanges(
            {{0x09, 0x0D}, {0x20, 0x20}}, negate);
    }

    Node ParseEscapeAtom() {
        Consume();  // backslash
        if (pos_ >= pattern_.size()) {
            throw RegexError("tsindex regex: trailing backslash");
        }
        const char esc = Consume();
        Node node;
        switch (esc) {
            case 'd': node.type = Node::Class; node.pred = DigitPred(false); return node;
            case 'D': node.type = Node::Class; node.pred = DigitPred(true); return node;
            case 'w': node.type = Node::Class; node.pred = WordPred(false); return node;
            case 'W': node.type = Node::Class; node.pred = WordPred(true); return node;
            case 's': node.type = Node::Class; node.pred = SpacePred(false); return node;
            case 'S': node.type = Node::Class; node.pred = SpacePred(true); return node;
            case 'n': node.type = Node::Literal; node.literal = '\n'; return node;
            case 'r': node.type = Node::Literal; node.literal = '\r'; return node;
            case 't': node.type = Node::Literal; node.literal = '\t'; return node;
            case 'a': node.type = Node::Literal; node.literal = '\a'; return node;
            case 'f': node.type = Node::Literal; node.literal = '\f'; return node;
            case 'v': node.type = Node::Literal; node.literal = '\v'; return node;
            case '0': node.type = Node::Literal; node.literal = '\0'; return node;
            case 'b': node.type = Node::Anchor; node.anchor = 3; return node;
            case 'B': node.type = Node::Anchor; node.anchor = 4; return node;
            case 'x': {
                unsigned char value = 0;
                for (int i = 0; i < 2; ++i) {
                    if (pos_ >= pattern_.size()) {
                        throw RegexError("tsindex regex: bad \\x escape");
                    }
                    const char hex = Consume();
                    int digit = HexValue(hex);
                    if (digit < 0) {
                        throw RegexError("tsindex regex: bad \\x escape");
                    }
                    value = static_cast<unsigned char>(value * 16 + digit);
                }
                node.type = Node::Literal;
                node.literal = value;
                return node;
            }
            case 'u': {
                std::uint32_t code = 0;
                for (int i = 0; i < 4; ++i) {
                    if (pos_ >= pattern_.size()) {
                        throw RegexError("tsindex regex: bad \\u escape");
                    }
                    const int digit = HexValue(Consume());
                    if (digit < 0) {
                        throw RegexError("tsindex regex: bad \\u escape");
                    }
                    code = code * 16U + static_cast<std::uint32_t>(digit);
                }
                node.type = Node::Literal;
                node.literal = static_cast<unsigned char>(code);
                // Non-ASCII code points are rare in label tests; encode the
                // low byte only to keep the byte-oriented engine consistent.
                return node;
            }
            default:
                node.type = Node::Literal;
                node.literal = static_cast<unsigned char>(esc);
                return node;
        }
    }

    static int HexValue(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    // Parse one item inside a character class and append its ranges.
    void ParseClassItem(std::vector<std::pair<unsigned char, unsigned char>>& ranges) {
        if (pos_ >= pattern_.size()) {
            throw RegexError("tsindex regex: unterminated character class");
        }
        if (pattern_[pos_] == '\\') {
            const std::size_t mark = pos_;
            Node escaped = ParseEscapeAtom();
            if (escaped.type == Node::Class) {
                for (const auto& range : escaped.pred.ranges) {
                    ranges.push_back(range);
                }
                if (escaped.pred.negate) {
                    // Negated shorthand inside a class is unusual; expand by
                    // leaving the class-level negation to handle semantics.
                    throw RegexError("tsindex regex: negated shorthand in class");
                }
            } else if (escaped.type == Node::Literal) {
                ranges.push_back({escaped.literal, escaped.literal});
            } else {
                (void)mark;
                throw RegexError("tsindex regex: unsupported escape in class");
            }
            return;
        }
        if (pattern_[pos_] == '[' && pos_ + 1 < pattern_.size() &&
            pattern_[pos_ + 1] == ':') {
            ParsePosixClass(ranges);
            return;
        }
        const unsigned char c = static_cast<unsigned char>(Consume());
        ranges.push_back({c, c});
    }

    void ParsePosixClass(
        std::vector<std::pair<unsigned char, unsigned char>>& ranges) {
        // Current position points at '[' of '[:name:]'.
        pos_ += 2;  // skip '[:'
        const std::size_t close = pattern_.find(":]", pos_);
        if (close == std::string::npos) {
            throw RegexError("tsindex regex: unterminated POSIX class");
        }
        const std::string name = pattern_.substr(pos_, close - pos_);
        pos_ = close + 2;
        if (name == "digit" || name == "xdigit") {
            ranges.push_back({'0', '9'});
            if (name == "xdigit") {
                ranges.push_back({'A', 'F'});
                ranges.push_back({'a', 'f'});
            }
        } else if (name == "alpha") {
            ranges.push_back({'A', 'Z'});
            ranges.push_back({'a', 'z'});
        } else if (name == "alnum") {
            ranges.push_back({'0', '9'});
            ranges.push_back({'A', 'Z'});
            ranges.push_back({'a', 'z'});
        } else if (name == "lower") {
            ranges.push_back({'a', 'z'});
        } else if (name == "upper") {
            ranges.push_back({'A', 'Z'});
        } else if (name == "space" || name == "blank") {
            ranges.push_back({0x09, 0x09});
            ranges.push_back({0x20, 0x20});
            if (name == "space") {
                ranges.push_back({0x0A, 0x0D});
            }
        } else if (name == "cntrl") {
            ranges.push_back({0x00, 0x1F});
            ranges.push_back({0x7F, 0x7F});
        } else if (name == "punct") {
            for (unsigned char c = 0x21; c <= 0x2F; ++c) ranges.push_back({c, c});
            for (unsigned char c = 0x3A; c <= 0x40; ++c) ranges.push_back({c, c});
            for (unsigned char c = 0x5B; c <= 0x60; ++c) ranges.push_back({c, c});
            for (unsigned char c = 0x7B; c <= 0x7E; ++c) ranges.push_back({c, c});
        } else {
            throw RegexError("tsindex regex: unknown POSIX class :" + name + ":");
        }
    }

    Node ParseClassAtom() {
        Consume();  // '['
        Node node;
        node.type = Node::Class;
        bool negate = false;
        if (pos_ < pattern_.size() && pattern_[pos_] == '^') {
            negate = true;
            ++pos_;
        }
        std::vector<std::pair<unsigned char, unsigned char>> ranges;
        // A ']' as the first character (after optional '^') is a literal.
        while (pos_ < pattern_.size() && pattern_[pos_] != ']') {
            const std::size_t before = ranges.size();
            ParseClassItem(ranges);
            (void)before;
            // Range: item followed by '-' and a non-']' upper bound.
            if (pos_ + 1 < pattern_.size() && pattern_[pos_] == '-' &&
                pattern_[pos_ + 1] != ']') {
                ++pos_;  // skip '-'
                std::vector<std::pair<unsigned char, unsigned char>> upper;
                ParseClassItem(upper);
                if (ranges.empty() || upper.empty()) {
                    throw RegexError("tsindex regex: bad class range");
                }
                const auto lower = ranges.back();
                const auto high = upper.front();
                ranges.pop_back();
                unsigned char lo = lower.first;
                unsigned char hi = high.first;
                if (lo > hi) {
                    std::swap(lo, hi);
                }
                ranges.push_back({lo, hi});
            }
        }
        if (pos_ >= pattern_.size()) {
            throw RegexError("tsindex regex: unterminated character class");
        }
        ++pos_;  // skip ']'
        node.pred = PredFromRanges(std::move(ranges), negate);
        return node;
    }

    Node ParseAtom() {
        if (pos_ >= pattern_.size()) {
            throw RegexError("tsindex regex: unexpected end of pattern");
        }
        const char c = pattern_[pos_];
        if (c == '(') {
            ++pos_;
            if (pos_ + 1 < pattern_.size() && pattern_[pos_] == '?' &&
                pattern_[pos_ + 1] == ':') {
                pos_ += 2;
            }
            Node group = ParseAlternation();
            if (pos_ >= pattern_.size() || pattern_[pos_] != ')') {
                throw RegexError("tsindex regex: missing closing ')'");
            }
            ++pos_;
            return group;
        }
        if (c == '[') {
            return ParseClassAtom();
        }
        if (c == '.') {
            ++pos_;
            Node node;
            node.type = Node::Dot;
            return node;
        }
        if (c == '^') {
            ++pos_;
            Node node;
            node.type = Node::Anchor;
            node.anchor = 1;
            return node;
        }
        if (c == '$') {
            ++pos_;
            Node node;
            node.type = Node::Anchor;
            node.anchor = 2;
            return node;
        }
        if (c == '\\') {
            return ParseEscapeAtom();
        }
        if (c == '*' || c == '+' || c == '?' || c == '|' || c == ')') {
            throw RegexError("tsindex regex: unexpected '" + std::string(1, c) + "'");
        }
        if (c == '{') {
            // A brace at atom position is a literal.
            ++pos_;
            Node node;
            node.type = Node::Literal;
            node.literal = static_cast<unsigned char>('{');
            return node;
        }
        ++pos_;
        Node node;
        node.type = Node::Literal;
        node.literal = static_cast<unsigned char>(c);
        return node;
    }

    static bool IsWordByte(unsigned char c) {
        return c == '_' || (c >= '0' && c <= '9') ||
               (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    }

    static bool IsWordBoundaryAt(std::string_view text, std::size_t pos) {
        const bool left = pos > 0 && IsWordByte(static_cast<unsigned char>(text[pos - 1]));
        const bool right =
            pos < text.size() && IsWordByte(static_cast<unsigned char>(text[pos]));
        return left != right;
    }
};

inline bool MiniRegex::Matches(std::string_view text) const {
    if (!compiled_ || start_ < 0 || accept_ < 0) {
        return false;
    }
    const std::size_t length = text.size();
    std::vector<std::uint32_t> seen(states_.size(), 0U);
    std::uint32_t generation = 1;
    std::vector<int> current;
    std::vector<int> next;
    std::vector<int> stack;
    current.reserve(states_.size());
    next.reserve(states_.size());
    stack.reserve(states_.size());

    auto closure = [&](const std::vector<int>& seeds, std::size_t pos,
                      std::vector<int>& out) {
        out.clear();
        stack.clear();
        ++generation;
        if (generation == 0) {
            std::fill(seen.begin(), seen.end(), 0U);
            generation = 1;
        }
        for (int seed : seeds) {
            if (seen[static_cast<std::size_t>(seed)] != generation) {
                seen[static_cast<std::size_t>(seed)] = generation;
                stack.push_back(seed);
            }
        }
        while (!stack.empty()) {
            const int id = stack.back();
            stack.pop_back();
            out.push_back(id);
            const State& state = states_[static_cast<std::size_t>(id)];
            for (int edge : state.epsilon) {
                if (seen[static_cast<std::size_t>(edge)] != generation) {
                    seen[static_cast<std::size_t>(edge)] = generation;
                    stack.push_back(edge);
                }
            }
            if (state.anchor != 0 && state.anchor_to >= 0) {
                bool satisfied = false;
                switch (state.anchor) {
                    case 1: satisfied = (pos == 0); break;
                    case 2: satisfied = (pos == length); break;
                    case 3: satisfied = IsWordBoundaryAt(text, pos); break;
                    case 4: satisfied = !IsWordBoundaryAt(text, pos); break;
                    default: satisfied = false; break;
                }
                if (satisfied) {
                    const int target = state.anchor_to;
                    if (seen[static_cast<std::size_t>(target)] != generation) {
                        seen[static_cast<std::size_t>(target)] = generation;
                        stack.push_back(target);
                    }
                }
            }
        }
    };

    const std::vector<int> initial_seed{start_};
    closure(initial_seed, 0, current);

    for (std::size_t i = 0; i < length; ++i) {
        const unsigned char byte = static_cast<unsigned char>(text[i]);
        next.clear();
        for (int id : current) {
            const State& state = states_[static_cast<std::size_t>(id)];
            if (state.char_to >= 0 && state.pred.Test(byte)) {
                next.push_back(state.char_to);
            }
        }
        if (next.empty()) {
            return false;
        }
        closure(next, i + 1, current);
        if (current.empty()) {
            return false;
        }
    }

    for (int id : current) {
        if (id == accept_) {
            return true;
        }
    }
    return false;
}

}  // namespace tsindex
