#include "ubifs/ubifs.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

constexpr std::array<std::array<std::uint32_t, 256>, 8> make_tables() {
    std::array<std::array<std::uint32_t, 256>, 8> tables{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB88320U : crc >> 1U;
        }
        tables[0][i] = crc;
    }
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = tables[0][i];
        for (unsigned slice = 1; slice < 8; ++slice) {
            crc = (crc >> 8U) ^ tables[0][crc & 0xFFU];
            tables[slice][i] = crc;
        }
    }
    return tables;
}

constexpr auto kTables = make_tables();

inline std::uint32_t load_le32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8U) |
           (static_cast<std::uint32_t>(p[2]) << 16U) |
           (static_cast<std::uint32_t>(p[3]) << 24U);
}

} // namespace

namespace ubifs {

std::uint32_t crc32_ubi(std::uint32_t seed, const void *data, std::size_t length) noexcept {
    const auto *p = static_cast<const std::uint8_t *>(data);
    std::uint32_t crc = seed;

    while (length >= 8) {
        const std::uint32_t lo = load_le32(p);
        const std::uint32_t hi = load_le32(p + 4);
        crc ^= lo;
        crc = kTables[7][crc & 0xFFU] ^
              kTables[6][(crc >> 8U) & 0xFFU] ^
              kTables[5][(crc >> 16U) & 0xFFU] ^
              kTables[4][crc >> 24U] ^
              kTables[3][hi & 0xFFU] ^
              kTables[2][(hi >> 8U) & 0xFFU] ^
              kTables[1][(hi >> 16U) & 0xFFU] ^
              kTables[0][hi >> 24U];
        p += 8;
        length -= 8;
    }

    while (length-- != 0) {
        crc = (crc >> 8U) ^ kTables[0][(crc ^ *p++) & 0xFFU];
    }
    return crc;
}

std::string_view to_string(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::io: return "io";
    case ErrorCode::truncated: return "truncated";
    case ErrorCode::bad_magic: return "bad_magic";
    case ErrorCode::bad_version: return "bad_version";
    case ErrorCode::bad_crc: return "bad_crc";
    case ErrorCode::bad_length: return "bad_length";
    case ErrorCode::bad_type: return "bad_type";
    case ErrorCode::bad_geometry: return "bad_geometry";
    case ErrorCode::offset_out_of_range: return "offset_out_of_range";
    case ErrorCode::bad_ec_header: return "bad_ec_header";
    case ErrorCode::bad_vid_header: return "bad_vid_header";
    case ErrorCode::duplicate_mapping: return "duplicate_mapping";
    case ErrorCode::missing_volume: return "missing_volume";
    case ErrorCode::bad_superblock: return "bad_superblock";
    case ErrorCode::bad_master: return "bad_master";
    case ErrorCode::missing_master: return "missing_master";
    case ErrorCode::bad_lpt: return "bad_lpt";
    case ErrorCode::missing_lpt: return "missing_lpt";
    case ErrorCode::bad_key: return "bad_key";
    case ErrorCode::key_order: return "key_order";
    case ErrorCode::bad_branch: return "bad_branch";
    case ErrorCode::branch_cycle: return "branch_cycle";
    case ErrorCode::self_reference: return "self_reference";
    case ErrorCode::bad_leaf_key: return "bad_leaf_key";
    case ErrorCode::bad_data_length: return "bad_data_length";
    case ErrorCode::bad_compression: return "bad_compression";
    case ErrorCode::incomplete_node: return "incomplete_node";
    case ErrorCode::resource_limit: return "resource_limit";
    }
    return "unknown";
}

} // namespace ubifs
