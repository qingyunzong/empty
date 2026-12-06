#include "drbdal/uuid.hpp"

#include <iomanip>
#include <sstream>

namespace drbdal {

RandomUuidGenerator::RandomUuidGenerator()
    : engine_(std::random_device{}()) {}

Uuid RandomUuidGenerator::next() {
    Uuid value = engine_();
    return value == kZeroUuid ? 1u : value;
}

SequenceUuidGenerator::SequenceUuidGenerator(Uuid start)
    : next_uuid_(start) {}

Uuid SequenceUuidGenerator::next() {
    return next_uuid_++;
}

bool containsUuid(const std::vector<Uuid>& uuids, Uuid value) {
    for (Uuid candidate : uuids) {
        if (candidate == value) {
            return true;
        }
    }
    return false;
}

Uuid NodeState::beginNewGeneration(IUuidGenerator& generator) {
    if (uuids.bitmap != kZeroUuid) {
        uuids.history.insert(uuids.history.begin(), uuids.bitmap);
        if (history_limit > 0u &&
            uuids.history.size() > static_cast<std::size_t>(history_limit)) {
            uuids.history.resize(history_limit);
        }
    }
    uuids.bitmap = uuids.current;
    Uuid fresh = generator.next();
    uuids.current = fresh;
    return fresh;
}

bool NodeState::isDirty() const noexcept {
    return uuids.bitmap != kZeroUuid;
}

std::string uuidToString(Uuid value) {
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << value;
    return out.str();
}

}  // namespace drbdal
