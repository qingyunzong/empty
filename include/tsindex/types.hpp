#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tsindex {

using Tsid = std::uint64_t;
using DayId = std::int64_t;

constexpr Tsid kInvalidTsid = 0;

// Calendar day encoded as YYYYMMDD (e.g. 20261207). A plain integer day id is
// enough for per-day sharding and keeps the key trivially serializable.
inline DayId DayFromYmd(int year, int month, int day) {
    return static_cast<DayId>(year) * 10000 +
           static_cast<DayId>(month) * 100 + static_cast<DayId>(day);
}

struct Label {
    std::string name;
    std::string value;

    bool operator==(const Label& other) const {
        return name == other.name && value == other.value;
    }

    bool operator<(const Label& other) const {
        if (name != other.name) {
            return name < other.name;
        }
        return value < other.value;
    }
};

// Canonical identity of a time series: a sorted set of unique label
// name=value pairs. Normalization happens in the constructor so that two
// label sets that differ only in insertion order compare equal and hash equal.
class LabelSet {
public:
    LabelSet() = default;

    explicit LabelSet(std::vector<Label> labels) {
        std::sort(labels.begin(), labels.end());
        labels.erase(std::unique(labels.begin(), labels.end()), labels.end());
        std::vector<Label> canonical;
        canonical.reserve(labels.size());
        for (Label& label : labels) {
            if (!canonical.empty() && canonical.back().name == label.name) {
                // Well-formed series have unique label names; if a caller
                // supplies duplicates the lexicographically last value wins,
                // matching a map-style normalization.
                canonical.back().value = std::move(label.value);
            } else {
                canonical.push_back(std::move(label));
            }
        }
        labels_ = std::move(canonical);
    }

    LabelSet(std::initializer_list<Label> labels)
        : LabelSet(std::vector<Label>(labels)) {}

    const std::vector<Label>& labels() const noexcept { return labels_; }

    std::size_t size() const noexcept { return labels_.size(); }

    bool empty() const noexcept { return labels_.empty(); }

    // Equivalent to Prometheus labels.Labels.Get(name): absent labels and
    // explicitly empty labels both yield the empty string.
    std::string_view Get(std::string_view name) const {
        auto it = std::lower_bound(
            labels_.begin(), labels_.end(), name,
            [](const Label& label, std::string_view key) {
                return label.name < key;
            });
        if (it != labels_.end() && it->name == name) {
            return std::string_view{it->value};
        }
        return std::string_view{};
    }

    bool Has(std::string_view name) const {
        auto it = std::lower_bound(
            labels_.begin(), labels_.end(), name,
            [](const Label& label, std::string_view key) {
                return label.name < key;
            });
        return it != labels_.end() && it->name == name;
    }

    bool operator==(const LabelSet& other) const {
        return labels_ == other.labels_;
    }

    bool operator!=(const LabelSet& other) const {
        return !(*this == other);
    }

    std::string DebugString() const {
        std::string out = "{";
        for (std::size_t i = 0; i < labels_.size(); ++i) {
            if (i != 0) {
                out += ",";
            }
            out += labels_[i].name;
            out += "=\"";
            out += labels_[i].value;
            out += '"';
        }
        out += '}';
        return out;
    }

private:
    std::vector<Label> labels_;
};

struct LabelSetEqual {
    bool operator()(const LabelSet& a, const LabelSet& b) const {
        return a == b;
    }
};

// FNV-1a over the canonical sorted representation. Name and value bytes are
// mixed with distinct separators so that concatenation cannot alias.
struct LabelSetHash {
    std::size_t operator()(const LabelSet& set) const noexcept {
        std::uint64_t hash = 1469598103934665603ULL;
        auto mix_bytes = [&hash](const std::string& bytes) {
            for (unsigned char byte : bytes) {
                hash ^= static_cast<std::uint64_t>(byte);
                hash *= 1099511628211ULL;
            }
        };
        for (const Label& label : set.labels()) {
            mix_bytes(label.name);
            hash ^= 0x1FU;
            hash *= 1099511628211ULL;
            mix_bytes(label.value);
            hash ^= 0x1EU;
            hash *= 1099511628211ULL;
        }
        return static_cast<std::size_t>(hash);
    }
};

}  // namespace tsindex
