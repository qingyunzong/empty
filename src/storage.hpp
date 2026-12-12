#pragma once

#include "gpi/graph_property_index.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

namespace gpi::detail {

// Storage for the properties of one vertex. The common case of one or a few
// properties stays inline; only vertices with many properties allocate a map.
class VertexProperties {
public:
    VertexProperties() = default;
    VertexProperties(const VertexProperties&) = delete;
    VertexProperties& operator=(const VertexProperties&) = delete;
    VertexProperties(VertexProperties&&) noexcept = default;
    VertexProperties& operator=(VertexProperties&&) noexcept = default;

    bool empty() const noexcept { return size() == 0; }

    std::size_t size() const noexcept {
        if (multi_) return multi_->map.size();
        return has_single_ ? 1U : 0U;
    }

    const Value* find(const std::string& key) const {
        if (multi_) {
            const auto it = multi_->map.find(key);
            return it == multi_->map.end() ? nullptr : &it->second;
        }
        return (has_single_ && single_key_ == key) ? &single_value_ : nullptr;
    }

    Value* find(const std::string& key) {
        if (multi_) {
            const auto it = multi_->map.find(key);
            return it == multi_->map.end() ? nullptr : &it->second;
        }
        return (has_single_ && single_key_ == key) ? &single_value_ : nullptr;
    }

    void put(std::string key, Value value) {
        if (multi_) {
            auto [it, inserted] = multi_->map.emplace(std::move(key), std::move(value));
            if (!inserted) it->second = std::move(value);
            return;
        }

        if (has_single_) {
            if (single_key_ == key) {
                single_value_ = std::move(value);
                return;
            }

            auto multi = std::make_unique<Multi>();
            multi->map.reserve(8);
            multi->map.emplace(std::move(single_key_), std::move(single_value_));
            multi->map.emplace(std::move(key), std::move(value));
            multi_ = std::move(multi);
            has_single_ = false;
            return;
        }

        single_key_ = std::move(key);
        single_value_ = std::move(value);
        has_single_ = true;
    }

    bool erase(const std::string& key) {
        if (multi_) {
            auto it = multi_->map.find(key);
            if (it == multi_->map.end()) return false;
            multi_->map.erase(it);
            if (multi_->map.size() == 1) {
                auto node = multi_->map.extract(multi_->map.begin());
                single_key_ = std::move(node.key());
                single_value_ = std::move(node.mapped());
                has_single_ = true;
                multi_.reset();
            }
            return true;
        }

        if (has_single_ && single_key_ == key) {
            has_single_ = false;
            single_key_.clear();
            single_value_ = Value();
            return true;
        }
        return false;
    }

    template <class Visitor>
    void forEach(Visitor&& visitor) const {
        if (multi_) {
            for (const auto& [key, value] : multi_->map) visitor(key, value);
        } else if (has_single_) {
            visitor(single_key_, single_value_);
        }
    }

    PropertyMap toPropertyMap() const {
        PropertyMap result;
        result.reserve(size());
        forEach([&](const std::string& key, const Value& value) {
            result.emplace(key, value);
        });
        return result;
    }

private:
    struct Multi {
        PropertyMap map;
    };

    std::string single_key_;
    Value single_value_;
    std::unique_ptr<Multi> multi_;
    bool has_single_ = false;
};

// Posting list with inline storage for the overwhelmingly common one-to-few
// vertex case. Large postings spill to a vector and use swap-removal.
class PostingList {
public:
    bool insert(VertexId vertex) {
        if (large_.empty()) {
            for (std::size_t i = 0; i < small_size_; ++i) {
                if (small_[i] == vertex) return false;
            }
            if (small_size_ < kInlineCapacity) {
                small_[small_size_++] = vertex;
                return true;
            }

            large_.reserve(kInlineCapacity * 2);
            for (std::size_t i = 0; i < small_size_; ++i) large_.push_back(small_[i]);
            small_size_ = 0;
        }

        for (VertexId existing : large_) {
            if (existing == vertex) return false;
        }
        large_.push_back(vertex);
        return true;
    }

    bool erase(VertexId vertex) {
        for (std::size_t i = 0; i < small_size_; ++i) {
            if (small_[i] == vertex) {
                small_[i] = small_[--small_size_];
                return true;
            }
        }

        for (std::size_t i = 0; i < large_.size(); ++i) {
            if (large_[i] == vertex) {
                large_[i] = large_.back();
                large_.pop_back();
                return true;
            }
        }
        return false;
    }

    bool empty() const noexcept { return size() == 0; }

    std::size_t size() const noexcept { return small_size_ + large_.size(); }

    std::vector<VertexId> toVector() const {
        std::vector<VertexId> result;
        result.reserve(size());
        if (small_size_ != 0) {
            result.insert(result.end(), small_.begin(), small_.begin() + small_size_);
        } else {
            result = large_;
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    template <class Visitor>
    void forEach(Visitor&& visitor) const {
        if (small_size_ != 0) {
            for (std::size_t i = 0; i < small_size_; ++i) visitor(small_[i]);
        } else {
            for (VertexId vertex : large_) visitor(vertex);
        }
    }

private:
    static constexpr std::size_t kInlineCapacity = 4;
    std::array<VertexId, kInlineCapacity> small_{};
    std::size_t small_size_ = 0;
    std::vector<VertexId> large_;
};

struct IndexKey {
    std::string key;
    Value value;

    bool operator==(const IndexKey& other) const {
        return key == other.key && value == other.value;
    }
};

struct IndexKeyHash {
    std::size_t operator()(const IndexKey& index_key) const noexcept {
        std::uint64_t hash = 0xcbf29ce484222325ULL;
        auto mix_byte = [&](unsigned char byte) {
            hash ^= static_cast<std::uint64_t>(byte);
            hash *= 0x100000001b3ULL;
        };
        for (char raw_byte : index_key.key) {
            mix_byte(static_cast<unsigned char>(raw_byte));
        }
        mix_byte(static_cast<unsigned char>(index_key.value.type()));
        for (char raw_byte : index_key.value.payload()) {
            mix_byte(static_cast<unsigned char>(raw_byte));
        }
        return static_cast<std::size_t>(hash);
    }
};

using PrimaryTable = std::unordered_map<VertexId, VertexProperties>;
using SecondaryIndex = std::unordered_map<IndexKey, PostingList, IndexKeyHash>;

inline IndexKey makeIndexKey(std::string_view key, const Value& value) {
    return IndexKey{
        std::string(key),
        Value::decode(value.type(), std::string(value.payload())),
    };
}

}  // namespace gpi::detail
