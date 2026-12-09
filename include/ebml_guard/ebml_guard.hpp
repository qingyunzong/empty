#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ebmlguard {

// The parser is read-only.  All validation state is local to a call; no
// global parser table or mutable cache is used, so calls on different
// threads may share the same input span and options.
enum class Profile : std::uint8_t {
    GenericEbml,
    MatroskaSkeleton,
};

enum class ErrorCode : std::uint32_t {
    Ok = 0,
    InputEmpty,
    InvalidVintZero,
    TruncatedVint,
    VintTooLong,
    InvalidElementId,
    SizeOverflow,
    ElementBeyondScope,
    TruncatedElement,
    DepthLimitExceeded,
    UnknownSizeNotAllowed,
    InvalidEbmlHeader,
    MissingDocType,
    UnsupportedDocType,
    MissingSegment,
    MultipleSegment,
    TooManySeekHeads,
    UnexpectedElement,
    SeekMissingField,
    SeekInvalidId,
    SeekInvalidPosition,
    SeekPositionOutOfRange,
    SeekTargetInvalid,
    SeekIdMismatch,
    SeekCycle,
    InternalLimit,
};

struct Limits {
    // Matroska uses four-octet Element IDs and at most eight-octet sizes.
    std::uint32_t max_id_vint_bytes = 4;
    std::uint32_t max_size_vint_bytes = 8;

    // The tree is traversed with an explicit vector stack.  This cap is the
    // defence against pathological nesting; it is deliberately far below the
    // few levels used by real Matroska files.
    std::uint32_t max_depth = 128;

    // RFC 9559 permits at most two SeekHead elements.  The hard implementation
    // cap is smaller and keeps cycle-analysis state bounded.
    std::uint32_t max_seek_heads = 2;

    Profile profile = Profile::MatroskaSkeleton;

    // DocTypes accepted by the gateway when Profile is MatroskaSkeleton.
    std::vector<std::string> accepted_doc_types = {"matroska", "webm"};
};

struct Stats {
    std::uint64_t input_bytes = 0;
    std::uint64_t element_headers = 0;
    std::uint64_t master_elements = 0;
    std::uint64_t max_depth = 0;
    std::uint64_t seek_heads = 0;
    std::uint64_t seek_entries = 0;
};

struct Report {
    bool valid = false;
    ErrorCode code = ErrorCode::Ok;
    std::uint64_t offset = 0;
    std::uint32_t depth = 0;
    std::string message;
    Stats stats;
};

struct VintDecode {
    // Value after removing the VINT marker and width bits.  For a size VINT
    // whose data bits are all one, unknown is true and value is the all-one
    // data mask.
    std::uint64_t value = 0;
    std::uint8_t width = 0;
    bool unknown = false;
};

const char* error_message(ErrorCode code) noexcept;

// Decode one VINT at offset.  The function never reads more than
// max_width bytes or bytes available in data.  A leading zero byte is an
// invalid VINT marker and returns InvalidVintZero.
ErrorCode decode_vint(std::span<const std::uint8_t> data,
                       std::uint64_t offset,
                       std::uint8_t max_width,
                       VintDecode& result) noexcept;

// Validate a complete in-memory EBML/Matroska document.  The span must remain
// alive only for the duration of the call.  The function does not retain the
// pointer or allocate a copy of the input.
Report validate(std::span<const std::uint8_t> data,
                const Limits& limits = {});

Report validate(std::span<const std::byte> data,
                const Limits& limits = {});

Report validate(const std::uint8_t* data,
               std::size_t size,
               const Limits& limits = {});

Report validate(const std::byte* data,
               std::size_t size,
               const Limits& limits = {});

} // namespace ebmlguard
