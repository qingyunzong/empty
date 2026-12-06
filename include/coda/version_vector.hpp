#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>

namespace coda {

class VersionVector {
public:
    using ClockMap = std::map<std::string, std::uint64_t>;

    VersionVector() = default;

    VersionVector(std::initializer_list<std::pair<const std::string, std::uint64_t>> entries)
        : clocks_(entries) {}

    std::uint64_t get(const std::string& replica) const {
        const auto it = clocks_.find(replica);
        return it == clocks_.end() ? 0U : it->second;
    }

    void set(const std::string& replica, std::uint64_t clock) {
        clocks_[replica] = clock;
    }

    void increment(const std::string& replica) {
        ++clocks_[replica];
    }

    bool empty() const {
        return clocks_.empty();
    }

    std::size_t size() const {
        return clocks_.size();
    }

    const ClockMap& entries() const {
        return clocks_;
    }

    bool operator==(const VersionVector& other) const {
        return clocks_ == other.clocks_;
    }

    bool operator!=(const VersionVector& other) const {
        return !(clocks_ == other.clocks_);
    }

    bool dominatedBy(const VersionVector& other) const {
        for (const auto& entry : clocks_) {
            if (other.get(entry.first) < entry.second) {
                return false;
            }
        }
        return true;
    }

    bool dominates(const VersionVector& other) const {
        return other.dominatedBy(*this);
    }

    bool concurrentWith(const VersionVector& other) const {
        return !dominatedBy(other) && !other.dominatedBy(*this);
    }

    VersionVector mergedWith(const VersionVector& other) const {
        VersionVector result = *this;
        for (const auto& entry : other.clocks_) {
            const std::uint64_t current = result.get(entry.first);
            if (entry.second > current) {
                result.clocks_[entry.first] = entry.second;
            }
        }
        return result;
    }

    std::string toString() const {
        std::string result = "VV{";
        bool first = true;
        for (const auto& entry : clocks_) {
            if (!first) {
                result += ", ";
            }
            first = false;
            result += entry.first;
            result += '=';
            result += std::to_string(entry.second);
        }
        result += '}';
        return result;
    }

private:
    ClockMap clocks_;
};

class LamportClock {
public:
    std::uint64_t value() const {
        return value_;
    }

    std::uint64_t localEvent() {
        return ++value_;
    }

    std::uint64_t observe(std::uint64_t remoteTimestamp) {
        value_ = (value_ >= remoteTimestamp ? value_ : remoteTimestamp) + 1U;
        return value_;
    }

private:
    std::uint64_t value_ = 0;
};

} // namespace coda
