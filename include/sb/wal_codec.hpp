#pragma once

#include "sb/sequence_barrier.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace sb {

enum class WalOp : std::uint8_t {
    Put = 1,
    Delete = 2,
    Abort = 3,
};

struct WalRecord {
    Sequence sequence = 0;
    WalOp operation = WalOp::Put;
    std::string key;
    std::string value;
};

inline constexpr std::array<char, 4> kWalMagic = {'S', 'B', 'W', 'L'};
inline constexpr std::uint16_t kWalVersion = 1;
inline constexpr std::size_t kWalHeaderSize = 32;
inline constexpr std::size_t kWalCrcOffset = 28;
inline constexpr std::uint32_t kDefaultMaxWalPayload = 64U * 1024U * 1024U;

enum class FrameDecodeError {
    Ok,
    NeedMoreHeader,
    BadMagic,
    UnsupportedVersion,
    BadHeaderSize,
    UnknownOperation,
    PayloadTooLarge,
    NeedMorePayload,
    BadChecksum,
    InvalidRecord,
};

struct FrameDecodeResult {
    FrameDecodeError error = FrameDecodeError::Ok;
    std::size_t consumed = 0;
};

constexpr std::array<std::uint32_t, 256> make_crc32_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t index = 0; index < table.size(); ++index) {
        std::uint32_t value = index;
        for (int bit = 0; bit < 8; ++bit) {
            value = (value & 1U) != 0
                        ? (0xEDB88320U ^ (value >> 1))
                        : (value >> 1);
        }
        table[index] = value;
    }
    return table;
}

inline constexpr std::array<std::uint32_t, 256> kCrc32Table = make_crc32_table();

constexpr std::uint32_t crc32_update(std::uint32_t crc,
                                     std::span<const std::uint8_t> data) noexcept {
    for (std::size_t index = 0; index < data.size(); ++index) {
        const std::uint8_t byte = data[index];
        crc = kCrc32Table[(crc ^ byte) & 0xFFU] ^ (crc >> 8);
    }
    return crc;
}

constexpr std::uint32_t crc32_finalize(std::uint32_t crc) noexcept {
    return crc ^ 0xFFFFFFFFU;
}

constexpr std::uint32_t crc32_ieee(std::span<const std::uint8_t> data) noexcept {
    return crc32_finalize(crc32_update(0xFFFFFFFFU, data));
}

inline void write_le16(std::uint8_t* destination, std::uint16_t value) noexcept {
    destination[0] = static_cast<std::uint8_t>(value & 0xFFU);
    destination[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
}

inline void write_le32(std::uint8_t* destination, std::uint32_t value) noexcept {
    destination[0] = static_cast<std::uint8_t>(value & 0xFFU);
    destination[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
    destination[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFU);
    destination[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFU);
}

inline void write_le64(std::uint8_t* destination, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        destination[shift / 8] =
            static_cast<std::uint8_t>((value >> shift) & 0xFFU);
    }
}

inline std::uint16_t read_le16(const std::uint8_t* source) noexcept {
    return static_cast<std::uint16_t>(source[0]) |
           (static_cast<std::uint16_t>(source[1]) << 8);
}

inline std::uint32_t read_le32(const std::uint8_t* source) noexcept {
    return static_cast<std::uint32_t>(source[0]) |
           (static_cast<std::uint32_t>(source[1]) << 8) |
           (static_cast<std::uint32_t>(source[2]) << 16) |
           (static_cast<std::uint32_t>(source[3]) << 24);
}

inline std::uint64_t read_le64(const std::uint8_t* source) noexcept {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 8) {
        value |= static_cast<std::uint64_t>(source[shift / 8]) << shift;
    }
    return value;
}

inline std::vector<std::uint8_t> encode_wal_frame(
    const WalRecord& record,
    std::uint32_t max_payload_bytes = kDefaultMaxWalPayload) {
    if (record.sequence == 0) {
        throw std::invalid_argument("WAL sequence must be positive");
    }
    if (record.key.size() > std::numeric_limits<std::uint32_t>::max() ||
        record.value.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("WAL payload is too large");
    }

    const std::uint32_t key_size = static_cast<std::uint32_t>(record.key.size());
    const std::uint32_t value_size = static_cast<std::uint32_t>(record.value.size());
    const std::uint64_t payload_size = static_cast<std::uint64_t>(key_size) + value_size;
    if (payload_size > max_payload_bytes) {
        throw std::invalid_argument("WAL payload exceeds configured limit");
    }

    std::vector<std::uint8_t> frame(kWalHeaderSize + static_cast<std::size_t>(payload_size));
    std::uint8_t* header = frame.data();

    header[0] = static_cast<std::uint8_t>(kWalMagic[0]);
    header[1] = static_cast<std::uint8_t>(kWalMagic[1]);
    header[2] = static_cast<std::uint8_t>(kWalMagic[2]);
    header[3] = static_cast<std::uint8_t>(kWalMagic[3]);
    write_le16(header + 4, kWalVersion);
    write_le16(header + 6, static_cast<std::uint16_t>(kWalHeaderSize));
    header[8] = static_cast<std::uint8_t>(record.operation);
    header[9] = 0;
    write_le16(header + 10, 0);
    write_le64(header + 12, record.sequence);
    write_le32(header + 20, key_size);
    write_le32(header + 24, value_size);
    write_le32(header + kWalCrcOffset, 0);

    std::uint8_t* payload = header + kWalHeaderSize;
    if (!record.key.empty()) {
        std::memcpy(payload, record.key.data(), record.key.size());
    }
    if (!record.value.empty()) {
        std::memcpy(payload + record.key.size(), record.value.data(), record.value.size());
    }

    std::uint32_t crc = crc32_update(
        0xFFFFFFFFU, std::span<const std::uint8_t>(header, kWalCrcOffset));
    crc = crc32_update(
        crc, std::span<const std::uint8_t>(payload, static_cast<std::size_t>(payload_size)));
    write_le32(header + kWalCrcOffset, crc32_finalize(crc));

    return frame;
}

inline FrameDecodeResult decode_wal_frame(
    std::span<const std::uint8_t> input,
    WalRecord& record,
    std::size_t& consumed,
    std::uint32_t max_payload_bytes = kDefaultMaxWalPayload) {
    consumed = 0;

    if (input.size() < kWalHeaderSize) {
        return {FrameDecodeError::NeedMoreHeader, 0};
    }

    const std::uint8_t* header = input.data();
    if (header[0] != static_cast<std::uint8_t>(kWalMagic[0]) ||
        header[1] != static_cast<std::uint8_t>(kWalMagic[1]) ||
        header[2] != static_cast<std::uint8_t>(kWalMagic[2]) ||
        header[3] != static_cast<std::uint8_t>(kWalMagic[3])) {
        return {FrameDecodeError::BadMagic, 0};
    }

    if (read_le16(header + 4) != kWalVersion) {
        return {FrameDecodeError::UnsupportedVersion, 0};
    }
    if (read_le16(header + 6) != kWalHeaderSize) {
        return {FrameDecodeError::BadHeaderSize, 0};
    }

    const std::uint8_t operation_byte = header[8];
    if (operation_byte < static_cast<std::uint8_t>(WalOp::Put) ||
        operation_byte > static_cast<std::uint8_t>(WalOp::Abort)) {
        return {FrameDecodeError::UnknownOperation, 0};
    }

    const std::uint32_t key_size = read_le32(header + 20);
    const std::uint32_t value_size = read_le32(header + 24);
    const std::uint64_t payload_size = static_cast<std::uint64_t>(key_size) + value_size;
    if (payload_size > max_payload_bytes) {
        return {FrameDecodeError::PayloadTooLarge, 0};
    }

    const std::size_t frame_size = kWalHeaderSize + static_cast<std::size_t>(payload_size);
    if (input.size() < frame_size) {
        return {FrameDecodeError::NeedMorePayload, 0};
    }

    const std::uint32_t stored_crc = read_le32(header + kWalCrcOffset);
    std::uint32_t crc = crc32_update(
        0xFFFFFFFFU, std::span<const std::uint8_t>(header, kWalCrcOffset));
    crc = crc32_update(
        crc, std::span<const std::uint8_t>(header + kWalHeaderSize,
                                           static_cast<std::size_t>(payload_size)));
    if (crc32_finalize(crc) != stored_crc) {
        return {FrameDecodeError::BadChecksum, 0};
    }

    record.sequence = read_le64(header + 12);
    record.operation = static_cast<WalOp>(operation_byte);
    record.key.assign(reinterpret_cast<const char*>(header + kWalHeaderSize), key_size);
    record.value.assign(
        reinterpret_cast<const char*>(header + kWalHeaderSize + key_size), value_size);

    if (record.sequence == 0) {
        return {FrameDecodeError::InvalidRecord, 0};
    }

    consumed = frame_size;
    return {FrameDecodeError::Ok, consumed};
}

inline WalRecord make_put_record(Sequence sequence, std::string key, std::string value) {
    return WalRecord{sequence, WalOp::Put, std::move(key), std::move(value)};
}

inline WalRecord make_delete_record(Sequence sequence, std::string key) {
    return WalRecord{sequence, WalOp::Delete, std::move(key), {}};
}

inline WalRecord make_abort_record(Sequence sequence, std::string key = {}) {
    return WalRecord{sequence, WalOp::Abort, std::move(key), {}};
}

} // namespace sb
