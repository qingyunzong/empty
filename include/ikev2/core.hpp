#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

namespace ikev2 {

using Byte = std::uint8_t;
using ByteSpan = std::span<const Byte>;
using MutableByteSpan = std::span<Byte>;

enum class Error : std::uint8_t {
    Ok = 0,
    ShortInput,
    BadVersion,
    BadExchangeType,
    BadReservedBits,
    HeaderLengthInvalid,
    MessageTooLarge,
    PayloadHeaderTruncated,
    PayloadLengthInvalid,
    PayloadLengthExceedsMessage,
    ChainNextPayloadInvalid,
    ChainLengthMismatch,
    EncryptedPayloadNotLast,
    SaBodyTruncated,
    ProposalHeaderTruncated,
    ProposalLengthInvalid,
    ProposalMarkerMismatch,
    ProposalCountMismatch,
    TransformHeaderTruncated,
    TransformLengthInvalid,
    TransformMarkerMismatch,
    TransformCountMismatch,
    TransformAttributeTruncated,
    TransformAttributeInvalid,
    SkfHeaderTruncated,
    SkfNumberInvalid,
    SkfTotalInvalid,
    MissingFragmentPayload,
    FragmentTotalTooLarge,
    FragmentChunkTooLarge,
    FragmentGroupLimit,
    FragmentGroupBytesLimit,
    FragmentSessionBytesLimit,
    FragmentGlobalBytesLimit,
    FragmentTotalMismatch,
    FragmentSequenceInvalid,
    SessionNotFound,
    InvalidArgument,
    OutOfMemory,
};

constexpr std::string_view error_message(Error error) noexcept {
    switch (error) {
    case Error::Ok: return "ok";
    case Error::ShortInput: return "input is shorter than required";
    case Error::BadVersion: return "unsupported IKE major version";
    case Error::BadExchangeType: return "unsupported or reserved IKE exchange type";
    case Error::BadReservedBits: return "reserved protocol bits are nonzero";
    case Error::HeaderLengthInvalid: return "IKE header length is invalid";
    case Error::MessageTooLarge: return "IKE message exceeds configured limit";
    case Error::PayloadHeaderTruncated: return "payload header is truncated";
    case Error::PayloadLengthInvalid: return "payload length is less than its header";
    case Error::PayloadLengthExceedsMessage: return "payload length exceeds enclosing message";
    case Error::ChainNextPayloadInvalid: return "Next Payload chain is inconsistent";
    case Error::ChainLengthMismatch: return "payload chain does not cover message length";
    case Error::EncryptedPayloadNotLast: return "encrypted payload is not the last outer payload";
    case Error::SaBodyTruncated: return "SA payload body is truncated";
    case Error::ProposalHeaderTruncated: return "Proposal substructure header is truncated";
    case Error::ProposalLengthInvalid: return "Proposal length is invalid";
    case Error::ProposalMarkerMismatch: return "Proposal Last Substruc marker is inconsistent";
    case Error::ProposalCountMismatch: return "Proposal transform count does not match structures";
    case Error::TransformHeaderTruncated: return "Transform substructure header is truncated";
    case Error::TransformLengthInvalid: return "Transform length is invalid";
    case Error::TransformMarkerMismatch: return "Transform Last Substruc marker is inconsistent";
    case Error::TransformCountMismatch: return "Transform attribute/structure traversal mismatch";
    case Error::TransformAttributeTruncated: return "Transform attribute is truncated";
    case Error::TransformAttributeInvalid: return "invalid or zero-length Transform attribute";
    case Error::SkfHeaderTruncated: return "SKF fixed header is truncated";
    case Error::SkfNumberInvalid: return "SKF fragment number is zero or greater than total";
    case Error::SkfTotalInvalid: return "SKF total fragment count is zero";
    case Error::MissingFragmentPayload: return "IKE fragment message has no SKF payload";
    case Error::FragmentTotalTooLarge: return "SKF total fragment count exceeds policy";
    case Error::FragmentChunkTooLarge: return "SKF fragment chunk exceeds policy";
    case Error::FragmentGroupLimit: return "too many incomplete fragment groups";
    case Error::FragmentGroupBytesLimit: return "fragment group exceeds byte quota";
    case Error::FragmentSessionBytesLimit: return "fragment session exceeds byte quota";
    case Error::FragmentGlobalBytesLimit: return "fragment registry exceeds global byte quota";
    case Error::FragmentTotalMismatch: return "SKF total fragment count conflicts with group";
    case Error::FragmentSequenceInvalid: return "reassembled fragment sequence is incomplete";
    case Error::SessionNotFound: return "fragment session was not found";
    case Error::InvalidArgument: return "invalid function argument";
    case Error::OutOfMemory: return "memory allocation failed";
    }
    return "unknown error";
}

constexpr bool succeeded(Error error) noexcept { return error == Error::Ok; }

inline std::uint16_t load_be16(const Byte* pointer) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(pointer[0]) << 8) |
                                     static_cast<std::uint16_t>(pointer[1]));
}

inline std::uint32_t load_be32(const Byte* pointer) noexcept {
    return (static_cast<std::uint32_t>(pointer[0]) << 24) |
           (static_cast<std::uint32_t>(pointer[1]) << 16) |
           (static_cast<std::uint32_t>(pointer[2]) << 8) |
           static_cast<std::uint32_t>(pointer[3]);
}

inline std::uint64_t load_be64(const Byte* pointer) noexcept {
    return (static_cast<std::uint64_t>(load_be32(pointer)) << 32) |
           static_cast<std::uint64_t>(load_be32(pointer + 4));
}

inline void store_be16(Byte* pointer, std::uint16_t value) noexcept {
    pointer[0] = static_cast<Byte>(value >> 8);
    pointer[1] = static_cast<Byte>(value);
}

inline void store_be32(Byte* pointer, std::uint32_t value) noexcept {
    pointer[0] = static_cast<Byte>(value >> 24);
    pointer[1] = static_cast<Byte>(value >> 16);
    pointer[2] = static_cast<Byte>(value >> 8);
    pointer[3] = static_cast<Byte>(value);
}

inline void store_be64(Byte* pointer, std::uint64_t value) noexcept {
    store_be32(pointer, static_cast<std::uint32_t>(value >> 32));
    store_be32(pointer + 4, static_cast<std::uint32_t>(value));
}

template <typename T>
    requires std::is_trivially_copyable_v<T>
T load_unaligned(const Byte* pointer) noexcept {
    T value{};
    __builtin_memcpy(&value, pointer, sizeof(T));
    return value;
}

} // namespace ikev2
