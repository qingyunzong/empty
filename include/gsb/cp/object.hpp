#pragma once

#include "gsb/cp/key.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace gsb::cp {

// Schema-agnostic declarative object. `payload` carries the opaque serialized
// state (JSON, a test token, ...); the engine only reasons about key +
// resourceVersion.
struct Object {
    ObjectKey key;
    std::string rv;
    std::string payload;

    Object() = default;
    Object(ObjectKey object_key, std::string resource_version, std::string state = {})
        : key(std::move(object_key)),
          rv(std::move(resource_version)),
          payload(std::move(state)) {}

    std::string keyString() const { return key.str(); }
};

// Extract the deterministic key from an object. Embedders may supply a custom
// KeyFunc (e.g. composed from metadata labels); the default uses Object::key.
using KeyFunc = std::function<ObjectKey(const Object&)>;

inline ObjectKey defaultKeyFunc(const Object& object) { return object.key; }

// Watch event kinds delivered by the long-lived Watch stream.
enum class EventType {
    Added,
    Modified,
    Deleted,
    Bookmark,
};

const char* toString(EventType type);

// Delta kinds inside DeltaFIFO. `Sync` is a (re)delivery of the latest known
// state from a List/Resync/Replace and is always an upsert.
enum class DeltaType {
    Added,
    Updated,
    Deleted,
    Sync,
};

const char* toString(DeltaType type);

struct WatchEvent {
    EventType type = EventType::Modified;
    Object object;
    // Optional explicit event revision; when empty the object's own rv is used.
    std::string rv;

    std::string eventResourceVersion() const {
        return rv.empty() ? object.rv : rv;
    }
};

// Terminal/error status of a Watch stream. code == 410 denotes the Kubernetes
// "resourceVersion expired / compaction gap" condition that forces a full
// List + atomic Replace rebuild.
struct WatchError {
    int code = 0;
    std::string message;

    bool ok() const { return code == 0; }
    bool gone() const { return code == 410; }
};

// One ordered change record for a single object key.
struct Delta {
    DeltaType type = DeltaType::Updated;
    Object object;
    // True for a synthesized DeletedFinalStateUnknown tombstone: the object
    // was missing from the relist after a 410 gap and only its last locally
    // known state is available. Controllers must still run deletion/finalizer
    // cleanup for the key.
    bool finalStateUnknown = false;
    // Monotonic enqueue sequence assigned by DeltaFIFO (diagnostics/ordering).
    std::uint64_t sequence = 0;

    bool isTombstone() const {
        return type == DeltaType::Deleted && finalStateUnknown;
    }

    std::string keyString() const { return object.key.str(); }
};

using Deltas = std::vector<Delta>;

// Marker payload mirroring client-go's DeletedFinalStateUnknown.
struct DeletedFinalStateUnknown {
    ObjectKey key;
    Object last_known;
    std::string reason;
};

// Result of a consumer Pop callback. Return failure (or throw) to ask the FIFO
// to requeue the batch while preserving increments that arrived meanwhile.
struct ProcessResult {
    bool ok = true;
    std::string error;

    static ProcessResult success() { return ProcessResult{true, {}}; }
    static ProcessResult failure(std::string message) {
        return ProcessResult{false, std::move(message)};
    }
};

using PopCallback = std::function<ProcessResult(const Deltas& batch)>;

} // namespace gsb::cp
