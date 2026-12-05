#pragma once

#include "ribbon/ribbon.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ribbon {

struct RibbonFilterConfig {
    uint8_t fingerprint_bits = 8;
    uint32_t primary_overload_permille = 1030;
    uint32_t seed_attempts = 4;
    uint64_t seed = 0x524942424f4e3137ULL;
    uint32_t bump_block_width = 16;
    uint32_t fallback_seed_attempts = 3;
    bool enable_bumping = true;
};

struct RibbonBuildStats {
    size_t key_count = 0;
    uint32_t primary_slots = 0;
    uint32_t seed_attempts_used = 0;
    size_t primary_conflicts = 0;
    size_t bumped_keys = 0;
    size_t bump_boundaries = 0;
    uint32_t fallback_tiers = 0;
    size_t emergency_keys = 0;
    uint64_t primary_elimination_steps = 0;
    uint32_t primary_max_chain = 0;
    size_t compact_payload_bytes = 0;
    double bits_per_key = 0.0;
};

inline void writeBinaryU8(std::vector<uint8_t>& output, uint8_t value) {
    output.push_back(value);
}

inline void writeBinaryU16(std::vector<uint8_t>& output, uint16_t value) {
    for (unsigned shift = 0; shift < 16U; shift += 8U) {
        output.push_back(static_cast<uint8_t>((value >> shift) & 0xffU));
    }
}

inline void writeBinaryU32(std::vector<uint8_t>& output, uint32_t value) {
    for (unsigned shift = 0; shift < 32U; shift += 8U) {
        output.push_back(static_cast<uint8_t>((value >> shift) & 0xffU));
    }
}

inline void writeBinaryU64(std::vector<uint8_t>& output, uint64_t value) {
    for (unsigned shift = 0; shift < 64U; shift += 8U) {
        output.push_back(static_cast<uint8_t>((value >> shift) & 0xffULL));
    }
}

class BinaryReader {
public:
    BinaryReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    uint8_t readU8() {
        require(1U);
        return data_[position_++];
    }

    uint16_t readU16() {
        uint16_t value = 0;
        for (unsigned shift = 0; shift < 16U; shift += 8U) {
            const uint16_t byte = readU8();
            value = static_cast<uint16_t>(
                value | static_cast<uint16_t>(byte << shift));
        }
        return value;
    }

    uint32_t readU32() {
        uint32_t value = 0;
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            value |= static_cast<uint32_t>(readU8()) << shift;
        }
        return value;
    }

    uint64_t readU64() {
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 64U; shift += 8U) {
            value |= static_cast<uint64_t>(readU8()) << shift;
        }
        return value;
    }

    const uint8_t* readBytes(size_t length) {
        require(length);
        const uint8_t* result = data_ + position_;
        position_ += length;
        return result;
    }

private:
    void require(size_t length) const {
        if (length > size_ - position_) {
            throw std::runtime_error("Ribbon serialization image is truncated");
        }
    }

    const uint8_t* data_;
    size_t size_;
    size_t position_ = 0;
};

class RibbonFilter {
public:
    struct BumpBoundary {
        uint32_t begin = 0;
        uint32_t end = 0;
    };

    RibbonFilter() = default;

    explicit RibbonFilter(RibbonFilterConfig config) : config_(std::move(config)) {
        validateConfig();
    }

    template <typename KeyContainer>
    bool build(const KeyContainer& keys) {
        validateConfig();
        stats_ = RibbonBuildStats{};
        boundaries_.clear();
        fallback_tiers_.clear();
        emergency_keys_.clear();
        built_ = false;

        stats_.key_count = keys.size();
        if (keys.empty()) {
            built_ = true;
            stats_.compact_payload_bytes = compactPayloadBytes();
            return true;
        }

        const uint32_t primary_slots = computePrimarySlots(keys.size());
        stats_.primary_slots = primary_slots;

        PrimaryCandidate best;
        bool has_best = false;

        for (uint32_t attempt = 0; attempt < config_.seed_attempts; ++attempt) {
            const uint64_t seed = nextPrimarySeed(attempt);
            RibbonSystem system(primary_slots, config_.fingerprint_bits);
            std::vector<Conflict> conflicts;

            for (size_t key_index = 0; key_index < keys.size(); ++key_index) {
                const Equation equation = makeEquation(
                    keys[key_index], config_.fingerprint_bits, seed, primary_slots);
                if (!system.insert(equation)) {
                    conflicts.push_back(Conflict{key_index, equation});
                }
            }

            PrimaryCandidate candidate;
            candidate.seed = seed;
            candidate.layer = RibbonLayer::fromSystem(system);
            candidate.conflicts = std::move(conflicts);
            candidate.elimination_steps = system.eliminationSteps();
            candidate.max_chain = system.maxChainLength();

            stats_.seed_attempts_used = attempt + 1U;
            if (!has_best || candidate.conflicts.size() < best.conflicts.size()) {
                best = std::move(candidate);
                has_best = true;
            }

            if (best.conflicts.empty()) {
                break;
            }
        }

        if (!has_best) {
            throw std::runtime_error("Ribbon construction produced no candidate");
        }

        primary_seed_ = best.seed;
        primary_layer_ = std::move(best.layer);
        stats_.primary_conflicts = best.conflicts.size();
        stats_.primary_elimination_steps = best.elimination_steps;
        stats_.primary_max_chain = best.max_chain;

        if (!config_.enable_bumping || best.conflicts.empty()) {
            stats_.compact_payload_bytes = compactPayloadBytes();
            stats_.bits_per_key = bitsPerKey();
            built_ = best.conflicts.empty();
            return built_;
        }

        buildBumpRouting(best.conflicts, primary_slots);
        std::vector<size_t> pending;
        pending.reserve(best.conflicts.size());
        for (const Conflict& conflict : best.conflicts) {
            pending.push_back(conflict.key_index);
        }
        stats_.bumped_keys = pending.size();

        buildFallbackTiers(keys, pending);

        stats_.compact_payload_bytes = compactPayloadBytes();
        stats_.bits_per_key = bitsPerKey();
        built_ = true;
        return true;
    }

    bool contains(std::string_view key) const {
        if (!built_) {
            return false;
        }

        const Equation primary_equation = makeEquation(
            key, config_.fingerprint_bits, primary_seed_, primary_layer_.slotCount());
        if (primary_layer_.matchesEquation(primary_equation)) {
            return true;
        }

        if (!containsBumpBoundary(primary_equation.start)) {
            return false;
        }

        for (const FallbackTier& tier : fallback_tiers_) {
            const Equation fallback_equation = makeEquation(
                key, config_.fingerprint_bits, tier.seed, tier.layer.slotCount());
            if (tier.layer.matchesEquation(fallback_equation)) {
                return true;
            }
        }

        if (!emergency_keys_.empty()) {
            const std::string key_string(key);
            return emergency_keys_.find(key_string) != emergency_keys_.end();
        }

        return false;
    }

    const RibbonBuildStats& stats() const noexcept {
        return stats_;
    }

    const RibbonFilterConfig& config() const noexcept {
        return config_;
    }

    bool built() const noexcept {
        return built_;
    }

    size_t compactBytes() const noexcept {
        return compactPayloadBytes();
    }

    size_t boundaryCount() const noexcept {
        return boundaries_.size();
    }

    const std::vector<BumpBoundary>& boundaries() const noexcept {
        return boundaries_;
    }

    std::vector<uint8_t> serialize() const {
        std::vector<uint8_t> output;
        output.reserve(compactPayloadBytes() + 512U);

        output.push_back(static_cast<uint8_t>('R'));
        output.push_back(static_cast<uint8_t>('B'));
        output.push_back(static_cast<uint8_t>('N'));
        output.push_back(static_cast<uint8_t>('1'));
        writeBinaryU16(output, 1U);
        writeBinaryU16(output, 0U);

        writeBinaryU8(output, config_.fingerprint_bits);
        writeBinaryU32(output, config_.primary_overload_permille);
        writeBinaryU32(output, config_.seed_attempts);
        writeBinaryU64(output, config_.seed);
        writeBinaryU32(output, config_.bump_block_width);
        writeBinaryU32(output, config_.fallback_seed_attempts);
        writeBinaryU64(output, static_cast<uint64_t>(stats_.key_count));

        writeBinaryU64(output, primary_seed_);
        writeSerializedLayer(output, primary_layer_);

        writeBinaryU32(output, static_cast<uint32_t>(boundaries_.size()));
        for (const BumpBoundary& boundary : boundaries_) {
            writeBinaryU32(output, boundary.begin);
            writeBinaryU32(output, boundary.end);
        }

        writeBinaryU32(output, static_cast<uint32_t>(fallback_tiers_.size()));
        for (const FallbackTier& tier : fallback_tiers_) {
            writeBinaryU64(output, tier.seed);
            writeSerializedLayer(output, tier.layer);
        }

        writeBinaryU32(output, static_cast<uint32_t>(emergency_keys_.size()));
        for (const std::string& key : emergency_keys_) {
            writeBinaryU32(output, static_cast<uint32_t>(key.size()));
            output.insert(output.end(), key.begin(), key.end());
        }

        return output;
    }

    static RibbonFilter deserialize(const std::vector<uint8_t>& image) {
        return deserialize(image.data(), image.size());
    }

    static RibbonFilter deserialize(const uint8_t* data, size_t size) {
        BinaryReader reader(data, size);
        const uint8_t magic0 = reader.readU8();
        const uint8_t magic1 = reader.readU8();
        const uint8_t magic2 = reader.readU8();
        const uint8_t magic3 = reader.readU8();
        if (magic0 != static_cast<uint8_t>('R') ||
            magic1 != static_cast<uint8_t>('B') ||
            magic2 != static_cast<uint8_t>('N') ||
            magic3 != static_cast<uint8_t>('1')) {
            throw std::invalid_argument("not a RibbonFilter image");
        }

        const uint16_t version = reader.readU16();
        if (version != 1U) {
            throw std::runtime_error("unsupported RibbonFilter serialization version");
        }
        (void)reader.readU16();

        RibbonFilter filter;
        filter.config_.fingerprint_bits = reader.readU8();
        filter.config_.primary_overload_permille = reader.readU32();
        filter.config_.seed_attempts = reader.readU32();
        filter.config_.seed = reader.readU64();
        filter.config_.bump_block_width = reader.readU32();
        filter.config_.fallback_seed_attempts = reader.readU32();
        filter.stats_.key_count = static_cast<size_t>(reader.readU64());
        filter.validateConfig();

        filter.built_ = true;
        filter.primary_seed_ = reader.readU64();
        filter.primary_layer_ = readSerializedLayer(reader);

        const uint32_t boundary_count = reader.readU32();
        filter.boundaries_.reserve(boundary_count);
        for (uint32_t index = 0; index < boundary_count; ++index) {
            const uint32_t begin = reader.readU32();
            const uint32_t end = reader.readU32();
            filter.boundaries_.push_back(BumpBoundary{begin, end});
        }

        const uint32_t tier_count = reader.readU32();
        filter.fallback_tiers_.reserve(tier_count);
        for (uint32_t index = 0; index < tier_count; ++index) {
            const uint64_t seed = reader.readU64();
            RibbonLayer layer = readSerializedLayer(reader);
            filter.fallback_tiers_.push_back(FallbackTier{std::move(layer), seed});
        }

        const uint32_t emergency_count = reader.readU32();
        for (uint32_t index = 0; index < emergency_count; ++index) {
            const uint32_t key_length = reader.readU32();
            const uint8_t* key_bytes = reader.readBytes(static_cast<size_t>(key_length));
            filter.emergency_keys_.emplace(
                reinterpret_cast<const char*>(key_bytes),
                static_cast<size_t>(key_length));
        }

        return filter;
    }

private:
    struct Conflict {
        size_t key_index;
        Equation equation;
    };

    struct PrimaryCandidate {
        uint64_t seed = 0;
        RibbonLayer layer;
        std::vector<Conflict> conflicts;
        uint64_t elimination_steps = 0;
        uint32_t max_chain = 0;
    };

    struct FallbackTier {
        RibbonLayer layer;
        uint64_t seed = 0;
    };

    struct TierCandidate {
        RibbonLayer layer;
        uint64_t seed = 0;
        std::vector<size_t> failed;
    };

    void validateConfig() const {
        if (config_.fingerprint_bits < 1 ||
            config_.fingerprint_bits > kMaxFingerprintBits) {
            throw std::invalid_argument("fingerprint_bits must be in [1, 32]");
        }
        if (config_.seed_attempts == 0 || config_.fallback_seed_attempts == 0) {
            throw std::invalid_argument("seed attempts must be positive");
        }
        if (config_.primary_overload_permille == 0) {
            throw std::invalid_argument("primary_overload_permille must be positive");
        }
        if (config_.bump_block_width == 0 ||
            config_.bump_block_width > kRibbonWidth) {
            throw std::invalid_argument("bump_block_width must be in [1, 64]");
        }
    }

    uint32_t computePrimarySlots(size_t key_count) const {
        const uint64_t scaled =
            static_cast<uint64_t>(key_count) *
            static_cast<uint64_t>(config_.primary_overload_permille);
        uint64_t slots = (scaled + 999ULL) / 1000ULL;
        slots = std::max<uint64_t>(slots, static_cast<uint64_t>(kRibbonWidth));
        if (slots > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("primary slot count exceeds uint32_t range");
        }
        return static_cast<uint32_t>(slots);
    }

    uint64_t nextPrimarySeed(uint32_t attempt) const {
        return splitmix64(config_.seed + static_cast<uint64_t>(attempt) *
                                           0x9e3779b97f4a7c15ULL +
                           0x123456789abcdef0ULL);
    }

    uint64_t nextFallbackSeed(uint32_t tier, uint32_t attempt) const {
        return splitmix64(config_.seed ^
                          (static_cast<uint64_t>(tier + 1U) *
                           0xd6e8feb86659fd93ULL) ^
                          (static_cast<uint64_t>(attempt + 1U) *
                           0x94d049bb133111ebULL) ^
                          0x726962626f6e5f32ULL);
    }

    void buildBumpRouting(const std::vector<Conflict>& conflicts,
                          uint32_t primary_slots) {
        const uint32_t block_width = config_.bump_block_width;
        std::vector<BumpBoundary> raw;
        raw.reserve(conflicts.size());

        for (const Conflict& conflict : conflicts) {
            const uint32_t begin =
                (conflict.equation.start / block_width) * block_width;
            const uint32_t end = std::min(primary_slots, begin + block_width);
            raw.push_back(BumpBoundary{begin, end});
        }

        std::sort(raw.begin(), raw.end(),
                  [](const BumpBoundary& left, const BumpBoundary& right) {
                      return left.begin < right.begin;
                  });

        boundaries_.reserve(raw.size());
        for (const BumpBoundary& boundary : raw) {
            if (boundaries_.empty() || boundary.begin > boundaries_.back().end) {
                boundaries_.push_back(boundary);
            } else {
                boundaries_.back().end =
                    std::max(boundaries_.back().end, boundary.end);
            }
        }
        stats_.bump_boundaries = boundaries_.size();
    }

    template <typename KeyContainer>
    void buildFallbackTiers(const KeyContainer& keys,
                            std::vector<size_t>& pending) {
        static constexpr uint32_t kSlotMultiplierPermille[] = {
            1250U, 1500U, 2000U, 3000U, 5000U, 8000U,
            12000U, 16000U, 24000U, 32000U, 48000U, 64000U};

        for (uint32_t tier = 0; tier < 12U && !pending.empty(); ++tier) {
            const uint32_t multiplier_index =
                std::min<uint32_t>(tier,
                                   static_cast<uint32_t>(
                                       sizeof(kSlotMultiplierPermille) /
                                       sizeof(kSlotMultiplierPermille[0])) -
                                   1U);
            const uint32_t tier_slots =
                fallbackSlotCount(pending.size(), kSlotMultiplierPermille[multiplier_index]);

            TierCandidate best_tier;
            bool has_best_tier = false;

            for (uint32_t attempt = 0; attempt < config_.fallback_seed_attempts;
                 ++attempt) {
                const uint64_t seed = nextFallbackSeed(tier, attempt);
                RibbonSystem system(tier_slots, config_.fingerprint_bits);
                std::vector<size_t> failed;
                failed.reserve(pending.size());

                for (size_t key_index : pending) {
                    const Equation equation = makeEquation(
                        keys[key_index], config_.fingerprint_bits, seed, tier_slots);
                    if (!system.insert(equation)) {
                        failed.push_back(key_index);
                    }
                }

                TierCandidate candidate;
                candidate.seed = seed;
                candidate.layer = RibbonLayer::fromSystem(system);
                candidate.failed = std::move(failed);

                if (!has_best_tier ||
                    candidate.failed.size() < best_tier.failed.size()) {
                    best_tier = std::move(candidate);
                    has_best_tier = true;
                }

                if (best_tier.failed.empty()) {
                    break;
                }
            }

            if (!has_best_tier) {
                throw std::runtime_error("fallback Ribbon construction failed");
            }

            fallback_tiers_.push_back(
                FallbackTier{std::move(best_tier.layer), best_tier.seed});
            ++stats_.fallback_tiers;
            pending = std::move(best_tier.failed);
        }

        if (!pending.empty()) {
            emergency_keys_.reserve(pending.size());
            for (size_t key_index : pending) {
                emergency_keys_.insert(std::string(keys[key_index]));
            }
            stats_.emergency_keys = emergency_keys_.size();
        }
    }

    static uint32_t fallbackSlotCount(size_t pending_count, uint32_t multiplier_permille) {
        const uint64_t scaled =
            static_cast<uint64_t>(pending_count) *
            static_cast<uint64_t>(multiplier_permille);
        const uint64_t expanded = (scaled + 999ULL) / 1000ULL;
        const uint64_t slots = std::max<uint64_t>(
            static_cast<uint64_t>(kRibbonWidth),
            expanded + static_cast<uint64_t>(kRibbonWidth));
        if (slots > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("fallback slot count exceeds uint32_t range");
        }
        return static_cast<uint32_t>(slots);
    }

    bool containsBumpBoundary(uint32_t start) const {
        auto iterator = std::upper_bound(
            boundaries_.begin(), boundaries_.end(), start,
            [](uint32_t value, const BumpBoundary& boundary) {
                return value < boundary.begin;
            });
        if (iterator == boundaries_.begin()) {
            return false;
        }
        --iterator;
        return start < iterator->end;
    }

    size_t compactPayloadBytes() const noexcept {
        size_t total = primary_layer_.payloadBytes();
        for (const FallbackTier& tier : fallback_tiers_) {
            total += tier.layer.payloadBytes();
            total += sizeof(uint64_t);
        }
        total += boundaries_.size() * sizeof(BumpBoundary);
        return total;
    }

    double bitsPerKey() const {
        if (stats_.key_count == 0) {
            return 0.0;
        }
        return static_cast<double>(compactPayloadBytes()) * 8.0 /
               static_cast<double>(stats_.key_count);
    }

    static void writeSerializedLayer(std::vector<uint8_t>& output,
                                      const RibbonLayer& layer) {
        writeBinaryU32(output, layer.slotCount());
        writeBinaryU8(output, layer.fingerprintBits());
        const std::vector<uint64_t>& words = layer.packedSolution().words();
        writeBinaryU64(output, static_cast<uint64_t>(words.size()));
        for (uint64_t word : words) {
            writeBinaryU64(output, word);
        }
    }

    static RibbonLayer readSerializedLayer(BinaryReader& reader) {
        const uint32_t slots = reader.readU32();
        const uint8_t bits = reader.readU8();
        const uint64_t word_count = reader.readU64();
        if (word_count > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            throw std::runtime_error("serialized packed word count is too large");
        }

        std::vector<uint64_t> words;
        words.reserve(static_cast<size_t>(word_count));
        for (uint64_t index = 0; index < word_count; ++index) {
            words.push_back(reader.readU64());
        }

        BitPackedWords packed =
            BitPackedWords::fromRawWords(slots, bits, std::move(words));
        return RibbonLayer(slots, bits, std::move(packed));
    }

    RibbonFilterConfig config_;
    bool built_ = false;
    uint64_t primary_seed_ = 0;
    RibbonLayer primary_layer_;
    std::vector<BumpBoundary> boundaries_;
    std::vector<FallbackTier> fallback_tiers_;
    std::unordered_set<std::string> emergency_keys_;
    RibbonBuildStats stats_;
};

}  // namespace ribbon
