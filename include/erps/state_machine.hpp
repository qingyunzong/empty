#pragma once

#include "erps/codec.hpp"
#include "erps/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace erps {

enum class ActionKind : std::uint8_t {
    Transmit = 0,
    BlockPort,
    UnblockPort,
    FlushFdb,
    StateChange
};

const char* toString(ActionKind kind) noexcept;

struct Action {
    ActionKind kind = ActionKind::Transmit;
    Port port = Port::West;
    RapsPdu pdu{};
    State state = State::Idle;
};

struct Actions {
    static constexpr std::size_t kCapacity = 14;

    std::array<Action, kCapacity> items{};
    std::size_t count = 0;

    void clear() noexcept { count = 0; }
    bool add(const Action& action) noexcept {
        if (count >= kCapacity) {
            return false;
        }
        items[count++] = action;
        return true;
    }
    bool empty() const noexcept { return count == 0; }
    const Action& operator[](std::size_t index) const noexcept { return items[index]; }
};

struct RemoteRequest {
    bool valid = false;
    Request request = Request::Nr;
    bool rb = false;
    bool dnf = false;
    bool bpr = false;
    MacAddress node_id{};
};

class Engine {
public:
    explicit Engine(NodeConfig config, std::uint64_t now_ms = 0);

    const NodeConfig& config() const noexcept { return config_; }
    State state() const noexcept { return state_; }
    RingRole role() const noexcept { return config_.role; }
    Port rplPort() const noexcept { return config_.rpl_port; }

    std::uint8_t blockedPortMask() const noexcept { return blocked_mask_; }
    bool isPortBlocked(Port port) const noexcept {
        return (blocked_mask_ & portBit(port)) != 0;
    }

    bool isLocalSignalFail(Port port) const noexcept {
        return (local_sf_mask_ & portBit(port)) != 0;
    }
    std::uint8_t localSignalFailMask() const noexcept { return local_sf_mask_; }
    Command localCommand() const noexcept { return local_command_; }
    Port localCommandPort() const noexcept { return local_command_port_; }

    bool timerRunning(TimerId timer) const noexcept;
    std::uint64_t timerDeadline(TimerId timer) const noexcept;
    std::uint64_t nextDeadline() const noexcept;

    const RemoteRequest& lastRemote(Port port) const noexcept {
        return remote_[static_cast<std::size_t>(port)];
    }

    std::uint32_t fdbFlushCount() const noexcept { return fdb_flush_count_; }
    std::uint32_t transmitCount() const noexcept { return transmit_count_; }
    std::uint32_t receiveCount() const noexcept { return receive_count_; }

    // Starts the node and emits its initial port-blocking and R-APS actions.
    Actions start(std::uint64_t now_ms);

    // Advances the virtual clock and emits timer expiry actions.  Safe to call
    // frequently; only one action set is produced per call.
    Actions onTick(std::uint64_t now_ms);

    Actions onLocalFailure(Port port, std::uint64_t now_ms);
    Actions onLocalFailureClear(Port port, std::uint64_t now_ms);

    // "port" is the ring port to which a Forced/Manual Switch is applied.  It
    // is ignored for Clear.  When a node-level command has no natural port we
    // default to the RPL port for owner/neighbour nodes and West otherwise.
    Actions onCommand(Command command, Port port, std::uint64_t now_ms);
    Actions onCommand(Command command, std::uint64_t now_ms) {
        return onCommand(command, defaultCommandPort(), now_ms);
    }

    Actions onRaps(const RapsPdu& pdu, Port received_on, std::uint64_t now_ms);

private:
    struct Timer {
        bool running = false;
        std::uint64_t deadline = 0;
    };

    Port defaultCommandPort() const noexcept;
    bool hasLocalSignalFail() const noexcept { return local_sf_mask_ != 0; }
    bool remoteHas(Request request) const noexcept;
    bool hasRemoteSwitchingFromOther() const noexcept;
    bool hasRemoteForcedSwitchFromOther() const noexcept;
    bool hasSwitchingRequest() const noexcept;
    bool hasRecoveryHold() const noexcept;

    RequestClass effectiveRequestClass() const noexcept;
    State stateFor(RequestClass request) const noexcept;

    void advanceClock(std::uint64_t now_ms) noexcept;
    void updateBlockedPorts(Actions& actions);
    std::uint8_t desiredBlockedMask() const noexcept;

    void sendRaps(Actions& actions, Request request, bool rb, bool dnf);
    void sendStateRaps(Actions& actions, bool fresh_transition);

    Actions evaluate(bool suppress_flush = false);
    Actions reportLocalSignalFail();

    void abortRecovery() noexcept;
    void beginRecovery(bool from_signal_fail);
    Actions completeRecovery(bool suppress_flush);

    void startTimer(TimerId timer, std::uint32_t duration_ms) noexcept;
    void stopTimer(TimerId timer) noexcept;

    NodeConfig config_;
    std::uint64_t now_ = 0;
    std::uint64_t next_periodic_ = 0;

    State state_ = State::Idle;
    std::uint8_t blocked_mask_ = 0;
    std::uint8_t local_sf_mask_ = 0;
    std::uint8_t held_mask_ = 0;

    bool local_sf_reported_ = false;
    bool local_sf_unreported_ = false;
    bool local_clear_active_ = false;
    bool recovery_pending_ = false;

    Command local_command_ = Command::None;
    Port local_command_port_ = Port::West;

    std::array<RemoteRequest, 2> remote_{};
    std::array<Timer, static_cast<std::size_t>(TimerId::Count)> timers_{};

    std::uint32_t fdb_flush_count_ = 0;
    std::uint32_t transmit_count_ = 0;
    std::uint32_t receive_count_ = 0;
};

}  // namespace erps
