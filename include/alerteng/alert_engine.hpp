#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace alerteng {

using TimeMs = int64_t;
using DurationMs = int64_t;

enum class CmpOp {
    Eq,
    Neq,
    Gt,
    Gte,
    Lt,
    Lte,
};

using Labels = std::map<std::string, std::string>;

struct AlertRule {
    std::string name;
    CmpOp op = CmpOp::Gt;
    double threshold = 0.0;
    DurationMs for_duration = 0;
    DurationMs keep_firing_for = 0;
    DurationMs staleness_delta = 0;
    Labels labels;
};

struct Sample {
    Labels labels;
    double value = 0.0;
    TimeMs timestamp = 0;
    bool stale = false;
};

enum class AlertState {
    Inactive,
    Pending,
    Firing,
    KeepFiring,
};

const char* stateName(AlertState state);

struct Alert {
    Labels labels;
    uint64_t fingerprint = 0;
    AlertState state = AlertState::Inactive;
    TimeMs active_since = 0;
    TimeMs fired_at = 0;
    TimeMs keep_firing_until = 0;
    std::string rule_name;
};

struct Notification {
    uint64_t fingerprint = 0;
    std::string receiver;
    Labels labels;
    AlertState state = AlertState::Inactive;
    std::string rule_name;
};

enum class MatchType {
    Eq,
    Neq,
    Prefix,
    NotPrefix,
    Regex,
    NotRegex,
};

class Regex;

struct Matcher {
    MatchType type = MatchType::Eq;
    std::string key;
    std::string pattern;

    // Lazily compiled NFA for Regex/NotRegex matchers; ignored otherwise.
    mutable std::shared_ptr<Regex> regex_cache;

    static Matcher eq(std::string key, std::string value);
    static Matcher neq(std::string key, std::string value);
    static Matcher prefix(std::string key, std::string value);
    static Matcher notPrefix(std::string key, std::string value);
    static Matcher regex(std::string key, std::string pattern, std::string* error = nullptr);
    static Matcher notRegex(std::string key, std::string pattern, std::string* error = nullptr);

    bool matches(const Labels& labels) const;
};

using MatcherSet = std::vector<Matcher>;

bool matchAll(const MatcherSet& matchers, const Labels& labels);

struct Route {
    MatcherSet matchers;
    std::string receiver;
    bool continue_matching = false;
    std::vector<Route> children;
};

std::vector<std::string> resolveRoute(const Route& root, const Labels& labels);

struct SilenceRule {
    MatcherSet matchers;
    TimeMs starts_at = 0;
    TimeMs ends_at = 0;
};

struct InhibitRule {
    MatcherSet source_matchers;
    MatcherSet target_matchers;
    std::vector<std::string> equal;
};

struct EngineConfig {
    std::vector<AlertRule> rules;
    Route route_tree;
    std::vector<SilenceRule> silences;
    std::vector<InhibitRule> inhibits;
};

class Engine {
public:
    explicit Engine(EngineConfig config);

    void evaluate(TimeMs now, const std::vector<Sample>& samples);

    const std::vector<Alert>& alerts() const;
    const std::vector<Notification>& notifications() const;

    std::vector<std::string> route(const Labels& labels) const;

    static uint64_t fingerprintOf(const Labels& labels);

private:
    struct SeriesState;
    struct RuleState;

    void ingestSample(const Sample& sample);
    void evaluateRule(const AlertRule& rule, TimeMs now);
    bool checkCondition(const AlertRule& rule, const SeriesState& series, TimeMs now,
                        bool& present, bool& condition) const;
    Labels mergedLabels(const AlertRule& rule, const Labels& series_labels) const;
    void buildAlerts(TimeMs now);
    std::vector<char> markSilenced(TimeMs now) const;
    std::vector<char> markInhibited() const;
    void emitNotifications(const std::vector<char>& silenced, const std::vector<char>& inhibited);

    EngineConfig config_;

    struct SeriesState {
        Labels labels;
        double last_value = 0.0;
        TimeMs last_sample_ts = 0;
        bool has_sample = false;
        bool terminated = false;
    };

    std::map<uint64_t, SeriesState> series_;

    struct RuleState {
        struct SeriesEval {
            AlertState state = AlertState::Inactive;
            TimeMs active_since = 0;
            TimeMs fired_at = 0;
            TimeMs keep_firing_until = 0;
            uint64_t merged_fp = 0;
        };
        std::map<uint64_t, SeriesEval> series;
    };

    std::vector<RuleState> rule_states_;
    std::vector<Alert> alerts_;
    std::vector<Notification> notifications_;
};

uint64_t labelFingerprint(const Labels& labels);

}  // namespace alerteng
