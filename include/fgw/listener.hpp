#pragma once

#include "fgw/config.hpp"

#include <cstdint>

namespace fgw {

// Observer interface for gateway adapters and deterministic test recorders.
// Every callback is invoked with the virtual time at which the event happens.
// The scheduler does not own the listener; the caller must keep it alive.
class Listener {
public:
    virtual ~Listener() = default;

    virtual void onInstanceTransition(Time /*at*/, uint64_t /*instance_id*/,
                                      InstanceState /*from*/,
                                      InstanceState /*to*/) {}

    virtual void onRequestQueued(Time /*at*/, uint64_t /*request_id*/) {}

    virtual void onRequestDispatched(Time /*at*/, uint64_t /*request_id*/,
                                     uint64_t /*instance_id*/) {}

    virtual void onRequestCompleted(Time /*at*/, uint64_t /*request_id*/,
                                     uint64_t /*instance_id*/) {}

    virtual void onRequestTimedOut(Time /*at*/, uint64_t /*request_id*/) {}

    virtual void onRequestRejected(Time /*at*/, uint64_t /*request_id*/,
                                   const char* /*reason*/) {}

    virtual void onGraceArmed(Time /*at*/, Time /*expires_at*/) {}

    virtual void onGraceCancelled(Time /*at*/, const char* /*reason*/) {}

    virtual void onGraceExpired(Time /*at*/) {}

    virtual void onScalingDecision(Time /*at*/, int /*target_instances*/,
                                   int /*created*/, int /*live_serving*/) {}
};

} // namespace fgw
