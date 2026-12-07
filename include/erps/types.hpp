#pragma once

#include <array>
#include <cstdint>

namespace erps {

using MacAddress = std::array<std::uint8_t, 6>;

enum class Port : std::uint8_t {
    West = 0,
    East = 1
};

inline constexpr std::uint8_t portBit(Port port) noexcept {
    return static_cast<std::uint8_t>(1u << static_cast<unsigned>(port));
}

inline constexpr std::uint8_t kPortCount = 2;
inline constexpr std::uint8_t kAllPortsMask = 0x03u;

enum class RingRole : std::uint8_t {
    Normal = 0,
    RplOwner,
    RplNeighbour
};

enum class State : std::uint8_t {
    Idle = 0,
    Protection,
    ManualSwitch,
    ForcedSwitch,
    Pending
};

enum class Request : std::uint8_t {
    Nr = 0x0,
    Sf = 0xB,
    Fs = 0xD,
    Ms = 0x7,
    Event = 0xE
};

enum class Command : std::uint8_t {
    None = 0,
    ManualSwitch,
    ForcedSwitch,
    Clear
};

enum class TimerId : std::uint8_t {
    HoldOff = 0,
    Guard,
    Wtr,
    Wtb,
    Count
};

// The exact arbitration order required by G.8032.  Smaller values win.
enum class RequestClass : std::uint8_t {
    Clear = 0,
    ForcedSwitch,
    RapsForcedSwitch,
    LocalSignalFail,
    LocalClearSignalFail,
    RapsSignalFail,
    RapsManualSwitch,
    ManualSwitch,
    TimerExpiry,
    RapsNoRequestRplBlocked,
    RapsNoRequest
};

inline constexpr std::uint8_t kRequestClassCount = 11;

inline constexpr std::uint8_t priorityOf(RequestClass request) noexcept {
    return static_cast<std::uint8_t>(request);
}

const char* toString(State state) noexcept;
const char* toString(Port port) noexcept;
const char* toString(RingRole role) noexcept;
const char* toString(Request request) noexcept;
const char* toString(Command command) noexcept;
const char* toString(RequestClass request) noexcept;

struct TimerConfig {
    // All durations are in milliseconds.
    std::uint32_t hold_off_ms = 0;
    std::uint32_t guard_ms = 500;
    std::uint32_t wtr_ms = 300000;
    std::uint32_t wtb_ms = 5500;
};

struct NodeConfig {
    MacAddress node_id{};
    RingRole role = RingRole::Normal;
    // The ring port attached to the RPL.  Only meaningful for an RPL owner
    // or RPL neighbour.
    Port rpl_port = Port::East;
    TimerConfig timers{};
    std::uint32_t raps_interval_ms = 5000;
};

}  // namespace erps
