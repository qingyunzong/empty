#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mdv {

// ---------------------------------------------------------------------------
// On-disk magic numbers (little endian on the wire).
// ---------------------------------------------------------------------------

// Linux MD RAID v1.x superblock magic: 0xa92b4efc.
inline constexpr std::uint32_t kMdSuperblockMagic = 0xa92b4efc;

// External/internal write-intent bitmap magic: "bitm" -> 0x6d746962.
inline constexpr std::uint32_t kBitmapMagic = 0x6d746962;

// ---------------------------------------------------------------------------
// Superblock v1.x layout constants.
// ---------------------------------------------------------------------------

inline constexpr std::uint32_t kMdMinorVersion0 = 0;
inline constexpr std::uint32_t kMdMinorVersion1 = 1;
inline constexpr std::uint32_t kMdMinorVersion2 = 2;

// v1.2: superblock is stored 4 KiB from the start of the component device.
inline constexpr std::uint64_t kV12SuperblockOffsetSectors = 8;
// v1.1: stored one sector from the end of the device.
inline constexpr std::uint64_t kV11SuperblockOffsetSectorsFromEnd = 1;

inline constexpr std::size_t kSuperblockFixedBytes = 216;
inline constexpr std::size_t kDevRoleEntryBytes = 8;
inline constexpr std::size_t kSuperblockReservedBytes = 4096;

// Hard caps: a malformed superblock can claim millions of role slots; without
// caps a 32-bit index would drive unbounded allocation / address computation.
inline constexpr std::uint32_t kMaxDevSlots = 65535;
inline constexpr std::size_t kMaxSuperblockBytes =
    kSuperblockFixedBytes +
    static_cast<std::size_t>(kMaxDevSlots) * kDevRoleEntryBytes;

// Feature map bits (sb->feature_map).
inline constexpr std::uint32_t kFeatureBitmapOffset = 1u << 0;
inline constexpr std::uint32_t kFeatureRecoveryOffset = 1u << 1;
inline constexpr std::uint32_t kFeatureReshapeActive = 1u << 2;
inline constexpr std::uint32_t kFeatureBadBlockLog = 1u << 3;
inline constexpr std::uint32_t kFeatureReplacement = 1u << 4;
inline constexpr std::uint32_t kFeatureReshapeBackwards = 1u << 5;
inline constexpr std::uint32_t kFeatureKnownMask =
    kFeatureBitmapOffset | kFeatureRecoveryOffset | kFeatureReshapeActive |
    kFeatureBadBlockLog | kFeatureReplacement | kFeatureReshapeBackwards;

// Special role values stored in dev_roles[].
inline constexpr std::uint16_t kRoleFaulty = 0xffff;
inline constexpr std::uint16_t kRoleSpare = 0xfffe;
inline constexpr std::uint16_t kRoleReplacement = 0xfffd;

// Bad block log layout.
inline constexpr std::size_t kBadBlockSlotBytes = 128;
inline constexpr std::size_t kBadBlockEntriesPerSlot = 16;
inline constexpr std::size_t kBadBlockEntryBytes = 8;
inline constexpr std::uint32_t kBadBlockSectorShift = 1;
inline constexpr std::uint32_t kBadBlockMaxStart = 0x7fffffff;
inline constexpr std::uint32_t kBadBlockMaxLength = 0x10000;

// ---------------------------------------------------------------------------
// Bitmap layout constants.
// ---------------------------------------------------------------------------

inline constexpr std::uint32_t kBitmapVersionLegacy = 0;
inline constexpr std::uint32_t kBitmapVersionCluster = 1;
inline constexpr std::uint32_t kBitmapVersionV3 = 4; // on-disk major "3"
inline constexpr std::uint32_t kBitmapVersionV4 = 5; // on-disk major "4"

inline constexpr std::size_t kBitmapSuperblockBytes = 4096;
inline constexpr std::size_t kV4BlockBytes = 4096;
inline constexpr std::size_t kV4IndexPointers =
    (kV4BlockBytes - 8) / sizeof(std::uint32_t); // 1023
inline constexpr std::size_t kV4CountersPerBlock =
    kV4BlockBytes / sizeof(std::uint64_t); // 512
inline constexpr std::uint64_t kV4PointerBlock = 0xffffffffULL;
inline constexpr std::uint64_t kV4PointerNull = 0xfffffffeULL;

// Bitmap state flags.
inline constexpr std::uint16_t kBitmapStateDirty = 1u << 0;
inline constexpr std::uint16_t kBitmapStateWriteMostly = 1u << 1;
inline constexpr std::uint16_t kBitmapStateMask =
    kBitmapStateDirty | kBitmapStateWriteMostly;

// ---------------------------------------------------------------------------
// Error / issue reporting. All parsing is exception free: failures are encoded
// in Result<T> (hard errors) or attached as Issue records (malformed-but-bounded
// data that still yields a best-effort parsed view).
// ---------------------------------------------------------------------------

enum class MetaError : std::uint8_t {
    Ok = 0,
    Truncated,          // input buffer too short for the fixed layout
    BadMagic,           // magic word does not match
    UnsupportedVersion, // version is understood by no parser
    IndexOutOfBounds,   // claimed index / slot exceeds the allowed range
    Overflow,           // integer size / offset arithmetic overflows
    ChecksumMismatch,   // CRC32 of the superblock does not match sb_csum
    OverlapConflict,    // bad block ranges overlap each other
    BadRange,           // bad block range is malformed / out of device bounds
    UnsupportedFeature, // unknown / rejected feature flag combination
    AllocationLimit,    // on-disk count exceeds the hard safety cap
    Internal,           // defensive catch-all; never raised by valid inputs
};

constexpr std::string_view to_string(MetaError e) noexcept {
    switch (e) {
    case MetaError::Ok: return "ok";
    case MetaError::Truncated: return "truncated input";
    case MetaError::BadMagic: return "bad magic";
    case MetaError::UnsupportedVersion: return "unsupported version";
    case MetaError::IndexOutOfBounds: return "index out of bounds";
    case MetaError::Overflow: return "arithmetic overflow";
    case MetaError::ChecksumMismatch: return "checksum mismatch";
    case MetaError::OverlapConflict: return "overlapping ranges";
    case MetaError::BadRange: return "malformed range";
    case MetaError::UnsupportedFeature: return "unsupported feature";
    case MetaError::AllocationLimit: return "allocation limit exceeded";
    case MetaError::Internal: return "internal error";
    }
    return "unknown error";
}

enum class Severity : std::uint8_t {
    Info,
    Warning,
    Error,
};

constexpr std::string_view to_string(Severity s) noexcept {
    switch (s) {
    case Severity::Info: return "info";
    case Severity::Warning: return "warning";
    case Severity::Error: return "error";
    }
    return "?";
}

struct Issue {
    Severity severity{Severity::Error};
    MetaError code{MetaError::Internal};
    std::string message;

    Issue() = default;
    Issue(Severity sev, MetaError c, std::string msg)
        : severity(sev), code(c), message(std::move(msg)) {}
};

using IssueList = std::vector<Issue>;

struct Error {
    MetaError code{MetaError::Internal};
    std::string message;

    Error() = default;
    Error(MetaError c, std::string msg)
        : code(c), message(std::move(msg)) {}
};

// Monadic-ish result type usable under -fno-exceptions.
template <typename T>
class Result {
public:
    Result(T value) : value_(std::move(value)), ok_(true) {}
    Result(Error err) : error_(std::move(err)), ok_(false) {}

    static Result ok(T value) { return Result(std::move(value)); }
    static Result fail(MetaError code, std::string message) {
        return Result(Error{code, std::move(message)});
    }

    bool ok() const noexcept { return ok_; }
    explicit operator bool() const noexcept { return ok_; }

    const T& value() const noexcept { return value_; }
    T& value() noexcept { return value_; }
    const Error& error() const noexcept { return error_; }

private:
    T value_{};
    Error error_;
    bool ok_;
};

using Uuid128 = std::array<std::uint8_t, 12>;
using ByteView = std::span<const std::uint8_t>;

} // namespace mdv
