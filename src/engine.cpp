#include "alerteng/alert_engine.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace alerteng {

namespace {

bool compareValue(CmpOp op, double left, double right) {
    switch (op) {
        case CmpOp::Eq:
            return left == right;
        case CmpOp::Neq:
            return left != right;
        case CmpOp::Gt:
            return left > right;
        case CmpOp::Gte:
            return left >= right;
        case CmpOp::Lt:
            return left < right;
        case CmpOp::Lte:
            return left <= right;
    }
    return false;
}

}  // namespace

Engine::Engine(EngineConfig config) : config_(std::move(config)) {
    rule_states_.resize(config_.rules.size());
}

uint64_t Engine::fingerprintOf(const Labels& labels) {
    return labelFingerprint(labels);
}

Labels Engine::mergedLabels(const AlertRule& rule, const Labels& series_labels) const {
    Labels merged = series_labels;
    merged["alertname"] = rule.name;
    for (const auto& kv : rule.labels) {
        merged[kv.first] = kv.second;
    }
    return merged;
}

void Engine::ingestSample(const Sample& sample) {
    uint64_t fp = labelFingerprint(sample.labels);
    SeriesState& state = series_[fp];
    state.labels = sample.labels;
    if (sample.stale) {
        state.terminated = true;
        state.has_sample = true;
        state.last_sample_ts = sample.timestamp;
        return;
    }
    state.terminated = false;
    state.has_sample = true;
    state.last_value = sample.value;
    state.last_sample_ts = sample.timestamp;
}

bool Engine::checkCondition(const AlertRule& rule, const SeriesState& series,
                            TimeMs now, bool& present, bool& condition) const {
    present = false;
    condition = false;
    if (!series.has_sample || series.terminated) {
        return false;
    }
    DurationMs age = now - series.last_sample_ts;
    if (age > rule.staleness_delta) {
        return false;
    }
    present = true;
    condition = compareValue(rule.op, series.last_value, rule.threshold);
    return true;
}

void Engine::evaluateRule(const AlertRule& rule, TimeMs now) {
    RuleState& rule_state = rule_states_[static_cast<size_t>(&rule - &config_.rules[0])];

    for (auto& entry : series_) {
        const SeriesState& series = entry.second;
        bool present = false;
        bool condition = false;
        checkCondition(rule, series, now, present, condition);

        auto eval_it = rule_state.series.find(entry.first);
        RuleState::SeriesEval eval;
        if (eval_it != rule_state.series.end()) {
            eval = eval_it->second;
        }

        switch (eval.state) {
            case AlertState::Inactive: {
                if (present && condition) {
                    eval.state = rule.for_duration <= 0
                                     ? AlertState::Firing
                                     : AlertState::Pending;
                    eval.active_since = now;
                    eval.fired_at = rule.for_duration <= 0 ? now : 0;
                }
                break;
            }
            case AlertState::Pending: {
                if (present && condition) {
                    if (now - eval.active_since >= rule.for_duration) {
                        eval.state = AlertState::Firing;
                        eval.fired_at = now;
                    }
                } else {
                    eval.state = AlertState::Inactive;
                    eval.active_since = 0;
                }
                break;
            }
            case AlertState::Firing: {
                if (present && condition) {
                    break;
                }
                if (rule.keep_firing_for > 0) {
                    eval.state = AlertState::KeepFiring;
                    eval.keep_firing_until = now + rule.keep_firing_for;
                } else {
                    eval.state = AlertState::Inactive;
                    eval.active_since = 0;
                    eval.fired_at = 0;
                }
                break;
            }
            case AlertState::KeepFiring: {
                if (present && condition) {
                    eval.state = AlertState::Firing;
                    eval.keep_firing_until = 0;
                } else if (now >= eval.keep_firing_until) {
                    eval.state = AlertState::Inactive;
                    eval.active_since = 0;
                    eval.fired_at = 0;
                    eval.keep_firing_until = 0;
                }
                break;
            }
        }

        if (eval.state == AlertState::Inactive) {
            rule_state.series.erase(entry.first);
        } else {
            Labels merged = mergedLabels(rule, series.labels);
            eval.merged_fp = labelFingerprint(merged);
            rule_state.series[entry.first] = eval;
        }
    }
}

void Engine::evaluate(TimeMs now, const std::vector<Sample>& samples) {
    for (const Sample& sample : samples) {
        ingestSample(sample);
    }
    for (const AlertRule& rule : config_.rules) {
        evaluateRule(rule, now);
    }
    buildAlerts(now);
    std::vector<char> silenced = markSilenced(now);
    std::vector<char> inhibited = markInhibited();
    emitNotifications(silenced, inhibited);
}

void Engine::buildAlerts(TimeMs now) {
    (void)now;
    alerts_.clear();
    for (size_t rule_index = 0; rule_index < config_.rules.size(); ++rule_index) {
        const AlertRule& rule = config_.rules[rule_index];
        const RuleState& rule_state = rule_states_[rule_index];
        for (const auto& entry : rule_state.series) {
            auto series_it = series_.find(entry.first);
            if (series_it == series_.end()) {
                continue;
            }
            const RuleState::SeriesEval& eval = entry.second;
            Labels merged = mergedLabels(rule, series_it->second.labels);
            Alert alert;
            alert.labels = std::move(merged);
            alert.fingerprint = eval.merged_fp;
            alert.state = eval.state;
            alert.active_since = eval.active_since;
            alert.fired_at = eval.fired_at;
            alert.keep_firing_until = eval.keep_firing_until;
            alert.rule_name = rule.name;
            alerts_.push_back(std::move(alert));
        }
    }
    std::sort(alerts_.begin(), alerts_.end(), [](const Alert& left, const Alert& right) {
        return left.fingerprint < right.fingerprint;
    });
}

std::vector<char> Engine::markSilenced(TimeMs now) const {
    std::vector<char> result(alerts_.size(), 0);
    for (size_t i = 0; i < alerts_.size(); ++i) {
        const Alert& alert = alerts_[i];
        for (const SilenceRule& silence : config_.silences) {
            if (now >= silence.starts_at && now < silence.ends_at &&
                matchAll(silence.matchers, alert.labels)) {
                result[i] = 1;
                break;
            }
        }
    }
    return result;
}

std::vector<char> Engine::markInhibited() const {
    std::vector<char> result(alerts_.size(), 0);
    for (size_t target_index = 0; target_index < alerts_.size(); ++target_index) {
        const Alert& target = alerts_[target_index];
        for (const InhibitRule& inhibit : config_.inhibits) {
            if (!matchAll(inhibit.target_matchers, target.labels)) {
                continue;
            }
            for (size_t source_index = 0; source_index < alerts_.size(); ++source_index) {
                const Alert& source = alerts_[source_index];
                if (source_index == target_index || source.fingerprint == target.fingerprint) {
                    continue;  // strict no self-inhibition
                }
                if (source.state != AlertState::Firing &&
                    source.state != AlertState::KeepFiring) {
                    continue;
                }
                if (!matchAll(inhibit.source_matchers, source.labels)) {
                    continue;
                }
                bool equal_ok = true;
                for (const std::string& key : inhibit.equal) {
                    auto source_it = source.labels.find(key);
                    auto target_it = target.labels.find(key);
                    if (source_it == source.labels.end() &&
                        target_it == target.labels.end()) {
                        continue;  // missing on both sides counts as equal
                    }
                    if (source_it == source.labels.end() ||
                        target_it == target.labels.end() ||
                        source_it->second != target_it->second) {
                        equal_ok = false;
                        break;
                    }
                }
                if (equal_ok) {
                    result[target_index] = 1;
                    break;
                }
            }
            if (result[target_index] != 0) {
                break;
            }
        }
    }
    return result;
}

void Engine::emitNotifications(const std::vector<char>& silenced,
                               const std::vector<char>& inhibited) {
    notifications_.clear();
    for (size_t i = 0; i < alerts_.size(); ++i) {
        const Alert& alert = alerts_[i];
        if (silenced[i] != 0 || inhibited[i] != 0) {
            continue;
        }
        std::vector<std::string> receivers = resolveRoute(config_.route_tree, alert.labels);
        for (const std::string& receiver : receivers) {
            Notification notification;
            notification.fingerprint = alert.fingerprint;
            notification.receiver = receiver;
            notification.labels = alert.labels;
            notification.state = alert.state;
            notification.rule_name = alert.rule_name;
            notifications_.push_back(std::move(notification));
        }
    }
}

const std::vector<Alert>& Engine::alerts() const {
    return alerts_;
}

const std::vector<Notification>& Engine::notifications() const {
    return notifications_;
}

std::vector<std::string> Engine::route(const Labels& labels) const {
    return resolveRoute(config_.route_tree, labels);
}

}  // namespace alerteng
