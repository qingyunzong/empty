#pragma once

#include <memory>
#include <stdexcept>
#include <unordered_map>

#include "lora_sgmv/types.hpp"

namespace lora_sgmv {

// Simulated on-disk adapter repository. In a production engine this would be
// an mmap'ed file / object store; here the "disk" tier owns the canonical
// adapter payload and every load pays a simulated transfer cost that the
// cache policy uses as an eviction weight.
class DiskStore {
public:
    void store(std::shared_ptr<AdapterWeights> weights) {
        if (weights == nullptr || weights->spec.id == kNoAdapter) {
            throw std::invalid_argument("DiskStore::store: invalid adapter");
        }
        adapters_[weights->spec.id] = std::move(weights);
    }

    bool contains(AdapterId id) const {
        return adapters_.find(id) != adapters_.end();
    }

    // Simulates a disk read: returns a private copy of the payload and reports
    // the number of (simulated) bytes transferred from disk.
    std::shared_ptr<AdapterWeights> load(AdapterId id, std::size_t& bytes_from_disk) const {
        const auto it = adapters_.find(id);
        if (it == adapters_.end()) {
            throw std::invalid_argument("DiskStore::load: unknown adapter id");
        }
        bytes_from_disk = it->second->bytes();
        return std::make_shared<AdapterWeights>(*it->second);
    }

    // Zero-cost read of the canonical metadata/weights (same-library helper
    // used by the cache to inspect a rank without simulating a transfer).
    const AdapterWeights* peek(AdapterId id) const {
        const auto it = adapters_.find(id);
        return it == adapters_.end() ? nullptr : it->second.get();
    }

    std::size_t size() const { return adapters_.size(); }

private:
    std::unordered_map<AdapterId, std::shared_ptr<AdapterWeights>> adapters_;
};

}  // namespace lora_sgmv
