#include "lisp/rloc_selector.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace lisp {

namespace {

uint64_t splitmix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

void append_u16(std::vector<uint8_t>& buffer, uint16_t value) {
    buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    buffer.push_back(static_cast<uint8_t>(value & 0xFF));
}

}  // namespace

uint64_t hash_bytes(const uint8_t* data, size_t length) noexcept {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < length; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= 0x100000001b3ULL;
    }
    return splitmix64(hash);
}

uint64_t hash_bytes(const std::vector<uint8_t>& data) noexcept {
    return hash_bytes(data.data(), data.size());
}

uint64_t hash_flow(const Flow& flow) noexcept {
    std::vector<uint8_t> buffer;
    buffer.reserve(64 + flow.opaque.size());

    // Domain separator so flow hashes never collide with raw byte hashes.
    const uint8_t domain[] = {'L', 'I', 'S', 'P', '-', 'F', 'L', 'O', 'W', '1'};
    buffer.insert(buffer.end(), std::begin(domain), std::end(domain));

    buffer.push_back(static_cast<uint8_t>(flow.src.af));
    buffer.insert(buffer.end(), flow.src.bytes.begin(), flow.src.bytes.end());
    buffer.push_back(static_cast<uint8_t>(flow.dst.af));
    buffer.insert(buffer.end(), flow.dst.bytes.begin(), flow.dst.bytes.end());

    append_u16(buffer, flow.src_port);
    append_u16(buffer, flow.dst_port);
    buffer.push_back(flow.protocol);

    append_u16(buffer, static_cast<uint16_t>(flow.opaque.size() > 0xFFFF
                                                 ? 0xFFFF
                                                 : flow.opaque.size()));
    buffer.insert(buffer.end(), flow.opaque.begin(), flow.opaque.end());

    return hash_bytes(buffer.data(), buffer.size());
}

uint32_t encode_locator_status_bits(const std::vector<Locator>& locators) noexcept {
    uint32_t bits = 0;
    for (size_t i = 0; i < locators.size() && i < 32; ++i) {
        if (locators[i].up) {
            bits |= static_cast<uint32_t>(1) << i;  // ordinal numbered from LSB
        }
    }
    return bits;
}

const Locator* RlocSelector::select_by_hash(const std::vector<Locator>& locators,
                                             uint64_t flow_hash) noexcept {
    if (locators.empty()) return nullptr;

    // Distinct usable priorities in ascending order.  Priority 255 is the
    // administrative "never use" value and is excluded before grouping.
    uint8_t priorities[256];
    int priority_count = 0;
    for (const Locator& locator : locators) {
        if (locator.priority == kPriorityNeverUse) continue;
        bool seen = false;
        for (int i = 0; i < priority_count; ++i) {
            if (priorities[i] == locator.priority) {
                seen = true;
                break;
            }
        }
        if (!seen) priorities[priority_count++] = locator.priority;
    }
    std::sort(priorities, priorities + priority_count);

    // Walk priority levels from best (smallest) to worst.  The first level
    // that still has an Up locator is the active set; all-Down primary
    // sets trigger degradation to the next level.
    for (int p = 0; p < priority_count; ++p) {
        uint8_t priority = priorities[p];
        std::vector<const Locator*> active;
        uint64_t total_weight = 0;
        for (const Locator& locator : locators) {
            if (locator.priority != priority || !locator.up) continue;
            active.push_back(&locator);
            total_weight += static_cast<uint64_t>(locator.weight);
        }
        if (active.empty()) continue;  // primary set annihilated -> degrade

        int chosen_index;
        if (total_weight == 0) {
            // All weights zero: fall back to deterministic equal weighting.
            chosen_index = static_cast<int>(flow_hash % static_cast<uint64_t>(active.size()));
        } else {
            // Proportional weighted buckets over the active subset.
            uint64_t bucket = flow_hash % total_weight;
            uint64_t cumulative = 0;
            chosen_index = static_cast<int>(active.size()) - 1;
            for (size_t i = 0; i < active.size(); ++i) {
                cumulative += static_cast<uint64_t>(active[i]->weight);
                if (bucket < cumulative) {
                    chosen_index = static_cast<int>(i);
                    break;
                }
            }
        }
        return active[static_cast<size_t>(chosen_index)];
    }

    return nullptr;  // Every usable priority set is Down (or only 255 exists).
}

void RlocSelector::set_locators(const std::string& key, std::vector<Locator> locators) {
    sets_[key] = std::move(locators);
}

bool RlocSelector::set_locator_up(const std::string& key, const IpAddress& rloc, bool up) {
    auto it = sets_.find(key);
    if (it == sets_.end()) return false;
    for (Locator& locator : it->second) {
        if (locator.rloc == rloc) {
            locator.up = up;
            return true;
        }
    }
    return false;
}

const std::vector<Locator>* RlocSelector::locators(const std::string& key) const {
    auto it = sets_.find(key);
    return it == sets_.end() ? nullptr : &it->second;
}

std::vector<Locator>* RlocSelector::mutable_locators(const std::string& key) {
    auto it = sets_.find(key);
    return it == sets_.end() ? nullptr : &it->second;
}

const Locator* RlocSelector::select(const std::string& key, uint64_t flow_hash) const {
    const std::vector<Locator>* locators = this->locators(key);
    if (locators == nullptr) return nullptr;
    return select_by_hash(*locators, flow_hash);
}

const Locator* RlocSelector::select_flow(const std::string& key, const Flow& flow) const {
    return select(key, hash_flow(flow));
}

void RlocSelector::erase(const std::string& key) { sets_.erase(key); }

void RlocSelector::clear() { sets_.clear(); }

}  // namespace lisp
