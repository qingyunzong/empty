#include "lisp/map_cache.hpp"

#include <algorithm>

namespace lisp {

const char* negative_action_name(NegativeAction action) noexcept {
    switch (action) {
        case NegativeAction::NativelyForward: return "Natively-Forward";
        case NegativeAction::SendMapRequest: return "Send-Map-Request";
        case NegativeAction::Drop: return "Drop";
        case NegativeAction::NoAction: return "No-Action";
    }
    return "Unknown";
}

NegativeAction negative_action_from_wire(uint8_t wire_code) noexcept {
    switch (wire_code & 0x3u) {
        case 1: return NegativeAction::NativelyForward;
        case 2: return NegativeAction::SendMapRequest;
        case 3: return NegativeAction::Drop;
        default: return NegativeAction::NoAction;
    }
}

uint8_t negative_action_to_wire(NegativeAction action) noexcept {
    switch (action) {
        case NegativeAction::NativelyForward: return 1;
        case NegativeAction::SendMapRequest: return 2;
        case NegativeAction::Drop: return 3;
        case NegativeAction::NoAction: return 0;
    }
    return 0;
}

bool CacheEntry::has_usable_locator() const noexcept {
    for (const Locator& locator : locators) {
        if (locator.priority != kPriorityNeverUse) return true;
    }
    return false;
}

namespace {

RadixTrie<32, CacheEntry>::Key key4(const IpPrefix& prefix) {
    RadixTrie<32, CacheEntry>::Key key{};
    const auto& bytes = prefix.address.bytes;
    for (int i = 0; i < 4; ++i) key[i] = bytes[i];
    return key;
}

RadixTrie<128, CacheEntry>::Key key16(const IpPrefix& prefix) {
    return prefix.address.bytes;
}

RadixTrie<32, CacheEntry>::Key lookup_key4(const IpAddress& address) {
    RadixTrie<32, CacheEntry>::Key key{};
    for (int i = 0; i < 4; ++i) key[i] = address.bytes[i];
    return key;
}

RadixTrie<128, CacheEntry>::Key lookup_key16(const IpAddress& address) {
    return address.bytes;
}

CacheEntry make_entry(const IpPrefix& prefix, Duration ttl, TimePoint now) {
    CacheEntry entry;
    entry.prefix = prefix.normalized();
    entry.ttl = ttl;
    entry.created_at = now;
    entry.expires_at = now + ttl;
    return entry;
}

}  // namespace

MapCache::MapCache() : clock_(default_clock()) {}

MapCache::MapCache(std::shared_ptr<Clock> clock) : clock_(std::move(clock)) {
    if (!clock_) clock_ = default_clock();
}

void MapCache::set_clock(std::shared_ptr<Clock> clock) {
    clock_ = clock ? std::move(clock) : default_clock();
}

void MapCache::insert_mapping(const IpPrefix& prefix, std::vector<Locator> locators,
                              Duration ttl, uint16_t map_version, bool authoritative) {
    IpPrefix normalized = prefix.normalized();
    CacheEntry entry = make_entry(normalized, ttl, clock_->now());
    entry.negative = false;
    entry.locators = std::move(locators);
    entry.map_version = map_version & kMapVersionMask12;
    entry.authoritative = authoritative;

    if (normalized.family() == AddressFamily::IPv4) {
        trie_v4_.insert(key4(normalized), normalized.length, std::move(entry));
    } else {
        trie_v6_.insert(key16(normalized), normalized.length, std::move(entry));
    }
}

void MapCache::insert_negative(const IpPrefix& prefix, NegativeAction action,
                               Duration ttl, bool authoritative, uint16_t map_version) {
    IpPrefix normalized = prefix.normalized();
    CacheEntry entry = make_entry(normalized, ttl, clock_->now());
    entry.negative = true;
    entry.action = action;
    entry.authoritative = authoritative;
    entry.map_version = map_version & kMapVersionMask12;

    if (normalized.family() == AddressFamily::IPv4) {
        trie_v4_.insert(key4(normalized), normalized.length, std::move(entry));
    } else {
        trie_v6_.insert(key16(normalized), normalized.length, std::move(entry));
    }
}

void MapCache::apply_map_reply(const MapReplyUpdate& reply) {
    if (reply.negative) {
        insert_negative(reply.prefix, reply.action, reply.ttl, reply.authoritative,
                        reply.map_version);
        return;
    }
    insert_mapping(reply.prefix, reply.locators, reply.ttl, reply.map_version,
                   reply.authoritative);
}

const CacheEntry* MapCache::lookup(const IpAddress& address) const {
    return lookup(address, clock_->now());
}

const CacheEntry* MapCache::lookup(const IpAddress& address, TimePoint now) const {
    if (address.is_ipv4()) {
        auto key = lookup_key4(address);
        return trie_v4_.longest_match_if(key, [now](const CacheEntry& entry) {
            return !entry.is_expired(now);
        });
    }
    auto key = lookup_key16(address);
    return trie_v6_.longest_match_if(key, [now](const CacheEntry& entry) {
        return !entry.is_expired(now);
    });
}

const CacheEntry* MapCache::find_exact(const IpPrefix& prefix) const {
    IpPrefix normalized = prefix.normalized();
    if (normalized.family() == AddressFamily::IPv4) {
        return trie_v4_.exact_match(key4(normalized), normalized.length);
    }
    return trie_v6_.exact_match(key16(normalized), normalized.length);
}

bool MapCache::set_locator_up(const IpPrefix& prefix, const IpAddress& rloc, bool up) {
    IpPrefix normalized = prefix.normalized();
    CacheEntry* entry = nullptr;
    if (normalized.family() == AddressFamily::IPv4) {
        entry = trie_v4_.exact_match(key4(normalized), normalized.length);
    } else {
        entry = trie_v6_.exact_match(key16(normalized), normalized.length);
    }
    if (entry == nullptr || entry->negative) return false;
    for (Locator& locator : entry->locators) {
        if (locator.rloc == rloc) {
            locator.up = up;
            return true;
        }
    }
    return false;
}

bool MapCache::erase(const IpPrefix& prefix) {
    IpPrefix normalized = prefix.normalized();
    if (normalized.family() == AddressFamily::IPv4) {
        return trie_v4_.erase(key4(normalized), normalized.length);
    }
    return trie_v6_.erase(key16(normalized), normalized.length);
}

size_t MapCache::purge_expired() { return purge_expired(clock_->now()); }

size_t MapCache::purge_expired(TimePoint now) {
    std::vector<IpPrefix> expired;
    trie_v4_.for_each([&](int, const TrieV4::Key&, const CacheEntry& entry) {
        if (entry.is_expired(now)) expired.push_back(entry.prefix);
    });
    trie_v6_.for_each([&](int, const TrieV6::Key&, const CacheEntry& entry) {
        if (entry.is_expired(now)) expired.push_back(entry.prefix);
    });
    for (const IpPrefix& prefix : expired) {
        erase(prefix);
    }
    return expired.size();
}

size_t MapCache::size() const noexcept { return trie_v4_.size() + trie_v6_.size(); }

bool MapCache::empty() const noexcept { return trie_v4_.empty() && trie_v6_.empty(); }

void MapCache::clear() {
    trie_v4_.clear();
    trie_v6_.clear();
}

std::vector<const CacheEntry*> MapCache::snapshot() const {
    std::vector<const CacheEntry*> result;
    trie_v4_.for_each([&](int, const TrieV4::Key&, const CacheEntry& entry) {
        result.push_back(&entry);
    });
    trie_v6_.for_each([&](int, const TrieV6::Key&, const CacheEntry& entry) {
        result.push_back(&entry);
    });
    return result;
}

const Locator* select_from_entry(const CacheEntry& entry, uint64_t flow_hash) noexcept {
    return RlocSelector::select_by_hash(entry.locators, flow_hash);
}

const Locator* select_flow_from_entry(const CacheEntry& entry, const Flow& flow) noexcept {
    return RlocSelector::select_flow(entry.locators, flow);
}

}  // namespace lisp
