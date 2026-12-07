#pragma once

#include <map>
#include <initializer_list>
#include <string>

#include "alerteng/alert_engine.hpp"

namespace alerteng::test {

inline Labels labelsOf(std::initializer_list<std::pair<std::string, std::string>> items) {
    Labels labels;
    for (const auto& item : items) {
        labels.emplace(item.first, item.second);
    }
    return labels;
}

inline Sample valueSample(const Labels& labels, double value, TimeMs timestamp) {
    Sample sample;
    sample.labels = labels;
    sample.value = value;
    sample.timestamp = timestamp;
    return sample;
}

inline Sample staleSample(const Labels& labels, TimeMs timestamp) {
    Sample sample;
    sample.labels = labels;
    sample.timestamp = timestamp;
    sample.stale = true;
    return sample;
}

inline const Alert* findAlert(const Engine& engine, uint64_t fingerprint) {
    for (const Alert& alert : engine.alerts()) {
        if (alert.fingerprint == fingerprint) {
            return &alert;
        }
    }
    return nullptr;
}

inline bool hasNotification(const Engine& engine, uint64_t fingerprint,
                            const std::string& receiver) {
    for (const Notification& notification : engine.notifications()) {
        if (notification.fingerprint == fingerprint &&
            notification.receiver == receiver) {
            return true;
        }
    }
    return false;
}

}  // namespace alerteng::test
