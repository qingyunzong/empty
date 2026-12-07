#include "alerteng/alert_engine.hpp"

#include <memory>
#include <utility>

#include "nfa.hpp"

namespace alerteng {

namespace {

}  // namespace

Matcher Matcher::eq(std::string key, std::string value) {
    Matcher matcher;
    matcher.type = MatchType::Eq;
    matcher.key = std::move(key);
    matcher.pattern = std::move(value);
    return matcher;
}

Matcher Matcher::neq(std::string key, std::string value) {
    Matcher matcher;
    matcher.type = MatchType::Neq;
    matcher.key = std::move(key);
    matcher.pattern = std::move(value);
    return matcher;
}

Matcher Matcher::prefix(std::string key, std::string value) {
    Matcher matcher;
    matcher.type = MatchType::Prefix;
    matcher.key = std::move(key);
    matcher.pattern = std::move(value);
    return matcher;
}

Matcher Matcher::notPrefix(std::string key, std::string value) {
    Matcher matcher;
    matcher.type = MatchType::NotPrefix;
    matcher.key = std::move(key);
    matcher.pattern = std::move(value);
    return matcher;
}

Matcher Matcher::regex(std::string key, std::string pattern, std::string* error) {
    Matcher matcher;
    matcher.type = MatchType::Regex;
    matcher.key = std::move(key);
    matcher.pattern = std::move(pattern);
    if (error != nullptr) {
        Regex compiled;
        Regex::compile(matcher.pattern, compiled, error);
    }
    return matcher;
}

Matcher Matcher::notRegex(std::string key, std::string pattern, std::string* error) {
    Matcher matcher;
    matcher.type = MatchType::NotRegex;
    matcher.key = std::move(key);
    matcher.pattern = std::move(pattern);
    if (error != nullptr) {
        Regex compiled;
        Regex::compile(matcher.pattern, compiled, error);
    }
    return matcher;
}

bool Matcher::matches(const Labels& labels) const {
    auto found = labels.find(key);
    auto ensureRegex = [this]() -> const Regex& {
        if (!regex_cache) {
            auto compiled = std::make_shared<Regex>();
            Regex::compile(pattern, *compiled);
            regex_cache = std::move(compiled);
        }
        return *regex_cache;
    };
    switch (type) {
        case MatchType::Eq:
            return found != labels.end() && found->second == pattern;
        case MatchType::Neq:
            return found == labels.end() || found->second != pattern;
        case MatchType::Prefix:
            return found != labels.end() &&
                   found->second.compare(0, pattern.size(), pattern) == 0;
        case MatchType::NotPrefix:
            return found == labels.end() ||
                   found->second.compare(0, pattern.size(), pattern) != 0;
        case MatchType::Regex:
            return found != labels.end() && ensureRegex().fullMatch(found->second);
        case MatchType::NotRegex:
            return found == labels.end() ||
                   !ensureRegex().fullMatch(found->second);
    }
    return false;
}

bool matchAll(const MatcherSet& matchers, const Labels& labels) {
    for (const Matcher& matcher : matchers) {
        if (!matcher.matches(labels)) {
            return false;
        }
    }
    return true;
}

}  // namespace alerteng
