#pragma once

#include "heavyhitters/misra_gries.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <stdexcept>
#include <utility>
#include <vector>

namespace heavyhitters {

template <typename Key, typename Hash = std::hash<Key>, typename KeyEqual = std::equal_to<Key>>
class TimeBucketRingWindow {
public:
    using Summary = MisraGriesSummary<Key, Hash, KeyEqual>;

    struct FrequencyBounds {
        Key key;
        std::uint64_t estimate;
        std::uint64_t min_frequency;
        std::uint64_t max_frequency;
    };

    struct Snapshot {
        Summary fully_included;
        Summary included;
        std::uint64_t window_total_weight;
        std::uint64_t fully_included_weight;
        std::uint64_t boundary_weight;
        bool has_partial_boundary;

        std::uint64_t estimate(const Key& key) const {
            return included.estimate(key);
        }

        std::uint64_t min_frequency(const Key& key) const {
            return fully_included.estimate(key);
        }

        std::uint64_t max_frequency(const Key& key) const {
            return included.upper_bound(key);
        }

        FrequencyBounds bounds_for(const Key& key) const {
            return {key, estimate(key), min_frequency(key), max_frequency(key)};
        }

        std::vector<FrequencyBounds> all_frequency_bounds() const {
            std::vector<FrequencyBounds> result;
            result.reserve(included.size());
            for (const auto& entry : included.entries()) {
                result.push_back(bounds_for(entry.key));
            }
            return result;
        }

        std::vector<FrequencyBounds> heavy_hitters(std::uint64_t threshold) const {
            std::vector<FrequencyBounds> result;
            for (const FrequencyBounds& bounds : all_frequency_bounds()) {
                if (bounds.max_frequency >= threshold) {
                    result.push_back(bounds);
                }
            }
            std::sort(result.begin(), result.end(),
                      [](const FrequencyBounds& left, const FrequencyBounds& right) {
                          return left.max_frequency > right.max_frequency;
                      });
            return result;
        }
    };

    TimeBucketRingWindow(std::size_t capacity,
                         std::uint64_t window_width,
                         std::uint64_t bucket_width,
                         Hash hash = Hash(),
                         KeyEqual equal = KeyEqual())
        : capacity_(capacity),
          window_width_(window_width),
          bucket_width_(bucket_width),
          hash_(std::move(hash)),
          equal_(std::move(equal)),
          watermark_(0),
          total_window_weight_(0) {
        if (capacity == 0) {
            throw std::invalid_argument("TimeBucketRingWindow summary capacity must be positive");
        }
        if (window_width == 0 || bucket_width == 0) {
            throw std::invalid_argument("window and bucket widths must be positive");
        }
        if (bucket_width > window_width) {
            throw std::invalid_argument("bucket width must not exceed window width");
        }
    }

    std::uint64_t window_width() const { return window_width_; }
    std::uint64_t bucket_width() const { return bucket_width_; }
    std::uint64_t watermark() const { return watermark_; }
    std::uint64_t window_total_weight() const { return total_window_weight_; }

    void insert(std::uint64_t timestamp, const Key& key, std::uint64_t weight = 1) {
        if (weight == 0) {
            throw std::invalid_argument("sliding window update weight must be positive");
        }
        if (timestamp < watermark_) {
            throw std::invalid_argument("events must be inserted in non-decreasing timestamp order");
        }

        advance(timestamp);
        std::uint64_t index = bucket_index(timestamp);
        if (buckets_.empty() || buckets_.back().index != index) {
            buckets_.push_back({index, make_summary()});
        }
        buckets_.back().summary.update(key, weight);
        total_window_weight_ += weight;
        watermark_ = timestamp;
    }

    void advance(std::uint64_t timestamp) {
        if (timestamp < watermark_) {
            throw std::invalid_argument("watermark cannot move backwards");
        }
        if (timestamp == watermark_) {
            return;
        }

        std::uint64_t boundary_index = boundary_bucket_index(timestamp);
        while (!buckets_.empty() && buckets_.front().index < boundary_index) {
            total_window_weight_ -= buckets_.front().summary.total_weight();
            buckets_.pop_front();
        }
        watermark_ = timestamp;
    }

    Snapshot snapshot(std::uint64_t now) {
        advance(now);
        std::uint64_t boundary_index = boundary_bucket_index(now);
        std::uint64_t aligned = now % bucket_width_ == 0;

        Summary fully_included = make_summary();
        Summary included = make_summary();
        std::uint64_t fully_included_weight = 0;
        std::uint64_t boundary_weight = 0;

        for (const Bucket& bucket : buckets_) {
            if (bucket.index < boundary_index) {
                continue;
            }
            included = Summary::merge(included, bucket.summary);
            if (!aligned || bucket.index > boundary_index) {
                fully_included = Summary::merge(fully_included, bucket.summary);
                fully_included_weight += bucket.summary.total_weight();
            } else {
                boundary_weight = bucket.summary.total_weight();
            }
        }

        return {
            std::move(fully_included),
            std::move(included),
            total_window_weight_,
            fully_included_weight,
            boundary_weight,
            aligned == 0
        };
    }

    FrequencyBounds bounds_for(std::uint64_t now, const Key& key) {
        return snapshot(now).bounds_for(key);
    }

    std::vector<FrequencyBounds> heavy_hitters(std::uint64_t now,
                                               std::uint64_t threshold) {
        return snapshot(now).heavy_hitters(threshold);
    }

private:
    struct Bucket {
        std::uint64_t index;
        Summary summary;
    };

    Summary make_summary() const {
        return Summary(capacity_, hash_, equal_);
    }

    std::uint64_t bucket_index(std::uint64_t timestamp) const {
        return timestamp / bucket_width_;
    }

    std::uint64_t boundary_bucket_index(std::uint64_t timestamp) const {
        if (timestamp < window_width_) {
            return 0;
        }
        std::uint64_t cutoff = timestamp - window_width_;
        return cutoff / bucket_width_;
    }

    std::size_t capacity_;
    std::uint64_t window_width_;
    std::uint64_t bucket_width_;
    Hash hash_;
    KeyEqual equal_;
    std::uint64_t watermark_;
    std::uint64_t total_window_weight_;
    std::deque<Bucket> buckets_;
};

}  // namespace heavyhitters
