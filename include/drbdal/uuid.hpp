#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace drbdal {

using Uuid = uint64_t;

inline constexpr Uuid kZeroUuid = 0u;

// DRBD-style generation identifiers carried by a node's metadata.
//
// current: generation of the newest data on the node
// bitmap : generation the out-of-sync bitmap refers to (0 if in sync)
// history: older generations still known to this node, newest first
struct UuidSet {
    Uuid current = kZeroUuid;
    Uuid bitmap = kZeroUuid;
    std::vector<Uuid> history;
};

enum class NodeRole { Secondary, Primary };

class IUuidGenerator {
public:
    virtual ~IUuidGenerator() = default;
    virtual Uuid next() = 0;
};

class RandomUuidGenerator : public IUuidGenerator {
public:
    RandomUuidGenerator();
    Uuid next() override;

private:
    std::mt19937_64 engine_;
};

class SequenceUuidGenerator : public IUuidGenerator {
public:
    explicit SequenceUuidGenerator(Uuid start = 1u);
    Uuid next() override;

private:
    Uuid next_uuid_;
};

struct NodeState {
    UuidSet uuids;
    NodeRole role = NodeRole::Secondary;
    uint32_t history_limit = 8u;

    // Rolls a new current generation. The previous current becomes the bitmap
    // generation (and the old bitmap generation moves into history), matching
    // DRBD's generation rollover when a node writes while disconnected.
    Uuid beginNewGeneration(IUuidGenerator& generator);

    bool isDirty() const noexcept;
};

bool containsUuid(const std::vector<Uuid>& uuids, Uuid value);
std::string uuidToString(Uuid value);

}  // namespace drbdal
