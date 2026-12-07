// SPDX-License-Identifier: MIT
//
// Zero-dependency MPLS-TP linear protection (RFC 6378) PSC state machine
// and PSC packet codec. C++17, no dynamic allocation in the library code.

#ifndef MPLSTP_PSC_HPP
#define MPLSTP_PSC_HPP

#include <cstdint>

namespace mplstp {

// ---------------------------------------------------------------------------
// Protocol constants (RFC 6378 section 4.3 / appendix A.2)
// ---------------------------------------------------------------------------

inline constexpr unsigned int kPscHeaderSize = 4;
inline constexpr unsigned int kPscVersion = 0;
inline constexpr std::uint16_t kMaxTlvLen = 1400;

// Protection Type field (2 bits). 0B00 = no context, 0B01 = permanent 1+1,
// 0B10 = switched (1:1), 0B11 = reserved.
enum class ProtectionType : std::uint8_t {
    NoContext = 0,
    Permanent1Plus1 = 1,
    Switched1to1 = 2,
    Reserved = 3
};

// 4-bit Request field.
enum class Request : std::uint8_t {
    NoRequest = 0,       // NR
    DoNotRevert = 1,     // DNR
    ReverseRequest = 2,  // RF (bidirectional 1:1 does not emit it)
    WaitToRestore = 3,   // WTR
    Exercise = 4,        // EXER
    ManualSwitch = 5,    // MS
    SignalFailWorking = 6, // SF-W
    ForcedSwitch = 7,    // FS
    SignalFailProtection = 8, // SF-P
    Lockout = 9          // LO
};

// Path / FPath field values.
enum class Path : std::uint8_t {
    Working = 0,
    Protection = 1
};

// Local coordination inputs. The numeric Request of an input is reused by the
// codec; Clear is a purely local management event.
enum class LocalEvent : std::uint8_t {
    Lockout = static_cast<std::uint8_t>(Request::Lockout),
    SignalFailProtection = static_cast<std::uint8_t>(Request::SignalFailProtection),
    ForcedSwitch = static_cast<std::uint8_t>(Request::ForcedSwitch),
    SignalFailWorking = static_cast<std::uint8_t>(Request::SignalFailWorking),
    ManualSwitch = static_cast<std::uint8_t>(Request::ManualSwitch),
    Exercise = static_cast<std::uint8_t>(Request::Exercise),
    Clear = 14,            // operator clears FS/MS/EXER and the DNR return latch
    WtrExpires = 15        // local WTR timer expiry
};

// The six RFC 6378 major states.
enum class PscState : std::uint8_t {
    Normal = 0,
    Unavailable = 1,               // LO / SF-P
    ProtectingAdministrative = 2,  // FS / MS
    ProtectingFailure = 3,         // SF-W
    WaitToRestore = 4,             // WTR
    DoNotRevert = 5                // DNR
};

// Decoder / encoder status.
enum class PscStatus : std::uint8_t {
    Ok = 0,
    NullBuffer,
    BufferTooShort,
    BadVersion,
    UnknownRequest,
    BadProtectionType,
    BadPath,
    TlvLenOutOfRange
};

// Parsed/transmittable PSC header.
struct PscHeader {
    std::uint8_t version = kPscVersion;
    Request request = Request::NoRequest;
    ProtectionType protectionType = ProtectionType::Switched1to1;
    bool revertive = true;
    bool fPath = false;          // FPath bit carried by the peer's message
    Path path = Path::Working;
    std::uint16_t tlvLength = 0;

    constexpr bool operator==(const PscHeader& other) const {
        return version == other.version && request == other.request &&
               protectionType == other.protectionType &&
               revertive == other.revertive && fPath == other.fPath &&
               path == other.path && tlvLength == other.tlvLength;
    }
};

// Big-endian codec. TLV bytes follow the 4-byte header but are not interpreted.
PscStatus encodePsc(const PscHeader& header, std::uint8_t* out,
                    std::uint16_t outCapacity);
PscStatus decodePsc(const std::uint8_t* in, std::uint16_t inLength,
                    PscHeader& header);

const char* toString(Request request);
const char* toString(PscState state);
const char* toString(LocalEvent event);
const char* toString(PscStatus status);

// Section 4.3.2 arbitration priority. Higher value wins.
// LO > SF-P > FS > SF-W > MS > WTR > EXER > DNR > NR
unsigned int requestPriority(Request request);

// ---------------------------------------------------------------------------
// 1:1 bidirectional linear protection state machine
// ---------------------------------------------------------------------------

struct PscConfig {
    bool revertive = true;                 // Revertive (R) bit
    ProtectionType protectionType = ProtectionType::Switched1to1;
    std::uint16_t tlvLength = 0;           // echoed in every transmitted PSC
};

// Result of a state-machine evaluation. bridge == selector == Protection means
// traffic is carried on the protection LSP; Working means the working LSP.
struct PscOutput {
    PscState state = PscState::Normal;
    Path bridge = Path::Working;
    Path selector = Path::Working;
    PscHeader psc{};                       // message to transmit (may repeat)
    bool stateChanged = false;
};

class PscStateMachine {
public:
    explicit PscStateMachine(const PscConfig& config = {});

    // Re-initialize all coordination state (keeps the configuration).
    void reset();

    // Inject a local defect/operator event. Re-evaluates the arbitration.
    PscOutput onLocalEvent(LocalEvent event);

    // Withdraw a local physical defect (LO / SF-P / SF-W clearance).
    // Administrative commands (FS/MS/EXER) are withdrawn with LocalEvent::Clear.
    PscOutput clearLocalCondition(LocalEvent defect);

    // Feed a PSC message received from the far end. Re-evaluates arbitration.
    PscOutput onRemotePsc(const PscHeader& header);

    // PSC hold-off / loss-of-message expiry: the remote request is treated NR.
    PscOutput onRemoteTimeout();

    // Drive the local WTR timer. Returns true when the timer is running.
    // Re-evaluate automatically when the countdown reaches zero.
    bool tickWtr(std::uint32_t elapsedMs);

    // Test/observation hooks.
    PscOutput output() const { return output_; }
    PscState state() const { return output_.state; }
    Path selector() const { return output_.selector; }
    bool wtrRunning() const { return wtrRemainingMs_ != 0; }
    std::uint32_t wtrRemaining() const { return wtrRemainingMs_; }
    void setWtrPeriod(std::uint32_t periodMs) { wtrPeriodMs_ = periodMs; }

private:
    struct Condition {
        bool lo = false;
        bool sfp = false;
        bool sfw = false;
        bool fs = false;
        bool ms = false;
        bool exer = false;
        bool wtr = false;   // remote-only: peer is in Wait-to-Restore
        bool dnr = false;   // remote-only: peer is in Do-Not-Revert
    };

    PscOutput evaluate();
    Request localRequest() const;
    static Request conditionRequest(const Condition& conditions);
    void applyLocalDecision(Request request);
    void applyRemoteDecision(Request request);
    void rebuildTransmittedPsc();
    void enterState(PscState next, Path switchPath);

    PscConfig config_;
    Condition local_{};
    Condition remote_{};          // reconstructed from received PSC messages
    bool remoteFPath_ = false;
    bool remoteValid_ = false;    // false until the first valid PSC arrives
    bool operatorReturn_ = false; // DNR cleared by operator, waiting on peer
    bool protectionEngaged_ = false; // selector is on protection after SF-W
    bool localWinsOverride_ = false; // stale peer SF-W yields to local WTR/DNR
    bool localUnavailabilityLatched_ = false; // held then cleared local LO/SF-P

    PscState state_ = PscState::Normal;
    Path bridge_ = Path::Working;
    Path selector_ = Path::Working;

    std::uint32_t wtrPeriodMs_ = 300000; // RFC default WTR is 5 minutes
    std::uint32_t wtrRemainingMs_ = 0;
    bool wtrTimedOut_ = false;
    Request transmittedRequest_ = Request::NoRequest;
    PscOutput output_{};
};

} // namespace mplstp

#endif // MPLSTP_PSC_HPP
