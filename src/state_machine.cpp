#include "erps/state_machine.hpp"

#include <algorithm>
#include <limits>

namespace erps {
namespace {

constexpr std::size_t timerIndex(TimerId timer) noexcept {
    return static_cast<std::size_t>(timer);
}

constexpr std::size_t portIndex(Port port) noexcept {
    return static_cast<std::size_t>(port);
}

void appendActions(Actions& destination, const Actions& source) noexcept {
    for (std::size_t i = 0; i < source.count; ++i) {
        destination.add(source[i]);
    }
}

Action transmitAction(Port port, const RapsPdu& pdu) noexcept {
    Action action{};
    action.kind = ActionKind::Transmit;
    action.port = port;
    action.pdu = pdu;
    return action;
}

Action portAction(ActionKind kind, Port port) noexcept {
    Action action{};
    action.kind = kind;
    action.port = port;
    return action;
}

}  // namespace

const char* toString(State state) noexcept {
    switch (state) {
        case State::Idle: return "Idle";
        case State::Protection: return "Protection";
        case State::ManualSwitch: return "Manual Switch";
        case State::ForcedSwitch: return "Forced Switch";
        case State::Pending: return "Pending";
    }
    return "Unknown";
}

const char* toString(Port port) noexcept {
    switch (port) {
        case Port::West: return "West";
        case Port::East: return "East";
    }
    return "Unknown";
}

const char* toString(RingRole role) noexcept {
    switch (role) {
        case RingRole::Normal: return "Normal";
        case RingRole::RplOwner: return "RPL Owner";
        case RingRole::RplNeighbour: return "RPL Neighbour";
    }
    return "Unknown";
}

const char* toString(Request request) noexcept {
    switch (request) {
        case Request::Nr: return "R-APS(NR)";
        case Request::Sf: return "R-APS(SF)";
        case Request::Fs: return "R-APS(FS)";
        case Request::Ms: return "R-APS(MS)";
        case Request::Event: return "R-APS(Event)";
    }
    return "R-APS(Unknown)";
}

const char* toString(Command command) noexcept {
    switch (command) {
        case Command::None: return "None";
        case Command::ManualSwitch: return "Manual Switch";
        case Command::ForcedSwitch: return "Forced Switch";
        case Command::Clear: return "Clear";
    }
    return "Unknown";
}

const char* toString(RequestClass request) noexcept {
    switch (request) {
        case RequestClass::Clear: return "Clear";
        case RequestClass::ForcedSwitch: return "FS";
        case RequestClass::RapsForcedSwitch: return "R-APS(FS)";
        case RequestClass::LocalSignalFail: return "Local SF";
        case RequestClass::LocalClearSignalFail: return "Local Clear SF";
        case RequestClass::RapsSignalFail: return "R-APS(SF)";
        case RequestClass::RapsManualSwitch: return "R-APS(MS)";
        case RequestClass::ManualSwitch: return "MS";
        case RequestClass::TimerExpiry: return "WTR/WTB Expires";
        case RequestClass::RapsNoRequestRplBlocked: return "R-APS(NR, RB)";
        case RequestClass::RapsNoRequest: return "R-APS(NR)";
    }
    return "Unknown";
}

const char* toString(ActionKind kind) noexcept {
    switch (kind) {
        case ActionKind::Transmit: return "Transmit";
        case ActionKind::BlockPort: return "BlockPort";
        case ActionKind::UnblockPort: return "UnblockPort";
        case ActionKind::FlushFdb: return "FlushFdb";
        case ActionKind::StateChange: return "StateChange";
    }
    return "Unknown";
}

Engine::Engine(NodeConfig config, std::uint64_t now_ms)
    : config_(config), now_(now_ms) {
    if (config_.raps_interval_ms == 0) {
        config_.raps_interval_ms = 5000;
    }
    if (config_.timers.wtb_ms == 0) {
        config_.timers.wtb_ms = 1;
    }
    if (config_.timers.wtr_ms == 0) {
        config_.timers.wtr_ms = 1;
    }
    next_periodic_ = now_ + config_.raps_interval_ms;
}

bool Engine::timerRunning(TimerId timer) const noexcept {
    if (timer == TimerId::Count) {
        return false;
    }
    return timers_[timerIndex(timer)].running;
}

std::uint64_t Engine::timerDeadline(TimerId timer) const noexcept {
    if (timer == TimerId::Count) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return timers_[timerIndex(timer)].deadline;
}

std::uint64_t Engine::nextDeadline() const noexcept {
    std::uint64_t next = next_periodic_;
    for (std::size_t i = 0; i < timers_.size(); ++i) {
        if (timers_[i].running) {
            next = std::min(next, timers_[i].deadline);
        }
    }
    return next;
}

Port Engine::defaultCommandPort() const noexcept {
    if (config_.role == RingRole::RplOwner ||
        config_.role == RingRole::RplNeighbour) {
        return config_.rpl_port;
    }
    return Port::West;
}

void Engine::advanceClock(std::uint64_t now_ms) noexcept {
    now_ = now_ms;
}

void Engine::startTimer(TimerId timer, std::uint32_t duration_ms) noexcept {
    if (timer == TimerId::Count || duration_ms == 0) {
        return;
    }
    Timer& entry = timers_[timerIndex(timer)];
    entry.running = true;
    entry.deadline = now_ + duration_ms;
}

void Engine::stopTimer(TimerId timer) noexcept {
    if (timer == TimerId::Count) {
        return;
    }
    timers_[timerIndex(timer)].running = false;
    timers_[timerIndex(timer)].deadline = 0;
}

bool Engine::remoteHas(Request request) const noexcept {
    for (const RemoteRequest& remote : remote_) {
        if (remote.valid && remote.request == request) {
            return true;
        }
    }
    return false;
}

bool Engine::hasRemoteSwitchingFromOther() const noexcept {
    const bool self_id_is_set =
        config_.node_id[0] != 0 || config_.node_id[1] != 0 ||
        config_.node_id[2] != 0 || config_.node_id[3] != 0 ||
        config_.node_id[4] != 0 || config_.node_id[5] != 0;
    for (const RemoteRequest& remote : remote_) {
        if (!remote.valid ||
            (self_id_is_set && remote.node_id == config_.node_id)) {
            continue;
        }
        if (remote.request == Request::Sf || remote.request == Request::Fs ||
            remote.request == Request::Ms) {
            return true;
        }
    }
    return false;
}

bool Engine::hasRemoteForcedSwitchFromOther() const noexcept {
    const bool self_id_is_set =
        config_.node_id[0] != 0 || config_.node_id[1] != 0 ||
        config_.node_id[2] != 0 || config_.node_id[3] != 0 ||
        config_.node_id[4] != 0 || config_.node_id[5] != 0;
    for (const RemoteRequest& remote : remote_) {
        if (remote.valid && remote.request == Request::Fs &&
            (!self_id_is_set || remote.node_id != config_.node_id)) {
            return true;
        }
    }
    return false;
}

bool Engine::hasSwitchingRequest() const noexcept {
    if (local_command_ == Command::ForcedSwitch ||
        local_command_ == Command::ManualSwitch) {
        return true;
    }
    if (hasLocalSignalFail()) {
        return true;
    }
    return remoteHas(Request::Sf) || remoteHas(Request::Fs) ||
           remoteHas(Request::Ms);
}

bool Engine::hasRecoveryHold() const noexcept {
    return local_clear_active_ || recovery_pending_ ||
           timers_[timerIndex(TimerId::Wtr)].running ||
           timers_[timerIndex(TimerId::Wtb)].running;
}

RequestClass Engine::effectiveRequestClass() const noexcept {
    RequestClass best = RequestClass::RapsNoRequest;
    std::uint8_t best_priority = priorityOf(best);

    auto consider = [&](RequestClass candidate) {
        const std::uint8_t priority = priorityOf(candidate);
        if (priority < best_priority) {
            best = candidate;
            best_priority = priority;
        }
    };

    if (local_command_ == Command::ForcedSwitch) {
        consider(RequestClass::ForcedSwitch);
    }
    if (local_command_ == Command::ManualSwitch) {
        consider(RequestClass::ManualSwitch);
    }

    for (const RemoteRequest& remote : remote_) {
        if (!remote.valid) {
            continue;
        }
        switch (remote.request) {
            case Request::Sf:
                consider(RequestClass::RapsSignalFail);
                break;
            case Request::Fs:
                consider(RequestClass::RapsForcedSwitch);
                break;
            case Request::Ms:
                consider(RequestClass::RapsManualSwitch);
                break;
            case Request::Nr:
                consider(remote.rb ? RequestClass::RapsNoRequestRplBlocked
                                   : RequestClass::RapsNoRequest);
                break;
            case Request::Event:
                break;
        }
    }

    if (hasLocalSignalFail()) {
        consider(RequestClass::LocalSignalFail);
    }
    if (local_clear_active_) {
        consider(RequestClass::LocalClearSignalFail);
    }
    if (hasRecoveryHold()) {
        consider(RequestClass::TimerExpiry);
    }

    // R-APS(NR) is always the implicit background request.
    consider(RequestClass::RapsNoRequest);
    return best;
}

State Engine::stateFor(RequestClass request) const noexcept {
    switch (request) {
        case RequestClass::ForcedSwitch:
        case RequestClass::RapsForcedSwitch:
            return State::ForcedSwitch;
        case RequestClass::LocalSignalFail:
        case RequestClass::RapsSignalFail:
            return State::Protection;
        case RequestClass::LocalClearSignalFail:
        case RequestClass::TimerExpiry:
            return State::Pending;
        case RequestClass::RapsManualSwitch:
        case RequestClass::ManualSwitch:
            return State::ManualSwitch;
        case RequestClass::Clear:
        case RequestClass::RapsNoRequestRplBlocked:
        case RequestClass::RapsNoRequest:
            return State::Idle;
    }
    return State::Idle;
}

std::uint8_t Engine::desiredBlockedMask() const noexcept {
    std::uint8_t mask = static_cast<std::uint8_t>(local_sf_mask_ | held_mask_);

    if ((config_.role == RingRole::RplOwner ||
         config_.role == RingRole::RplNeighbour) &&
        state_ == State::Idle) {
        mask |= portBit(config_.rpl_port);
    }
    if (state_ == State::ForcedSwitch &&
        local_command_ == Command::ForcedSwitch) {
        mask |= portBit(local_command_port_);
    }
    if (state_ == State::ManualSwitch &&
        local_command_ == Command::ManualSwitch) {
        mask |= portBit(local_command_port_);
    }
    return mask;
}

void Engine::updateBlockedPorts(Actions& actions) {
    const std::uint8_t desired = desiredBlockedMask();
    const std::uint8_t changed = static_cast<std::uint8_t>(desired ^ blocked_mask_);
    if (changed == 0) {
        return;
    }

    for (std::uint8_t bit = 1; bit <= 0x02u; bit <<= 1) {
        if ((changed & bit) == 0) {
            continue;
        }
        const Port port = static_cast<Port>(bit == 0x01u ? 0 : 1);
        if ((desired & bit) != 0) {
            actions.add(portAction(ActionKind::BlockPort, port));
        } else {
            actions.add(portAction(ActionKind::UnblockPort, port));
        }
    }
    blocked_mask_ = desired;
}

void Engine::sendRaps(
    Actions& actions, Request request, bool rb, bool dnf) {
    RapsPdu pdu{};
    pdu.mel = kRapsMel;
    pdu.version = kRapsVersionV2;
    pdu.request = request;
    pdu.sub_code = 0;
    pdu.rb = rb;
    pdu.dnf = dnf;
    pdu.bpr = (desiredBlockedMask() & portBit(Port::East)) != 0;
    pdu.node_id = config_.node_id;

    actions.add(transmitAction(Port::West, pdu));
    actions.add(transmitAction(Port::East, pdu));
    transmit_count_ += 2;
}

void Engine::sendStateRaps(Actions& actions, bool fresh_transition) {
    switch (state_) {
        case State::Idle:
            if (config_.role == RingRole::RplOwner) {
                sendRaps(actions, Request::Nr, true, !fresh_transition);
            } else {
                sendRaps(actions, Request::Nr, false, true);
            }
            break;
        case State::Protection:
            if (local_sf_unreported_) {
                // Hold-off is still running: the local SF has not yet been
                // reported to the ring, so do not advertise a state change.
                break;
            } else {
                sendRaps(actions, Request::Sf, false, !fresh_transition);
            }
            break;
        case State::ManualSwitch:
            if (local_command_ == Command::ManualSwitch) {
                sendRaps(actions, Request::Ms, false, !fresh_transition);
            } else {
                sendRaps(actions, Request::Nr, false, true);
            }
            break;
        case State::ForcedSwitch:
            if (local_command_ == Command::ForcedSwitch) {
                sendRaps(actions, Request::Fs, false, !fresh_transition);
            } else {
                sendRaps(actions, Request::Nr, false, true);
            }
            break;
        case State::Pending:
            sendRaps(actions, Request::Nr, false, true);
            break;
    }
}

Actions Engine::evaluate(bool suppress_flush) {
    Actions actions;

    const State old_state = state_;
    const State new_state = stateFor(effectiveRequestClass());

    if (new_state != old_state) {
        state_ = new_state;

        Action state_change{};
        state_change.kind = ActionKind::StateChange;
        state_change.state = new_state;
        actions.add(state_change);

        bool flush = false;
        if (!suppress_flush) {
            if (new_state == State::Protection && !local_sf_unreported_) {
                flush = true;
            } else if (new_state == State::ManualSwitch ||
                       new_state == State::ForcedSwitch ||
                       new_state == State::Idle) {
                flush = true;
            }
        }
        if (flush) {
            ++fdb_flush_count_;
            Action flush_action{};
            flush_action.kind = ActionKind::FlushFdb;
            actions.add(flush_action);
        }
    }

    updateBlockedPorts(actions);

    if (new_state != old_state) {
        sendStateRaps(actions, true);
    }
    return actions;
}

Actions Engine::start(std::uint64_t now_ms) {
    advanceClock(now_ms);
    Actions actions;
    state_ = State::Idle;
    blocked_mask_ = 0;
    next_periodic_ = now_ + config_.raps_interval_ms;
    updateBlockedPorts(actions);
    sendStateRaps(actions, false);
    return actions;
}

Actions Engine::reportLocalSignalFail() {
    Actions actions;
    if (!hasLocalSignalFail()) {
        local_sf_unreported_ = false;
        return actions;
    }

    local_sf_unreported_ = false;
    local_sf_reported_ = true;

    // If a higher-priority request (FS or R-APS(FS)) owns the ring, the
    // local SF remains blocked locally but is not advertised until the
    // higher-priority request clears.
    if (state_ != State::Protection) {
        return evaluate();
    }

    ++fdb_flush_count_;
    Action flush{};
    flush.kind = ActionKind::FlushFdb;
    actions.add(flush);

    sendRaps(actions, Request::Sf, false, false);
    appendActions(actions, evaluate());
    return actions;
}

Actions Engine::onLocalFailure(Port port, std::uint64_t now_ms) {
    advanceClock(now_ms);
    Actions actions;

    const bool newly_failed = (local_sf_mask_ & portBit(port)) == 0;
    local_sf_mask_ |= portBit(port);

    if (recovery_pending_ ||
        timers_[timerIndex(TimerId::Wtr)].running ||
        timers_[timerIndex(TimerId::Wtb)].running ||
        timers_[timerIndex(TimerId::Guard)].running) {
        abortRecovery();
    }

    if (!local_sf_reported_) {
        local_sf_unreported_ = true;
        startTimer(TimerId::HoldOff, config_.timers.hold_off_ms);
    } else if (newly_failed && state_ == State::Protection) {
        sendRaps(actions, Request::Sf, false, false);
    }

    appendActions(actions, evaluate());

    if (local_sf_unreported_ && !timerRunning(TimerId::HoldOff)) {
        appendActions(actions, reportLocalSignalFail());
    }
    return actions;
}

Actions Engine::onLocalFailureClear(Port port, std::uint64_t now_ms) {
    advanceClock(now_ms);
    Actions actions;

    if ((local_sf_mask_ & portBit(port)) == 0) {
        return evaluate();
    }
    local_sf_mask_ &= static_cast<std::uint8_t>(~portBit(port));

    if (hasLocalSignalFail()) {
        // The ring still has a local failure.  The cleared port may forward;
        // the remaining failed port keeps the ring loop-free.
        appendActions(actions, evaluate());
        return actions;
    }

    if (local_sf_unreported_ && !local_sf_reported_) {
        // The hold-off never expired, so no peer was told about the SF.
        stopTimer(TimerId::HoldOff);
        local_sf_unreported_ = false;
        appendActions(actions, evaluate(true));
        return actions;
    }

    local_sf_reported_ = false;

    if (local_command_ == Command::ForcedSwitch ||
        hasRemoteForcedSwitchFromOther()) {
        // A Forced Switch owns the protection path; the cleared SF port can
        // forward immediately while the FS port stays blocked.
        appendActions(actions, evaluate());
        return actions;
    }

    // Keep the last failed port blocked until the RPL owner has re-blocked
    // the RPL and advertised R-APS(NR, RB).
    held_mask_ |= portBit(port);
    local_clear_active_ = true;
    recovery_pending_ = true;
    startTimer(TimerId::Guard, config_.timers.guard_ms);
    if (config_.role == RingRole::RplOwner) {
        startTimer(TimerId::Wtr, config_.timers.wtr_ms);
    }
    appendActions(actions, evaluate());
    return actions;
}

Actions Engine::onCommand(Command command, Port port, std::uint64_t now_ms) {
    advanceClock(now_ms);

    if (command == Command::None) {
        return Actions{};
    }

    if (command == Command::Clear) {
        Actions actions;
        const Command old_command = local_command_;
        const Port old_port = local_command_port_;
        local_command_ = Command::None;

        if (timers_[timerIndex(TimerId::Wtr)].running ||
            timers_[timerIndex(TimerId::Wtb)].running) {
            return completeRecovery(false);
        }

        if (old_command == Command::ForcedSwitch ||
            old_command == Command::ManualSwitch) {
            if (hasLocalSignalFail()) {
                // Clear does not clear an SF.  Protection owns the topology
                // and the FS/MS port can forward immediately.
                appendActions(actions, evaluate());
                return actions;
            }

            // Clear is the highest-priority request.  Keep the switched
            // port blocked until quiescence is confirmed; stale echoes of
            // our own FS/MS may still be circulating.  A genuine remote
            // FS/MS keeps the ring in that state until it too clears.
            held_mask_ |= portBit(old_port);
            recovery_pending_ = true;
            startTimer(TimerId::Guard, config_.timers.guard_ms);
            if (config_.role == RingRole::RplOwner) {
                startTimer(TimerId::Wtb, config_.timers.wtb_ms);
            }
        }

        appendActions(actions, evaluate());
        if ((state_ == State::Protection || state_ == State::ForcedSwitch ||
             state_ == State::ManualSwitch) &&
            hasRemoteSwitchingFromOther()) {
            // Another node already contributes the loop-breaking block;
            // releasing our cleared command port is safe and restores
            // connectivity.
            held_mask_ = 0;
            appendActions(actions, evaluate());
        }
        return actions;
    }

    if (command == Command::ManualSwitch &&
        local_command_ == Command::ForcedSwitch) {
        // Manual Switch has lower priority than an active local FS.
        return evaluate();
    }

    if (recovery_pending_ ||
        timers_[timerIndex(TimerId::Wtr)].running ||
        timers_[timerIndex(TimerId::Wtb)].running ||
        timers_[timerIndex(TimerId::Guard)].running) {
        abortRecovery();
    }

    const State old_state = state_;
    local_command_ =
        command == Command::ForcedSwitch ? Command::ForcedSwitch
                                         : Command::ManualSwitch;
    local_command_port_ = port;

    Actions actions = evaluate();
    if (old_state == state_) {
        sendStateRaps(actions, true);
    }
    return actions;
}

void Engine::abortRecovery() noexcept {
    stopTimer(TimerId::Guard);
    stopTimer(TimerId::Wtr);
    stopTimer(TimerId::Wtb);
    recovery_pending_ = false;
    local_clear_active_ = false;
    held_mask_ = 0;
}

void Engine::beginRecovery(bool from_signal_fail) {
    recovery_pending_ = true;
    startTimer(TimerId::Guard, config_.timers.guard_ms);
    if (config_.role == RingRole::RplOwner) {
        if (from_signal_fail) {
            stopTimer(TimerId::Wtb);
            startTimer(TimerId::Wtr, config_.timers.wtr_ms);
        } else {
            stopTimer(TimerId::Wtr);
            startTimer(TimerId::Wtb, config_.timers.wtb_ms);
        }
    }
}

Actions Engine::completeRecovery(bool suppress_flush) {
    stopTimer(TimerId::Guard);
    stopTimer(TimerId::Wtr);
    stopTimer(TimerId::Wtb);
    recovery_pending_ = false;
    local_clear_active_ = false;
    held_mask_ = 0;
    return evaluate(suppress_flush);
}

Actions Engine::onRaps(
    const RapsPdu& pdu, Port received_on, std::uint64_t now_ms) {
    advanceClock(now_ms);
    ++receive_count_;

    Actions actions;
    if (pdu.request == Request::Event) {
        return actions;
    }

    if (timers_[timerIndex(TimerId::Guard)].running &&
        now_ >= timers_[timerIndex(TimerId::Guard)].deadline) {
        stopTimer(TimerId::Guard);
    }
    const bool guard_running =
        timers_[timerIndex(TimerId::Guard)].running;
    if (guard_running &&
        (pdu.request == Request::Nr || pdu.request == Request::Sf)) {
        // During guard, stale SF/NR frames from before recovery must not
        // disturb the pending reversion.  FS/MS are operator actions and are
        // still accepted.
        return actions;
    }

    RemoteRequest& slot = remote_[portIndex(received_on)];
    slot.valid = true;
    slot.request = pdu.request;
    slot.rb = pdu.rb;
    slot.dnf = pdu.dnf;
    slot.bpr = pdu.bpr;
    slot.node_id = pdu.node_id;

    const State old_state = state_;
    if (old_state == State::Pending) {
        const State candidate = stateFor(effectiveRequestClass());
        if (candidate == State::Protection ||
            candidate == State::ForcedSwitch ||
            candidate == State::ManualSwitch) {
            abortRecovery();
        }
    }

    if (pdu.request == Request::Nr && !pdu.rb &&
        (old_state == State::Protection ||
         old_state == State::ForcedSwitch ||
         old_state == State::ManualSwitch) &&
        !hasSwitchingRequest()) {
        beginRecovery(old_state == State::Protection);
    }

    if (pdu.request == Request::Nr && pdu.rb &&
        !hasSwitchingRequest() &&
        (old_state == State::Pending ||
         old_state == State::Protection ||
         old_state == State::ForcedSwitch ||
         old_state == State::ManualSwitch ||
         recovery_pending_ || local_clear_active_)) {
        const bool timer_owned_reversion =
            timers_[timerIndex(TimerId::Wtr)].running ||
            timers_[timerIndex(TimerId::Wtb)].running;
        if (!timer_owned_reversion) {
            return completeRecovery(pdu.dnf);
        }
        // WTR/WTB expiry has higher priority than R-APS(NR, RB).
    }

    if (pdu.request == Request::Nr && pdu.rb && !pdu.dnf &&
        !hasSwitchingRequest() && old_state == State::Idle) {
        // The first non-DNF NR-RB is a genuine topology confirmation and
        // flushes the FDB even if this node was already forwarding.
        Actions flush_actions;
        ++fdb_flush_count_;
        Action flush{};
        flush.kind = ActionKind::FlushFdb;
        flush_actions.add(flush);
        appendActions(flush_actions, evaluate());
        return flush_actions;
    }

    return evaluate();
}

Actions Engine::onTick(std::uint64_t now_ms) {
    advanceClock(now_ms);
    Actions actions;

    const State state_before = state_;

    const Timer& holdoff = timers_[timerIndex(TimerId::HoldOff)];
    if (holdoff.running && now_ >= holdoff.deadline) {
        stopTimer(TimerId::HoldOff);
        if (hasLocalSignalFail() && local_sf_unreported_) {
            appendActions(actions, reportLocalSignalFail());
        } else {
            local_sf_unreported_ = false;
        }
    }

    const Timer& guard = timers_[timerIndex(TimerId::Guard)];
    if (guard.running && now_ >= guard.deadline) {
        stopTimer(TimerId::Guard);
    }

    const Timer& wtr = timers_[timerIndex(TimerId::Wtr)];
    if (wtr.running && now_ >= wtr.deadline) {
        stopTimer(TimerId::Wtr);
        appendActions(actions, completeRecovery(false));
    }

    const Timer& wtb = timers_[timerIndex(TimerId::Wtb)];
    if (wtb.running && now_ >= wtb.deadline) {
        stopTimer(TimerId::Wtb);
        appendActions(actions, completeRecovery(false));
    }

    appendActions(actions, evaluate());

    bool periodic = false;
    while (next_periodic_ <= now_) {
        periodic = true;
        next_periodic_ += config_.raps_interval_ms;
    }
    if (periodic && state_before == state_) {
        sendStateRaps(actions, false);
    }
    return actions;
}

}  // namespace erps
