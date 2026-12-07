#include "seccomp_unotify/types.hpp"

namespace seccomp_unotify {

const char* toString(NotifyState state) noexcept {
    switch (state) {
        case NotifyState::Init:
            return "INIT";
        case NotifyState::Sent:
            return "SENT";
        case NotifyState::Replied:
            return "REPLIED";
        case NotifyState::Dead:
            return "DEAD";
    }
    return "UNKNOWN";
}

bool canTransition(NotifyState from, NotifyState to) noexcept {
    switch (from) {
        case NotifyState::Init:
            return to == NotifyState::Sent;
        case NotifyState::Sent:
            return to == NotifyState::Replied || to == NotifyState::Dead;
        case NotifyState::Replied:
        case NotifyState::Dead:
            return false;
    }
    return false;
}

bool advanceState(NotifyState& state, NotifyState target) noexcept {
    if (!canTransition(state, target)) {
        return false;
    }
    state = target;
    return true;
}

} // namespace seccomp_unotify
