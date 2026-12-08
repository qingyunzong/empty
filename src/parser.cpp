#include "f2fs_readonly/parser.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>
#include <new>

#include "format.h"

namespace f2fsro {

using detail::RawNatEntry;
using detail::RawSitEntry;
using detail::RawSuperblock;

namespace {

constexpr uint32_t BLOCK_SIZE = 4096u;
constexpr uint32_t CP_BASE_BLOCK = 2u;
constexpr uint32_t CP_RESERVED_BLOCKS = 1024u;
constexpr uint32_t CP_PACK_MIN_BLOCKS = 3u;
constexpr uint32_t ORPHAN_BLOCKS = 2u;
constexpr uint32_t CP_HEADER_BLOCKS = 2u;

struct CpCandidate {
    uint32_t slot = 0;
    uint32_t first_block = 0;
    uint64_t version = 0;
    uint32_t cp_payload = 0;
    uint32_t sit_base = 0;
    uint32_t sit_blocks = 0;
    uint32_t nat_base = 0;
    uint32_t nat_blocks = 0;
    uint32_t ssa_base = 0;
    uint32_t ssa_blocks = 0;
    uint32_t main_base = 0;
    uint32_t total_cp_blocks = 0;
};

bool checked_add(uint64_t a, uint64_t b, uint64_t& result) noexcept {
    if (a > std::numeric_limits<uint64_t>::max() - b) return false;
    result = a + b;
    return true;
}

bool checked_mul(uint64_t a, uint64_t b, uint64_t& result) noexcept {
    if (b != 0 && a > std::numeric_limits<uint64_t>::max() / b) return false;
    result = a * b;
    return true;
}

std::error_code read_fully(RandomReader& reader, uint64_t offset,
                           std::span<std::byte> dst, uint64_t image_size) {
    uint64_t end = 0;
    if (!checked_add(offset, dst.size(), end)) {
        return std::make_error_code(std::errc::value_too_large);
    }
    if (image_size != SIZE_MAX && end > image_size) {
        return std::make_error_code(std::errc::no_message_available);
    }
    return reader.read(offset, dst);
}

template <typename T>
T copy_packed(const std::byte* p) {
    T value;
    std::memcpy(&value, p, sizeof(T));
    return value;
}

bool is_pow2(uint32_t value) noexcept {
    return value != 0 && (value & (value - 1u)) == 0;
}

uint32_t round_up_div(uint32_t value, uint32_t divisor) noexcept {
    return (value + divisor - 1u) / divisor;
}

bool safe_round_up_div(uint32_t value, uint32_t divisor,
                       uint32_t& result) noexcept {
    if (value > std::numeric_limits<uint32_t>::max() - (divisor - 1u)) {
        return false;
    }
    result = round_up_div(value, divisor);
    return true;
}

}  // namespace

const char* error_message(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "ok";
        case ErrorCode::InvalidArgument: return "invalid argument";
        case ErrorCode::ReaderError: return "random reader failed";
        case ErrorCode::TruncatedImage: return "image or metadata block is truncated";
        case ErrorCode::UnsupportedImage: return "unsupported F2FS image feature";
        case ErrorCode::InvalidSuperblock: return "invalid F2FS superblock";
        case ErrorCode::SuperblockMismatch: return "primary and backup superblocks disagree";
        case ErrorCode::InvalidCheckpointPack: return "malformed checkpoint pack";
        case ErrorCode::CheckpointChecksum: return "checkpoint CRC32 mismatch";
        case ErrorCode::NoValidCheckpoint: return "neither checkpoint slot is valid";
        case ErrorCode::InvalidNat: return "malformed NAT metadata";
        case ErrorCode::InvalidNid: return "NAT entry contains an invalid nid";
        case ErrorCode::NidLoop: return "NAT inode chain contains a loop";
        case ErrorCode::InvalidSit: return "malformed SIT metadata";
        case ErrorCode::OrphanSummary: return "isolated or orphan SSA summary page";
        case ErrorCode::ResourceLimit: return "parser metadata resource limit exceeded";
        case ErrorCode::InternalError: return "internal parser error";
    }
    return "unknown error";
}

ErrorCode Parser::fail(ErrorCode code, uint64_t offset, uint32_t block,
                       uint32_t index, std::string detail) {
    error_ = ParseError{code, offset, block, index, std::move(detail)};
    return code;
}

void Parser::reset() noexcept {
    error_ = {};
    image_ = {};
    stats_ = {};
    nat_entries_.clear();
    sit_entries_.clear();
}

const NatEntry* Parser::find_nat(uint32_t nid) const noexcept {
    if (nid >= nat_entries_.size()) return nullptr;
    return nat_entries_.data() + nid;
}

const SitEntry* Parser::find_sit(uint32_t segment_number) const noexcept {
    if (segment_number >= sit_entries_.size()) return nullptr;
    return sit_entries_.data() + segment_number;
}

ErrorCode Parser::parse(RandomReader& reader, const ParseOptions& options) {
    reset();
    const auto started = std::chrono::steady_clock::now();
    const uint64_t image_size = reader.size();
    if (options.metadata_heap_budget == 0) {
        return fail(ErrorCode::InvalidArgument, 0, 0, 0,
                    "metadata heap budget must be non-zero");
    }

    std::array<std::byte, BLOCK_SIZE> current{};
    auto read_block = [&](uint32_t block_number) -> ErrorCode {
        uint64_t byte_offset = 0;
        if (!checked_mul(block_number, BLOCK_SIZE, byte_offset)) {
            return fail(ErrorCode::TruncatedImage, 0, block_number, 0,
                        "block number overflows byte offset");
        }
        uint64_t end = 0;
        if (!checked_add(byte_offset, BLOCK_SIZE, end) ||
            (image_size != SIZE_MAX && end > image_size)) {
            return fail(ErrorCode::TruncatedImage, byte_offset, block_number, 0,
                        "block crosses image end");
        }
        if (auto ec = reader.read(byte_offset, current); ec) {
            return fail(ErrorCode::ReaderError, byte_offset, block_number, 0,
                        ec.message());
        }
        ++stats_.block_reads;
        return ErrorCode::Ok;
    };

    if (auto ec = read_block(0); ec != ErrorCode::Ok) return ec;
    if (image_size != SIZE_MAX &&
        image_size < detail::SUPERBLOCK_OFFSET + BLOCK_SIZE) {
        return fail(ErrorCode::TruncatedImage, image_size, 0, 0,
                    "image too small for an F2FS superblock");
    }

    std::array<std::byte, BLOCK_SIZE> backup{};
    if (auto ec = read_fully(reader, BLOCK_SIZE, backup, image_size); ec) {
        return fail(ErrorCode::TruncatedImage, BLOCK_SIZE, 1, 0,
                    "backup superblock block is unreadable");
    }

    const auto sb = copy_packed<RawSuperblock>(
        current.data() + detail::SUPERBLOCK_OFFSET);
    const auto sb2 = copy_packed<RawSuperblock>(
        backup.data() + detail::SUPERBLOCK_OFFSET);

    auto sb32 = [&](uint32_t RawSuperblock::*member) {
        return detail::le32_at(reinterpret_cast<const std::byte*>(&(sb.*member)));
    };

    if (sb32(&RawSuperblock::magic) != F2FS_SUPER_MAGIC) {
        return fail(ErrorCode::InvalidSuperblock, detail::SUPERBLOCK_OFFSET, 0, 0,
                    "F2FS magic missing");
    }
    if (detail::le32_at(reinterpret_cast<const std::byte*>(&sb2.magic)) !=
        F2FS_SUPER_MAGIC) {
        return fail(ErrorCode::InvalidSuperblock,
                    BLOCK_SIZE + detail::SUPERBLOCK_OFFSET, 1, 0,
                    "backup F2FS magic missing");
    }
    if (std::memcmp(&sb, &sb2, sizeof(RawSuperblock)) != 0) {
        return fail(ErrorCode::SuperblockMismatch,
                    BLOCK_SIZE + detail::SUPERBLOCK_OFFSET, 1, 0,
                    "backup superblock is not identical");
    }

    const uint32_t log_blocksize =
        detail::le32_at(reinterpret_cast<const std::byte*>(&sb) +
                        detail::SB_LOG_BLOCKSIZE);
    if (log_blocksize != 12u) {
        return fail(ErrorCode::UnsupportedImage,
                    detail::SUPERBLOCK_OFFSET + offsetof(RawSuperblock, log_blocksize),
                    0, 0, "this embedded reader supports 4096-byte F2FS blocks");
    }
    const uint32_t log_sectorsize =
        detail::le32_at(reinterpret_cast<const std::byte*>(&sb) +
                        detail::SB_LOG_SECTORSIZE);
    const uint32_t log_sectors_per_block =
        detail::le32_at(reinterpret_cast<const std::byte*>(&sb) +
                        detail::SB_LOG_SECTORS_PER_BLOCK);
    if (log_sectorsize + log_sectors_per_block != log_blocksize ||
        log_sectorsize < 9u) {
        return fail(ErrorCode::InvalidSuperblock, detail::SUPERBLOCK_OFFSET, 0, 0,
                    "sector geometry does not match block size");
    }

    const uint32_t log_blocks_per_segment =
        detail::le32_at(reinterpret_cast<const std::byte*>(&sb) +
                        detail::SB_LOG_BLOCKS_PER_SEG);
    if (log_blocks_per_segment >= 32u) {
        return fail(ErrorCode::InvalidSuperblock, detail::SUPERBLOCK_OFFSET, 0,
                    0, "segment block exponent is too large");
    }
    const uint32_t blocks_per_segment = 1u << log_blocks_per_segment;
    const uint32_t segs_per_section =
        detail::le32_at(reinterpret_cast<const std::byte*>(&sb) +
                        detail::SB_SEGS_PER_SEC);
    const uint32_t section_count =
        detail::le32_at(reinterpret_cast<const std::byte*>(&sb) +
                        detail::SB_SEC_COUNT);
    const uint32_t total_blocks =
        detail::le32_at(reinterpret_cast<const std::byte*>(&sb) +
                        detail::SB_TOTAL_LOG_BLOCK_COUNT);
    const uint32_t nid_count =
        detail::le32_at(reinterpret_cast<const std::byte*>(&sb) +
                        detail::SB_NID_COUNT);

    if (!is_pow2(blocks_per_segment) || blocks_per_segment < 8u ||
        segs_per_section == 0 || section_count == 0 ||
        total_blocks < 16u || nid_count < MIN_USER_NID) {
        return fail(ErrorCode::InvalidSuperblock, detail::SUPERBLOCK_OFFSET, 0, 0,
                    "segment, section, block or nid count is invalid");
    }
    uint64_t total_segments = 0;
    if (!checked_mul(segs_per_section, section_count, total_segments) ||
        total_segments > std::numeric_limits<uint32_t>::max() ||
        total_segments * blocks_per_segment != total_blocks) {
        return fail(ErrorCode::InvalidSuperblock, detail::SUPERBLOCK_OFFSET, 0, 0,
                    "total block count does not match segment geometry");
    }
    if (image_size != SIZE_MAX &&
        image_size < uint64_t{total_blocks} * BLOCK_SIZE) {
        return fail(ErrorCode::TruncatedImage, image_size, total_blocks, 0,
                    "image is smaller than superblock block count");
    }

    auto sb_at = [&](uint32_t offset) {
        return detail::le32_at(reinterpret_cast<const std::byte*>(&sb) + offset);
    };
    const uint32_t cp_pack_start = sb_at(detail::SB_CP_PACK_START_BLOCK);
    const uint32_t sit_pack_start = sb_at(detail::SB_SIT_PACK_START_BLOCK);
    const uint32_t nat_pack_start = sb_at(detail::SB_NAT_PACK_START_BLOCK);
    const uint32_t ssa_pack_start = sb_at(detail::SB_SSA_PACK_START_BLOCK);
    const uint32_t main_pack_start = sb_at(detail::SB_MAIN_PACK_START_BLOCK);
    if (cp_pack_start != CP_BASE_BLOCK ||
        sit_pack_start <= cp_pack_start ||
        ssa_pack_start <= nat_pack_start ||
        main_pack_start <= ssa_pack_start ||
        main_pack_start >= total_blocks) {
        return fail(ErrorCode::InvalidSuperblock, detail::SUPERBLOCK_OFFSET, 0, 0,
                    "metadata region order or boundaries are invalid");
    }

    const uint32_t main_segments =
        (total_blocks - main_pack_start) / blocks_per_segment;
    uint64_t main_end = 0;
    if (main_segments == 0 ||
        !checked_mul(main_segments, blocks_per_segment, main_end) ||
        main_end > total_blocks - main_pack_start) {
        return fail(ErrorCode::InvalidSuperblock, detail::SUPERBLOCK_OFFSET, 0, 0,
                    "main area segment count is invalid");
    }

    std::array<std::byte, BLOCK_SIZE * 2u> cp_blocks{};
    auto validate_cp = [&](uint32_t slot, CpCandidate& candidate) -> ErrorCode {
        if (slot > (std::numeric_limits<uint32_t>::max() - CP_BASE_BLOCK) /
                       CP_RESERVED_BLOCKS) {
            return fail(ErrorCode::InvalidCheckpointPack, 0, 0, slot,
                        "checkpoint slot offset overflows");
        }
        const uint32_t first = CP_BASE_BLOCK + slot * CP_RESERVED_BLOCKS;
        const uint64_t first_byte = uint64_t{first} * BLOCK_SIZE;
        uint64_t slot_end = 0;
        if (!checked_add(uint64_t{first}, CP_PACK_MIN_BLOCKS, slot_end) ||
            slot_end > total_blocks) {
            return fail(ErrorCode::InvalidCheckpointPack, first_byte, first, slot,
                        "checkpoint slot extends past image");
        }
        if (auto ec = read_fully(reader, first_byte, cp_blocks, image_size); ec) {
            return fail(ErrorCode::TruncatedImage, first_byte, first, slot,
                        "checkpoint header blocks are unreadable");
        }
        stats_.block_reads += 2u;

        const uint32_t magic = detail::le32_at(cp_blocks.data() + BLOCK_SIZE +
                                               detail::CP_MAGIC_OFFSET);
        if (magic != CP_MAGIC) {
            return fail(ErrorCode::InvalidCheckpointPack,
                        first_byte + BLOCK_SIZE + detail::CP_MAGIC_OFFSET,
                        first + 1u, slot, "checkpoint magic missing");
        }

        const uint32_t stored_crc = detail::le32_at(cp_blocks.data() +
                                                    BLOCK_SIZE +
                                                    detail::CP_CRC_OFFSET);
        std::array<std::byte, BLOCK_SIZE> crc_block{};
        std::memcpy(crc_block.data(), cp_blocks.data() + BLOCK_SIZE, BLOCK_SIZE);
        std::memset(crc_block.data() + detail::CP_CRC_OFFSET, 0, sizeof(uint32_t));
        const uint32_t actual_crc =
            detail::crc32_le(std::span(crc_block.data(), BLOCK_SIZE));
        if (stored_crc != actual_crc) {
            return fail(ErrorCode::CheckpointChecksum,
                        first_byte + BLOCK_SIZE + detail::CP_CRC_OFFSET,
                        first + 1u, slot, "checkpoint CRC32 mismatch");
        }

        auto cp32 = [&](uint32_t offset) {
            const bool second_block = offset >= 512u;
            const uint32_t block_offset = second_block
                ? offset - 512u
                : offset;
            const size_t block_index = second_block ? 1u : 0u;
            return detail::le32_at(cp_blocks.data() +
                                   block_index * BLOCK_SIZE + block_offset);
        };
        auto cp64 = [&](uint32_t offset) {
            const bool second_block = offset >= 512u;
            const uint32_t block_offset = second_block
                ? offset - 512u
                : offset;
            const size_t block_index = second_block ? 1u : 0u;
            return detail::le64_at(cp_blocks.data() +
                                   block_index * BLOCK_SIZE + block_offset);
        };
        candidate = {};
        candidate.slot = slot;
        candidate.first_block = first;
        candidate.version = cp64(detail::CP_CHECKPOINT_VER);
        candidate.cp_payload = cp32(detail::CP_CP_PAYLOAD);
        candidate.sit_base = cp32(detail::CP_SIT_BASE_ADDR);
        candidate.sit_blocks = cp32(detail::CP_SIT_BLOCKS);
        candidate.nat_base = cp32(detail::CP_NAT_BASE_ADDR);
        candidate.nat_blocks = cp32(detail::CP_NAT_BLOCKS);
        candidate.ssa_base = cp32(detail::CP_SSA_BASE_ADDR);
        candidate.ssa_blocks = cp32(detail::CP_SSA_BLOCKS);
        candidate.main_base = cp32(detail::CP_MAIN_BLKADDR);

        if (candidate.cp_payload == 0 || candidate.cp_payload > 1021u) {
            return fail(ErrorCode::InvalidCheckpointPack, first_byte, first, slot,
                        "variable checkpoint payload length is out of bounds");
        }
        candidate.total_cp_blocks =
            CP_HEADER_BLOCKS + candidate.cp_payload + ORPHAN_BLOCKS;
        uint64_t cp_end = 0;
        if (!checked_add(first, candidate.total_cp_blocks, cp_end) ||
            cp_end > total_blocks ||
            first + CP_RESERVED_BLOCKS > total_blocks) {
            return fail(ErrorCode::InvalidCheckpointPack, first_byte, first, slot,
                        "variable checkpoint payload crosses image or slot");
        }

        const bool geometry_matches =
            candidate.sit_base == sit_pack_start &&
            candidate.nat_base == nat_pack_start &&
            candidate.ssa_base == ssa_pack_start &&
            candidate.main_base == main_pack_start;
        uint32_t expected_sit_blocks = 0;
        uint32_t expected_nat_blocks = 0;
        if (!safe_round_up_div(main_segments, SIT_ENTRY_PER_BLOCK,
                               expected_sit_blocks) ||
            !safe_round_up_div(nid_count, NAT_ENTRY_PER_BLOCK,
                               expected_nat_blocks)) {
            return fail(ErrorCode::ResourceLimit, first_byte, first, slot,
                        "metadata block count overflows");
        }
        if (!geometry_matches || candidate.sit_blocks != expected_sit_blocks ||
            candidate.nat_blocks != expected_nat_blocks ||
            candidate.ssa_blocks != main_segments) {
            return fail(ErrorCode::InvalidCheckpointPack, first_byte, first, slot,
                        "checkpoint metadata geometry is inconsistent");
        }
        uint64_t sit_end = 0;
        uint64_t nat_end = 0;
        uint64_t ssa_end = 0;
        if (!checked_add(candidate.sit_base, candidate.sit_blocks, sit_end) ||
            !checked_add(candidate.nat_base, candidate.nat_blocks, nat_end) ||
            !checked_add(candidate.ssa_base, candidate.ssa_blocks, ssa_end) ||
            sit_end > candidate.nat_base ||
            nat_end > candidate.ssa_base ||
            ssa_end > candidate.main_base) {
            return fail(ErrorCode::InvalidCheckpointPack, first_byte, first, slot,
                        "metadata address table contains overlapping regions");
        }
        return ErrorCode::Ok;
    };

    CpCandidate first_cp{};
    CpCandidate second_cp{};
    const ErrorCode first_ec = validate_cp(0, first_cp);
    const ParseError first_error = error_;
    const ErrorCode second_ec = validate_cp(1, second_cp);
    const ParseError second_error = error_;

    const CpCandidate* selected = nullptr;
    if (first_ec == ErrorCode::Ok && second_ec == ErrorCode::Ok) {
        selected = second_cp.version >= first_cp.version ? &second_cp : &first_cp;
    } else if (first_ec == ErrorCode::Ok) {
        selected = &first_cp;
    } else if (second_ec == ErrorCode::Ok) {
        selected = &second_cp;
    } else {
        error_ = first_error;
        return fail(ErrorCode::NoValidCheckpoint, first_error.offset,
                    first_error.block, first_error.index,
                    std::string("primary: ") + first_error.detail +
                        "; backup: " + second_error.detail);
    }

    const CpCandidate cp = *selected;
    image_.block_size = BLOCK_SIZE;
    image_.blocks_per_segment = blocks_per_segment;
    image_.section_count = section_count;
    image_.segments_per_section = segs_per_section;
    image_.main_segments = main_segments;
    image_.total_blocks = total_blocks;
    image_.cp_payload_blocks = cp.cp_payload;
    image_.image_size = image_size;
    image_.cp_base = uint64_t{cp.first_block} * BLOCK_SIZE;
    image_.sit_base = uint64_t{cp.sit_base} * BLOCK_SIZE;
    image_.nat_base = uint64_t{cp.nat_base} * BLOCK_SIZE;
    image_.main_base = uint64_t{cp.main_base} * BLOCK_SIZE;
    image_.selected_checkpoint = cp.slot;
    image_.checkpoint_version = cp.version;

    size_t nat_bytes = 0;
    size_t sit_bytes = 0;
    if (nid_count > std::numeric_limits<size_t>::max() / sizeof(NatEntry) ||
        main_segments > std::numeric_limits<size_t>::max() / sizeof(SitEntry)) {
        return fail(ErrorCode::ResourceLimit, 0, 0, 0,
                    "metadata array size overflows");
    }
    nat_bytes = size_t{nid_count} * sizeof(NatEntry);
    sit_bytes = size_t{main_segments} * sizeof(SitEntry);
    if (nat_bytes > options.metadata_heap_budget ||
        sit_bytes > options.metadata_heap_budget - nat_bytes) {
        return fail(ErrorCode::ResourceLimit, 0, 0, 0,
                    "NAT/SIT views exceed configured heap budget");
    }
    try {
        nat_entries_.assign(size_t{nid_count}, NatEntry{});
        sit_entries_.assign(size_t{main_segments}, SitEntry{});
    } catch (const std::bad_alloc&) {
        return fail(ErrorCode::ResourceLimit, 0, 0, 0,
                    "allocation for NAT/SIT views failed");
    }
    stats_.parser_heap_bytes = nat_bytes + sit_bytes;

    for (uint32_t nid = 0; nid < nid_count; ++nid) {
        nat_entries_[nid].nid = nid;
    }

    const uint32_t journal_block = cp.first_block + 2u;
    if (auto ec = read_block(journal_block); ec != ErrorCode::Ok) return ec;
    const std::byte* journal = current.data();
    const uint16_t journal_count = detail::le16_at(journal);
    if (journal_count > NAT_JOURNAL_ENTRIES) {
        return fail(ErrorCode::InvalidCheckpointPack,
                    uint64_t{journal_block} * BLOCK_SIZE, journal_block,
                    journal_count, "NAT journal count exceeds journal capacity");
    }

    for (uint16_t journal_index = 0; journal_index < journal_count;
         ++journal_index) {
        const uint32_t nid = detail::le32_at(
            journal + 4u + uint64_t{journal_index} * sizeof(uint32_t));
        const uint32_t address = detail::le32_at(
            journal + sizeof(uint32_t) +
                uint64_t{NAT_JOURNAL_ENTRIES} * sizeof(uint32_t) +
                uint64_t{journal_index} * sizeof(uint32_t));
        if (nid >= nid_count) {
            return fail(ErrorCode::InvalidNid,
                        uint64_t{journal_block} * BLOCK_SIZE, journal_block,
                        nid, "NAT journal nid is outside superblock nid range");
        }
        if (address == NEW_ADDR || address == COMPR_ADDR) {
            return fail(ErrorCode::InvalidNat,
                        uint64_t{journal_block} * BLOCK_SIZE, journal_block,
                        nid, "NAT journal contains an illegal volatile address");
        }
        if (options.reject_reserved_nat_address &&
            nid >= MIN_USER_NID &&
            address != NULL_ADDR && address < main_pack_start) {
            return fail(ErrorCode::InvalidNat,
                        uint64_t{journal_block} * BLOCK_SIZE, journal_block,
                        nid, "NAT journal address points into a reserved region");
        }
        if (address != NULL_ADDR && address >= total_blocks) {
            return fail(ErrorCode::InvalidNat,
                        uint64_t{journal_block} * BLOCK_SIZE, journal_block,
                        nid, "NAT journal address is outside the image");
        }
        auto& entry = nat_entries_[nid];
        entry.nid = nid;
        entry.block_address = address;
        entry.journal_override = true;
        ++stats_.nat_journal_overrides;
    }

    for (uint32_t nat_block_index = 0; nat_block_index < cp.nat_blocks;
         ++nat_block_index) {
        uint64_t block_number64 = 0;
        if (!checked_add(cp.nat_base, nat_block_index, block_number64) ||
            block_number64 >= total_blocks) {
            return fail(ErrorCode::InvalidNat, 0,
                        static_cast<uint32_t>(block_number64), nat_block_index,
                        "NAT block offset overflows or leaves the image");
        }
        const uint32_t block_number = static_cast<uint32_t>(block_number64);
        if (auto ec = read_block(block_number); ec != ErrorCode::Ok) return ec;

        for (uint32_t entry_index = 0; entry_index < NAT_ENTRY_PER_BLOCK;
             ++entry_index) {
            const uint32_t nid =
                nat_block_index * NAT_ENTRY_PER_BLOCK + entry_index;
            if (nid >= nid_count) break;
            const uint64_t entry_offset =
                uint64_t{entry_index} * sizeof(RawNatEntry);
            const std::byte* raw = current.data() + entry_offset;
            const uint32_t version = static_cast<uint8_t>(raw[0]);
            const uint32_t inode_nid = detail::le32_at(raw + 1);
            const uint32_t address = detail::le32_at(raw + 5);

            if (inode_nid >= nid_count) {
                return fail(ErrorCode::InvalidNid,
                            uint64_t{block_number} * BLOCK_SIZE + entry_offset,
                            block_number, nid,
                            "NAT entry inode nid is outside the nid range");
            }
            if (address == NEW_ADDR || address == COMPR_ADDR) {
                return fail(ErrorCode::InvalidNat,
                            uint64_t{block_number} * BLOCK_SIZE + entry_offset,
                            block_number, nid,
                            "NAT entry contains an illegal volatile address");
            }
            if (options.reject_reserved_nat_address &&
                nid >= MIN_USER_NID &&
                address != NULL_ADDR && address < main_pack_start) {
                return fail(ErrorCode::InvalidNat,
                            uint64_t{block_number} * BLOCK_SIZE + entry_offset,
                            block_number, nid,
                            "NAT address points into a reserved region");
            }
            if (address != NULL_ADDR && address >= total_blocks) {
                return fail(ErrorCode::InvalidNat,
                            uint64_t{block_number} * BLOCK_SIZE + entry_offset,
                            block_number, nid, "NAT address is outside the image");
            }

            auto& entry = nat_entries_[nid];
            if (!entry.journal_override) {
                entry.inode_nid = inode_nid;
                entry.block_address = address;
                entry.version = version;
            } else {
                entry.inode_nid = inode_nid;
                entry.version = version;
            }
        }
    }

    std::vector<uint8_t> chain_state(nid_count, 0);
    for (uint32_t start_nid = 0; start_nid < nid_count; ++start_nid) {
        if (chain_state[start_nid] != 0) continue;
        uint32_t current_nid = start_nid;
        while (true) {
            if (current_nid >= nid_count) {
                return fail(ErrorCode::InvalidNid, 0, 0, start_nid,
                            "NAT inode chain leaves nid range");
            }
            if (chain_state[current_nid] == 2) break;
            if (chain_state[current_nid] == 1) {
                if (current_nid < MIN_USER_NID &&
                    nat_entries_[current_nid].inode_nid == current_nid) {
                    break;
                }
                return fail(ErrorCode::NidLoop, 0, 0, current_nid,
                            "NAT inode chain contains a loop");
            }
            chain_state[current_nid] = 1;
            current_nid = nat_entries_[current_nid].inode_nid;
        }

        uint32_t mark_nid = start_nid;
        while (chain_state[mark_nid] == 1) {
            chain_state[mark_nid] = 2;
            const uint32_t next_nid = nat_entries_[mark_nid].inode_nid;
            if (next_nid >= nid_count) break;
            mark_nid = next_nid;
        }
    }

    for (uint32_t sit_block_index = 0; sit_block_index < cp.sit_blocks;
         ++sit_block_index) {
        uint64_t block_number64 = 0;
        if (!checked_add(cp.sit_base, sit_block_index, block_number64) ||
            block_number64 >= total_blocks) {
            return fail(ErrorCode::InvalidSit, 0,
                        static_cast<uint32_t>(block_number64), sit_block_index,
                        "SIT block offset overflows or leaves the image");
        }
        const uint32_t block_number = static_cast<uint32_t>(block_number64);
        if (auto ec = read_block(block_number); ec != ErrorCode::Ok) return ec;

        for (uint32_t entry_index = 0; entry_index < SIT_ENTRY_PER_BLOCK;
             ++entry_index) {
            const uint32_t segment_number =
                sit_block_index * SIT_ENTRY_PER_BLOCK + entry_index;
            if (segment_number >= main_segments) break;
            const uint64_t entry_offset =
                uint64_t{entry_index} * sizeof(RawSitEntry);
            const auto raw = copy_packed<RawSitEntry>(
                current.data() + entry_offset);
            const uint16_t valid_count = detail::le16_at(
                reinterpret_cast<const std::byte*>(&raw.valid_block_count));
            if (valid_count > blocks_per_segment) {
                return fail(ErrorCode::InvalidSit,
                            uint64_t{block_number} * BLOCK_SIZE + entry_offset,
                            block_number, segment_number,
                            "SIT valid block count exceeds segment size");
            }

            SitEntry& entry = sit_entries_[segment_number];
            entry.segment_number = segment_number;
            entry.valid_block_count = valid_count;
            std::memcpy(entry.valid_bitmap.data(), raw.valid_map,
                        entry.valid_bitmap.size());

            const uint16_t bitmap_count = detail::popcount128(
                entry.valid_bitmap.data(), blocks_per_segment);
            if (options.require_sit_bitmap_consistency &&
                bitmap_count != valid_count) {
                return fail(ErrorCode::InvalidSit,
                            uint64_t{block_number} * BLOCK_SIZE + entry_offset,
                            block_number, segment_number,
                            "SIT bitmap and valid block count disagree");
            }

            for (uint32_t bit = blocks_per_segment; bit < 960u; ++bit) {
                if (bit >= entry.valid_bitmap.size() * 8u) break;
                if ((entry.valid_bitmap[bit / 8u] & (1u << (bit % 8u))) != 0) {
                    return fail(ErrorCode::InvalidSit,
                                uint64_t{block_number} * BLOCK_SIZE +
                                    entry_offset,
                                block_number, segment_number,
                                "SIT bitmap contains bits beyond segment size");
                }
            }
        }
    }

    for (uint32_t ssa_block_index = 0; ssa_block_index < cp.ssa_blocks;
         ++ssa_block_index) {
        uint64_t block_number64 = 0;
        if (!checked_add(cp.ssa_base, ssa_block_index, block_number64) ||
            block_number64 >= cp.main_base) {
            return fail(ErrorCode::OrphanSummary, 0,
                        static_cast<uint32_t>(block_number64),
                        ssa_block_index,
                        "SSA block offset leaves the summary area");
        }
        const uint32_t block_number = static_cast<uint32_t>(block_number64);
        if (ssa_block_index >= main_segments ||
            sit_entries_[ssa_block_index].segment_number != ssa_block_index) {
            return fail(ErrorCode::OrphanSummary,
                        uint64_t{block_number} * BLOCK_SIZE, block_number,
                        ssa_block_index, "summary page has no SIT segment");
        }
        if (auto ec = read_block(block_number); ec != ErrorCode::Ok) return ec;
    }

    const auto finished = std::chrono::steady_clock::now();
    stats_.elapsed_nanoseconds = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            finished - started)
            .count());
    return ErrorCode::Ok;
}

}  // namespace f2fsro
