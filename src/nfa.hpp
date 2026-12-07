#pragma once

#include <cstdint>
#include <iosfwd>
#include <string>
#include <utility>
#include <vector>

namespace alerteng {

// Deterministic linear-time regex engine built from a Thompson NFA and driven
// by epsilon-closure subset simulation (no backtracking).
class Regex {
public:
    Regex() = default;

    static bool compile(const std::string& pattern, Regex& out,
                        std::string* error = nullptr);

    bool valid() const { return valid_; }
    const std::string& error() const { return error_; }
    bool fullMatch(const std::string& text) const;

private:
    enum class EdgeKind {
        Epsilon,
        Char,
        Class,
    };

    struct Edge {
        EdgeKind kind = EdgeKind::Epsilon;
        int to = -1;
        unsigned char ch = 0;
        bool negated = false;
        std::vector<std::pair<unsigned char, unsigned char>> ranges;
    };

    struct State {
        std::vector<Edge> edges;
    };

    // A Thompson fragment: entry state plus the dangling epsilon exits that
    // must be patched when the fragment is connected to another one.
    struct Fragment {
        int start = -1;
        std::vector<int> exits;
    };

    int newState();
    int addEpsilon(int from, int to);
    int addChar(int from, unsigned char ch);
    int addClass(int from, bool negated,
                  std::vector<std::pair<unsigned char, unsigned char>> ranges);
    void patchExits(const std::vector<int>& exits, int target);

    Fragment parseExpression();
    Fragment parseAlternative();
    Fragment parseQuantified();
    Fragment parseAtom();
    Fragment parseCharClass();
    Fragment makeClass(bool negated,
                       std::vector<std::pair<unsigned char, unsigned char>> ranges);
    bool readEscapedChar(unsigned char& out);
    bool readEscapedClass(bool& negated,
                          std::vector<std::pair<unsigned char, unsigned char>>& ranges);

    void fail(const std::string& message);
    void closure(std::vector<int>& states, std::vector<int>& stack,
                 std::vector<char>& mark) const;
    bool classAccepts(const Edge& edge, unsigned char ch) const;

    std::vector<State> states_;
    std::string pattern_;
    std::string error_;
    size_t pos_ = 0;
    int start_ = -1;
    int accept_ = -1;
    bool valid_ = false;
};

}  // namespace alerteng
