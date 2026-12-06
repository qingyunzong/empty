#pragma once

#include <cctype>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tsindex/regex.hpp"
#include "tsindex/types.hpp"

namespace tsindex {

enum class MatchOp {
    Equal,        // name = value
    NotEqual,     // name != value
    RegexMatch,   // name =~ pattern (fully anchored)
    RegexNotMatch // name !~ pattern (fully anchored)
};

class SelectorError : public std::runtime_error {
public:
    explicit SelectorError(const std::string& message)
        : std::runtime_error(message) {}
};

// One label matcher. The operand is the literal comparison value for
// = / != and the regular-expression source for =~ / !~.
class Matcher {
public:
    static Matcher Equal(std::string name, std::string value) {
        return Matcher(MatchOp::Equal, std::move(name), std::move(value), nullptr);
    }

    static Matcher NotEqual(std::string name, std::string value) {
        return Matcher(MatchOp::NotEqual, std::move(name), std::move(value), nullptr);
    }

    static Matcher RegexMatch(std::string name, std::string pattern) {
        auto regex = std::make_shared<MiniRegex>(pattern);
        return Matcher(MatchOp::RegexMatch, std::move(name), std::move(pattern),
                        std::move(regex));
    }

    static Matcher RegexNotMatch(std::string name, std::string pattern) {
        auto regex = std::make_shared<MiniRegex>(pattern);
        return Matcher(MatchOp::RegexNotMatch, std::move(name), std::move(pattern),
                        std::move(regex));
    }

    MatchOp op() const noexcept { return op_; }
    const std::string& name() const noexcept { return name_; }
    const std::string& operand() const noexcept { return operand_; }

    // Evaluate against a raw label value with PromQL missing-label semantics:
    // a label absent from a series reports the empty string.
    bool MatchesValue(std::string_view value) const {
        switch (op_) {
            case MatchOp::Equal:
                return value == operand_;
            case MatchOp::NotEqual:
                return value != operand_;
            case MatchOp::RegexMatch:
                return regex_ != nullptr && regex_->Matches(value);
            case MatchOp::RegexNotMatch:
                return regex_ == nullptr || !regex_->Matches(value);
        }
        return false;
    }

    bool Matches(const LabelSet& labels) const {
        return MatchesValue(labels.Get(name_));
    }

    const MiniRegex& Regex() const {
        if (!regex_) {
            throw SelectorError("tsindex: matcher has no regex");
        }
        return *regex_;
    }

    std::string ToString() const {
        const char* op_text = "=";
        switch (op_) {
            case MatchOp::Equal: op_text = "="; break;
            case MatchOp::NotEqual: op_text = "!="; break;
            case MatchOp::RegexMatch: op_text = "=~"; break;
            case MatchOp::RegexNotMatch: op_text = "!~"; break;
        }
        return name_ + op_text + "\"" + operand_ + "\"";
    }

private:
    Matcher(MatchOp op, std::string name, std::string operand,
            std::shared_ptr<MiniRegex> regex)
        : op_(op),
          name_(std::move(name)),
          operand_(std::move(operand)),
          regex_(std::move(regex)) {}

    MatchOp op_;
    std::string name_;
    std::string operand_;
    std::shared_ptr<MiniRegex> regex_;
};

// A composite selector is a conjunction (AND) of matchers, e.g.
// {__name__="cpu", host=~"web-[0-9]+", env!="canary"}.
class Selector {
public:
    Selector() = default;
    explicit Selector(std::vector<Matcher> matchers)
        : matchers_(std::move(matchers)) {}

    // Parse a PromQL-style instant selector body including braces:
    //   '{name="value", name=~"pattern", ...}'
    // Double-quoted strings support common backslash escapes; backtick
    // raw strings are accepted as well.
    static Selector Parse(std::string_view text) {
        Parser parser(text);
        return parser.ParseSelector();
    }

    const std::vector<Matcher>& matchers() const noexcept { return matchers_; }

    bool Matches(const LabelSet& labels) const {
        for (const Matcher& matcher : matchers_) {
            if (!matcher.Matches(labels)) {
                return false;
            }
        }
        return true;
    }

    std::string ToString() const {
        std::string out = "{";
        for (std::size_t i = 0; i < matchers_.size(); ++i) {
            if (i != 0) {
                out += ", ";
            }
            out += matchers_[i].ToString();
        }
        out += '}';
        return out;
    }

private:
    class Parser {
    public:
        explicit Parser(std::string_view text) : text_(text) {}

        Selector ParseSelector() {
            SkipSpaces();
            if (AtEnd() || Peek() != '{') {
                throw SelectorError("tsindex selector: expected '{'");
            }
            ++pos_;
            SkipSpaces();
            std::vector<Matcher> matchers;
            if (!AtEnd() && Peek() == '}') {
                ++pos_;
                Finish();
                return Selector(std::move(matchers));
            }
            while (true) {
                SkipSpaces();
                matchers.push_back(ParseMatcher());
                SkipSpaces();
                if (AtEnd()) {
                    throw SelectorError("tsindex selector: missing '}'");
                }
                if (Peek() == ',') {
                    ++pos_;
                    continue;
                }
                if (Peek() == '}') {
                    ++pos_;
                    Finish();
                    return Selector(std::move(matchers));
                }
                throw SelectorError("tsindex selector: expected ',' or '}'");
            }
        }

    private:
        std::string_view text_;
        std::size_t pos_ = 0;

        bool AtEnd() const { return pos_ >= text_.size(); }

        char Peek() const {
            if (AtEnd()) {
                throw SelectorError("tsindex selector: unexpected end of input");
            }
            return text_[pos_];
        }

        char Consume() {
            const char c = Peek();
            ++pos_;
            return c;
        }

        void SkipSpaces() {
            while (!AtEnd()) {
                const char c = text_[pos_];
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                    ++pos_;
                } else {
                    break;
                }
            }
        }

        void Finish() {
            SkipSpaces();
            if (!AtEnd()) {
                throw SelectorError("tsindex selector: trailing characters after '}'");
            }
        }

        static bool IsLabelNameStart(char c) {
            return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        }

        static bool IsLabelNameChar(char c) {
            return IsLabelNameStart(c) || (c >= '0' && c <= '9');
        }

        std::string ParseLabelName() {
            SkipSpaces();
            if (AtEnd() || !IsLabelNameStart(Peek())) {
                throw SelectorError("tsindex selector: invalid label name");
            }
            const std::size_t start = pos_;
            while (!AtEnd() && IsLabelNameChar(text_[pos_])) {
                ++pos_;
            }
            return std::string(text_.substr(start, pos_ - start));
        }

        MatchOp ParseOperator() {
            SkipSpaces();
            if (AtEnd()) {
                throw SelectorError("tsindex selector: expected matcher operator");
            }
            const char first = Consume();
            if (first == '=') {
                if (!AtEnd() && Peek() == '~') {
                    ++pos_;
                    return MatchOp::RegexMatch;
                }
                return MatchOp::Equal;
            }
            if (first == '!') {
                if (AtEnd()) {
                    throw SelectorError("tsindex selector: incomplete operator");
                }
                const char second = Consume();
                if (second == '=') {
                    if (!AtEnd() && Peek() == '~') {
                        ++pos_;
                        return MatchOp::RegexNotMatch;
                    }
                    return MatchOp::NotEqual;
                }
                throw SelectorError("tsindex selector: unknown operator after '!'");
            }
            throw SelectorError("tsindex selector: expected one of = != =~ !~");
        }

        std::string ParseQuotedString() {
            SkipSpaces();
            if (AtEnd()) {
                throw SelectorError("tsindex selector: expected string literal");
            }
            const char quote = Consume();
            if (quote == '`') {
                const std::size_t start = pos_;
                while (!AtEnd() && Peek() != '`') {
                    ++pos_;
                }
                if (AtEnd()) {
                    throw SelectorError("tsindex selector: unterminated raw string");
                }
                const std::string raw(text_.substr(start, pos_ - start));
                ++pos_;  // closing backtick
                return raw;
            }
            if (quote != '"') {
                throw SelectorError("tsindex selector: expected quoted string");
            }
            std::string value;
            while (!AtEnd() && Peek() != '"') {
                const char c = Consume();
                if (c != '\\') {
                    value.push_back(c);
                    continue;
                }
                if (AtEnd()) {
                    throw SelectorError("tsindex selector: trailing escape");
                }
                const char escaped = Consume();
                switch (escaped) {
                    case '"': value.push_back('"'); break;
                    case '\\': value.push_back('\\'); break;
                    case 'n': value.push_back('\n'); break;
                    case 'r': value.push_back('\r'); break;
                    case 't': value.push_back('\t'); break;
                    case 'a': value.push_back('\a'); break;
                    case 'b': value.push_back('\b'); break;
                    case 'f': value.push_back('\f'); break;
                    case 'v': value.push_back('\v'); break;
                    case '0': value.push_back('\0'); break;
                    case 'x': {
                        unsigned int code = 0;
                        for (int i = 0; i < 2; ++i) {
                            if (AtEnd()) {
                                throw SelectorError("tsindex selector: bad \\x escape");
                            }
                            const char hex = Consume();
                            int digit = HexDigit(hex);
                            if (digit < 0) {
                                throw SelectorError("tsindex selector: bad \\x escape");
                            }
                            code = code * 16U + static_cast<unsigned int>(digit);
                        }
                        value.push_back(static_cast<char>(code));
                        break;
                    }
                    default:
                        // Preserve unknown escapes verbatim (e.g. regex \d
                        // written as "\d" stays backslash-d).
                        value.push_back('\\');
                        value.push_back(escaped);
                        break;
                }
            }
            if (AtEnd()) {
                throw SelectorError("tsindex selector: unterminated string");
            }
            ++pos_;  // closing quote
            return value;
        }

        static int HexDigit(char c) {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        }

        Matcher ParseMatcher() {
            std::string name = ParseLabelName();
            const MatchOp op = ParseOperator();
            std::string operand = ParseQuotedString();
            switch (op) {
                case MatchOp::Equal:
                    return Matcher::Equal(std::move(name), std::move(operand));
                case MatchOp::NotEqual:
                    return Matcher::NotEqual(std::move(name), std::move(operand));
                case MatchOp::RegexMatch:
                    return Matcher::RegexMatch(std::move(name), std::move(operand));
                case MatchOp::RegexNotMatch:
                    return Matcher::RegexNotMatch(std::move(name), std::move(operand));
            }
            throw SelectorError("tsindex selector: unknown operator");
        }
    };

    std::vector<Matcher> matchers_;
};

}  // namespace tsindex
