#include "alerteng/alert_engine.hpp"

#include <cstring>

namespace alerteng {

namespace {

constexpr uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

uint64_t fnv1a(const void* data, size_t length, uint64_t hash) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < length; ++i) {
        hash ^= static_cast<uint64_t>(bytes[i]);
        hash *= kFnvPrime;
    }
    return hash;
}

uint64_t fnv1aString(const std::string& value, uint64_t hash) {
    return fnv1a(value.data(), value.size(), hash);
}

uint64_t fnv1aUint64(uint64_t value, uint64_t hash) {
    unsigned char buffer[sizeof(uint64_t)];
    for (size_t i = 0; i < sizeof(uint64_t); ++i) {
        buffer[i] = static_cast<unsigned char>((value >> (8U * i)) & 0xFFU);
    }
    return fnv1a(buffer, sizeof(buffer), hash);
}

}  // namespace

uint64_t labelFingerprint(const Labels& labels) {
    uint64_t hash = kFnvOffset;
    for (const auto& kv : labels) {
        hash = fnv1aString(kv.first, hash);
        hash = fnv1aUint64(static_cast<uint64_t>(kv.first.size()), hash);
        hash = fnv1aString(kv.second, hash);
        hash = fnv1aUint64(static_cast<uint64_t>(kv.second.size()), hash);
    }
    return hash;
}

const char* stateName(AlertState state) {
    switch (state) {
        case AlertState::Inactive:
            return "Inactive";
        case AlertState::Pending:
            return "Pending";
        case AlertState::Firing:
            return "Firing";
        case AlertState::KeepFiring:
            return "KeepFiring";
    }
    return "Unknown";
}

}  // namespace alerteng
