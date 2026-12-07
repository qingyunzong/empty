#include "mplstp/psc.hpp"

namespace mplstp {

namespace {

constexpr bool localFPathBit(Request request) {
    // A failure/lockout on the protection LSP sets FPath; every other
    // request leaves it clear.
    return request == Request::Lockout ||
           request == Request::SignalFailProtection;
}

constexpr Path switchPathFor(Request request) {
    switch (request) {
    case Request::ForcedSwitch:
    case Request::ManualSwitch:
    case Request::SignalFailWorking:
    case Request::WaitToRestore:
    case Request::DoNotRevert:
        return Path::Protection;
    case Request::Lockout:
    case Request::SignalFailProtection:
    case Request::Exercise:
    case Request::NoRequest:
    case Request::ReverseRequest:
        return Path::Working;
    }
    return Path::Working;
}

} // namespace

PscStateMachine::PscStateMachine(const PscConfig& config) : config_(config) {
    reset();
}

void PscStateMachine::reset() {
    local_ = Condition{};
    remote_ = Condition{};
    remoteValid_ = false;
    remoteFPath_ = false;
    operatorReturn_ = false;
    protectionEngaged_ = false;
    localWinsOverride_ = false;
    localUnavailabilityLatched_ = false;
    state_ = PscState::Normal;
    bridge_ = Path::Working;
    selector_ = Path::Working;
    wtrRemainingMs_ = 0;
    wtrTimedOut_ = false;
    transmittedRequest_ = Request::NoRequest;
    output_ = PscOutput{};
    rebuildTransmittedPsc();
    output_.state = state_;
    output_.bridge = bridge_;
    output_.selector = selector_;
}

Request PscStateMachine::localRequest() const {
    if (local_.lo) return Request::Lockout;
    if (local_.sfp) return Request::SignalFailProtection;
    if (local_.fs) return Request::ForcedSwitch;
    if (local_.sfw) return Request::SignalFailWorking;
    if (local_.ms) return Request::ManualSwitch;
    if (local_.exer) return Request::Exercise;
    return Request::NoRequest;
}

Request PscStateMachine::conditionRequest(const Condition& conditions) {
    if (conditions.lo) return Request::Lockout;
    if (conditions.sfp) return Request::SignalFailProtection;
    if (conditions.fs) return Request::ForcedSwitch;
    if (conditions.sfw) return Request::SignalFailWorking;
    if (conditions.ms) return Request::ManualSwitch;
    if (conditions.exer) return Request::Exercise;
    if (conditions.wtr) return Request::WaitToRestore;
    if (conditions.dnr) return Request::DoNotRevert;
    return Request::NoRequest;
}

PscOutput PscStateMachine::onLocalEvent(LocalEvent event) {
    switch (event) {
    case LocalEvent::Lockout:
        local_.lo = true;
        break;
    case LocalEvent::SignalFailProtection:
        local_.sfp = true;
        break;
    case LocalEvent::ForcedSwitch:
        local_.fs = true;
        break;
    case LocalEvent::SignalFailWorking:
        local_.sfw = true;
        break;
    case LocalEvent::ManualSwitch:
        local_.ms = true;
        break;
    case LocalEvent::Exercise:
        local_.exer = true;
        break;
    case LocalEvent::Clear:
        // Operator Clear withdraws administrative commands and EXER. In DNR
        // it additionally arms the coordinated return-to-working latch.
        local_.fs = false;
        local_.ms = false;
        local_.exer = false;
        if (state_ == PscState::DoNotRevert) {
            operatorReturn_ = true;
        }
        break;
    case LocalEvent::WtrExpires:
        wtrRemainingMs_ = 0;
        wtrTimedOut_ = true;
        break;
    }
    return evaluate();
}

PscOutput PscStateMachine::clearLocalCondition(LocalEvent defect) {
    switch (defect) {
    case LocalEvent::Lockout:
        local_.lo = false;
        break;
    case LocalEvent::SignalFailProtection:
        local_.sfp = false;
        break;
    case LocalEvent::SignalFailWorking:
        local_.sfw = false;
        break;
    default:
        break; // command latch withdrawal uses LocalEvent::Clear
    }
    return evaluate();
}

PscOutput PscStateMachine::onRemotePsc(const PscHeader& header) {
    remote_ = Condition{};
    switch (header.request) {
    case Request::Lockout:
        remote_.lo = true;
        break;
    case Request::SignalFailProtection:
        remote_.sfp = true;
        break;
    case Request::ForcedSwitch:
        remote_.fs = true;
        break;
    case Request::SignalFailWorking:
        remote_.sfw = true;
        break;
    case Request::ManualSwitch:
        remote_.ms = true;
        break;
    case Request::Exercise:
        remote_.exer = true;
        break;
    case Request::WaitToRestore:
        remote_.wtr = true;
        break;
    case Request::DoNotRevert:
        remote_.dnr = true;
        break;
    case Request::NoRequest:
    case Request::ReverseRequest:
        break;
    }
    remoteFPath_ = header.fPath;
    remoteValid_ = true;
    return evaluate();
}

PscOutput PscStateMachine::onRemoteTimeout() {
    remote_ = Condition{};
    remoteValid_ = false;
    remoteFPath_ = false;
    return evaluate();
}

bool PscStateMachine::tickWtr(std::uint32_t elapsedMs) {
    if (wtrRemainingMs_ == 0) {
        return false;
    }
    if (elapsedMs >= wtrRemainingMs_) {
        wtrRemainingMs_ = 0;
        wtrTimedOut_ = true;
        evaluate();
    } else {
        wtrRemainingMs_ -= elapsedMs;
    }
    return wtrRemainingMs_ != 0;
}

void PscStateMachine::enterState(PscState next, Path switchPath) {
    if (next != state_) {
        state_ = next;
        output_.stateChanged = true;
    }
    bridge_ = switchPath;
    selector_ = switchPath;
}

void PscStateMachine::applyLocalDecision(Request request) {
    switch (request) {
    case Request::Lockout:
    case Request::SignalFailProtection:
        wtrRemainingMs_ = 0;
        operatorReturn_ = false;
        protectionEngaged_ = false;
        if (localRequest() == request) {
            localUnavailabilityLatched_ = true;
        }
        enterState(PscState::Unavailable, Path::Working);
        break;
    case Request::ForcedSwitch:
    case Request::ManualSwitch:
        wtrRemainingMs_ = 0;
        operatorReturn_ = false;
        protectionEngaged_ = false; // administrative, not failure-derived
        enterState(PscState::ProtectingAdministrative, Path::Protection);
        break;
    case Request::SignalFailWorking:
        wtrRemainingMs_ = 0;
        wtrTimedOut_ = false;
        operatorReturn_ = false;
        // Only a locally detected working-LSP failure arms the restoration
        // latch (WTR/DNR); a remotely coordinated SF-W clears again without
        // leaving this node in a restoration state.
        protectionEngaged_ = (localRequest() == Request::SignalFailWorking);
        enterState(PscState::ProtectingFailure, Path::Protection);
        break;
    case Request::WaitToRestore:
        protectionEngaged_ = true;
        enterState(PscState::WaitToRestore, Path::Protection);
        if (wtrRemainingMs_ == 0) {
            wtrRemainingMs_ = wtrPeriodMs_;
            wtrTimedOut_ = false;
        }
        break;
    case Request::DoNotRevert:
        wtrRemainingMs_ = 0;
        protectionEngaged_ = true;
        enterState(PscState::DoNotRevert, Path::Protection);
        break;
    case Request::Exercise:
        // EXER exercises coordination only; it never moves bridge/selector.
        break;
    case Request::NoRequest:
    case Request::ReverseRequest:
        wtrRemainingMs_ = 0;
        wtrTimedOut_ = false;
        // Release the DNR return latch only once the peer has also returned
        // to NR; otherwise an in-flight DNR frame would re-latch this node.
        if (!operatorReturn_ ||
            (!remoteValid_ || conditionRequest(remote_) == Request::NoRequest)) {
            operatorReturn_ = false;
        }
        protectionEngaged_ = false;
        if (!remoteValid_ ||
            conditionRequest(remote_) == Request::NoRequest) {
            localUnavailabilityLatched_ = false;
        }
        enterState(PscState::Normal, Path::Working);
        break;
    }
    transmittedRequest_ = request;
}

void PscStateMachine::applyRemoteDecision(Request request) {
    switch (request) {
    case Request::Lockout:
    case Request::SignalFailProtection:
        wtrRemainingMs_ = 0;
        operatorReturn_ = false;
        protectionEngaged_ = false;
        enterState(PscState::Unavailable, Path::Working);
        break;
    case Request::ForcedSwitch:
    case Request::ManualSwitch:
        wtrRemainingMs_ = 0;
        protectionEngaged_ = false;
        enterState(PscState::ProtectingAdministrative, Path::Protection);
        break;
    case Request::SignalFailWorking:
        wtrRemainingMs_ = 0;
        wtrTimedOut_ = false;
        // The restoration latch is local-failure specific; a remote SF-W
        // coordinates the switch but arms neither WTR nor DNR on this node.
        enterState(PscState::ProtectingFailure, Path::Protection);
        break;
    case Request::WaitToRestore:
        // Peer is counting down its own WTR: mirror the wait on protection,
        // but do not start a second local timer.
        wtrRemainingMs_ = 0;
        enterState(PscState::WaitToRestore, Path::Protection);
        break;
    case Request::DoNotRevert:
        wtrRemainingMs_ = 0;
        enterState(PscState::DoNotRevert, Path::Protection);
        break;
    case Request::Exercise:
        break; // never moves traffic
    case Request::NoRequest:
    case Request::ReverseRequest:
        wtrRemainingMs_ = 0;
        wtrTimedOut_ = false;
        operatorReturn_ = false;
        protectionEngaged_ = false;
        enterState(PscState::Normal, Path::Working);
        break;
    }
    transmittedRequest_ = request;
}

PscOutput PscStateMachine::evaluate() {
    const PscState previousState = state_;
    output_.stateChanged = false;
    localWinsOverride_ = false;

    // Active local defects/commands are considered first. With nothing raised,
    // a node still carrying traffic on the protection LSP coordinates via WTR
    // (revertive) or DNR (non-revertive) until restoration completes.
    const Request localActive = localRequest();
    Request localEff = localActive;
    if (localEff == Request::NoRequest && protectionEngaged_) {
        if (config_.revertive) {
            localEff =
                wtrTimedOut_ ? Request::NoRequest : Request::WaitToRestore;
        } else {
            localEff =
                operatorReturn_ ? Request::NoRequest : Request::DoNotRevert;
        }
    }

    const Request remoteEff =
        remoteValid_ ? conditionRequest(remote_) : Request::NoRequest;

    // Echo suppression for protection-LSP unavailability. This only applies
    // when this node itself previously held an LO/SF-P and has since withdrawn
    // every local condition: the peer's matching frame is then an echo and
    // must not pin both ends in Unavailable. A genuinely remote, never-locally
    // seen protection-LSP failure (latch clear) is still honored.
    Request effectiveRemote = remoteEff;
    if (localUnavailabilityLatched_ && localActive == Request::NoRequest &&
        (remoteEff == Request::Lockout ||
         remoteEff == Request::SignalFailProtection)) {
        effectiveRemote = Request::NoRequest;
    }
    // A non-revertive node whose operator has armed the return latch must not
    // be pulled back into DNR by the peer's in-flight, now-obsolete DNR frame.
    if (operatorReturn_ && remoteEff == Request::DoNotRevert) {
        effectiveRemote = Request::NoRequest;
    }

    // Once the local SF-W has cleared and the restoration procedure starts
    // (WTR in revertive mode, DNR in non-revertive mode), an in-flight SF-W
    // frame from the peer describing the same, now-cleared defect must yield:
    // otherwise the stale higher-priority request would pin both ends in
    // ProtectingFailure forever and defeat restoration.
    if ((localEff == Request::WaitToRestore ||
         localEff == Request::DoNotRevert) &&
        effectiveRemote == Request::SignalFailWorking) {
        localWinsOverride_ = true;
    }
    // Local WTR countdown reaching zero means the working LSP has been stable
    // for the full hold-off; in-flight peer WTR/SF-W frames then yield so the
    // coordinated return to working can complete instead of re-latching.
    if (localEff == Request::NoRequest && wtrTimedOut_ &&
        (effectiveRemote == Request::WaitToRestore ||
         effectiveRemote == Request::SignalFailWorking ||
         effectiveRemote == Request::DoNotRevert)) {
        localWinsOverride_ = true;
    }
    // Keep the coordinated DNR return authoritative until the peer also sends
    // NR, overriding any in-flight DNR/WTR frame from the far end.
    if (operatorReturn_ &&
        (localEff == Request::NoRequest ||
         localEff == Request::DoNotRevert)) {
        localWinsOverride_ = true;
        localEff = Request::NoRequest;
    }

    const unsigned int lp = requestPriority(localEff);
    const unsigned int rp = requestPriority(effectiveRemote);

    bool localWins;
    if (localWinsOverride_) {
        localWins = true;
    } else if (lp != rp) {
        localWins = lp > rp;
    } else if (localActive != Request::NoRequest) {
        // Same request code on both ends. A locally raised defect/command is
        // authoritative over the peer's (possibly echoed) state: without this
        // bias a withdrawn local LO could be kept alive forever by the peer's
        // in-flight LO frame.
        localWins = true;
    } else {
        // Equal priority: the request carrying the FPath bit wins; identical
        // FPath bits deterministically favor the local end (no oscillation).
        const bool localF = localFPathBit(localEff);
        localWins = !(remoteFPath_ && !localF);
    }

    if (localWins) {
        applyLocalDecision(localEff);
    } else {
        applyRemoteDecision(effectiveRemote);
    }

    rebuildTransmittedPsc();

    output_.state = state_;
    output_.bridge = bridge_;
    output_.selector = selector_;
    output_.stateChanged = (state_ != previousState);
    return output_;
}

void PscStateMachine::rebuildTransmittedPsc() {
    PscHeader& psc = output_.psc;
    psc.version = kPscVersion;
    psc.request = transmittedRequest_;
    psc.protectionType = config_.protectionType;
    psc.revertive = config_.revertive;
    psc.fPath = localFPathBit(transmittedRequest_);
    psc.path = switchPathFor(transmittedRequest_);
    psc.tlvLength = config_.tlvLength;
}

} // namespace mplstp
