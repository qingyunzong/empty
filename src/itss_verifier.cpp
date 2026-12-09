#include "itss/itss_verifier.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>
#include <limits>
#include <string_view>
#include <vector>

namespace itss {

const char* error_code_name(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "Ok";
        case ErrorCode::InvalidArgument: return "InvalidArgument";
        case ErrorCode::InputTooLarge: return "InputTooLarge";
        case ErrorCode::TruncatedInput: return "TruncatedInput";
        case ErrorCode::BadMagic: return "BadMagic";
        case ErrorCode::UnsupportedVersion: return "UnsupportedVersion";
        case ErrorCode::InvalidHeaderLength: return "InvalidHeaderLength";
        case ErrorCode::InvalidItsfHeader: return "InvalidItsfHeader";
        case ErrorCode::InvalidHeaderSection: return "InvalidHeaderSection";
        case ErrorCode::HeaderFileSizeMismatch: return "HeaderFileSizeMismatch";
        case ErrorCode::SectionRangeOutOfBounds: return "SectionRangeOutOfBounds";
        case ErrorCode::SectionOverlap: return "SectionOverlap";
        case ErrorCode::DirectoryHeaderTruncated: return "DirectoryHeaderTruncated";
        case ErrorCode::InvalidDirectoryHeader: return "InvalidDirectoryHeader";
        case ErrorCode::InvalidChunkSize: return "InvalidChunkSize";
        case ErrorCode::InvalidQuickrefDensity: return "InvalidQuickrefDensity";
        case ErrorCode::DirectoryLayoutMismatch: return "DirectoryLayoutMismatch";
        case ErrorCode::TooManyBlocks: return "TooManyBlocks";
        case ErrorCode::BlockRangeOutOfBounds: return "BlockRangeOutOfBounds";
        case ErrorCode::BadBlockSignature: return "BadBlockSignature";
        case ErrorCode::InvalidBlockNumber: return "InvalidBlockNumber";
        case ErrorCode::ListingLinkCycle: return "ListingLinkCycle";
        case ErrorCode::ListingLinkMismatch: return "ListingLinkMismatch";
        case ErrorCode::ListingChainClosure: return "ListingChainClosure";
        case ErrorCode::DirectoryOrderMismatch: return "DirectoryOrderMismatch";
        case ErrorCode::IndexRootInvalid: return "IndexRootInvalid";
        case ErrorCode::IndexCycle: return "IndexCycle";
        case ErrorCode::IndexChildOutOfBounds: return "IndexChildOutOfBounds";
        case ErrorCode::IndexTreeClosure: return "IndexTreeClosure";
        case ErrorCode::EncodedIntegerTruncated: return "EncodedIntegerTruncated";
        case ErrorCode::EncodedIntegerOverflow: return "EncodedIntegerOverflow";
        case ErrorCode::InvalidUtf8Name: return "InvalidUtf8Name";
        case ErrorCode::NameTooLong: return "NameTooLong";
        case ErrorCode::EntryRangeOutOfBounds: return "EntryRangeOutOfBounds";
        case ErrorCode::TooManyEntries: return "TooManyEntries";
        case ErrorCode::QuickrefLengthInvalid: return "QuickrefLengthInvalid";
        case ErrorCode::QuickrefCountMismatch: return "QuickrefCountMismatch";
        case ErrorCode::QuickrefOffsetMismatch: return "QuickrefOffsetMismatch";
        case ErrorCode::ResetTableTruncated: return "ResetTableTruncated";
        case ErrorCode::ResetTableHeaderInvalid: return "ResetTableHeaderInvalid";
        case ErrorCode::ResetTableSizeMismatch: return "ResetTableSizeMismatch";
        case ErrorCode::ResetTableCountMismatch: return "ResetTableCountMismatch";
        case ErrorCode::ResetTableBlockSizeInvalid: return "ResetTableBlockSizeInvalid";
        case ErrorCode::ResetTableOffsetOverlap: return "ResetTableOffsetOverlap";
        case ErrorCode::ResetTableOffsetOutOfBounds: return "ResetTableOffsetOutOfBounds";
        case ErrorCode::ResetTableContentMismatch: return "ResetTableContentMismatch";
        case ErrorCode::ContentObjectOverlap: return "ContentObjectOverlap";
        case ErrorCode::InternalError: return "InternalError";
    }
    return "Unknown";
}

const Issue* Report::first_issue() const noexcept {
    return issues.empty() ? nullptr : &issues.front();
}

std::string Report::diagnostic() const {
    if (valid || issues.empty()) {
        return "ITSS container verification passed";
    }
    const Issue& issue = issues.front();
    std::ostringstream result;
    result << error_code_name(issue.code) << " at offset 0x" << std::hex << issue.offset;
    if (issue.value != 0) {
        result << " (value 0x" << issue.value << std::dec << ")";
    }
    if (!issue.message.empty()) {
        result << std::dec << ": " << issue.message;
    }
    return result.str();
}

namespace {

struct ParseFailure {
    Issue issue;
};

struct ParsedBlock {
    BlockRecord record;
    std::vector<std::size_t> entry_indices;
    std::vector<std::uint32_t> entry_starts;
};

class Parser {
public:
    Parser(std::span<const std::uint8_t> container, const Options& options, Report& report)
        : data_(container), options_(options), report_(report), size_(container.size()) {}

    void run() {
        report_.input_size = size_;
        if (size_ < 4) {
            fail(ErrorCode::TruncatedInput, 0, "at least the ITSF signature is required");
        }
        if (read_u32(0) != kSignatureItfs) {
            fail(ErrorCode::BadMagic, 0, "expected the ITSF signature");
        }
        if (size_ > options_.max_input_bytes) {
            fail(ErrorCode::InputTooLarge, size_, "container exceeds configured size limit");
        }
        parse_itsf();
    }

private:
    std::span<const std::uint8_t> data_;
    const Options& options_;
    Report& report_;
    std::uint64_t size_;
    std::uint64_t content_base_ = 0;
    std::vector<ParsedBlock> blocks_;

    [[noreturn]] void fail(ErrorCode code, std::uint64_t offset, std::string message,
                           std::uint64_t value = 0) {
        throw ParseFailure{Issue{code, offset, value, std::move(message)}};
    }

    bool has_range(std::uint64_t offset, std::uint64_t length) const noexcept {
        return length <= size_ && offset <= size_ - length;
    }

    void require_range(std::uint64_t offset, std::uint64_t length, ErrorCode code,
                       std::string_view context) {
        if (!has_range(offset, length)) {
            fail(code, offset, std::string(context) + " range extends outside container", length);
        }
    }

    std::uint8_t read_u8(std::uint64_t offset) {
        if (offset >= size_) {
            fail(ErrorCode::TruncatedInput, offset, "unexpected end of container");
        }
        return data_[static_cast<std::size_t>(offset)];
    }

    std::uint16_t read_u16(std::uint64_t offset) {
        require_range(offset, 2, ErrorCode::TruncatedInput, "u16 read");
        std::uint16_t value = 0;
        std::memcpy(&value, data_.data() + static_cast<std::size_t>(offset), sizeof(value));
        return value;
    }

    std::uint32_t read_u32(std::uint64_t offset) {
        require_range(offset, 4, ErrorCode::TruncatedInput, "u32 read");
        std::uint32_t value = 0;
        std::memcpy(&value, data_.data() + static_cast<std::size_t>(offset), sizeof(value));
        return value;
    }

    std::int32_t read_i32(std::uint64_t offset) {
        std::uint32_t raw = read_u32(offset);
        std::int32_t value = 0;
        std::memcpy(&value, &raw, sizeof(value));
        return value;
    }

    std::uint64_t read_u64(std::uint64_t offset) {
        require_range(offset, 8, ErrorCode::TruncatedInput, "u64 read");
        std::uint64_t value = 0;
        std::memcpy(&value, data_.data() + static_cast<std::size_t>(offset), sizeof(value));
        return value;
    }

    // Decodes the big-endian 7-bit groups used by ITSS directory entries.
    // The shift is checked before it is performed so a long or over-wide
    // encoding cannot trigger unsigned overflow or undefined shift behavior.
    std::uint64_t decode_encint(std::uint64_t position, std::uint64_t end,
                                std::uint64_t& next_position) {
        constexpr std::uint64_t max_before_shift = std::numeric_limits<std::uint64_t>::max() >> 7;
        std::uint64_t value = 0;

        for (unsigned byte_index = 0; byte_index < 10; ++byte_index) {
            if (position >= end || position >= size_) {
                fail(ErrorCode::EncodedIntegerTruncated, position,
                     "variable-length integer is truncated");
            }
            const std::uint8_t byte = data_[static_cast<std::size_t>(position)];
            ++position;

            if (value > max_before_shift) {
                fail(ErrorCode::EncodedIntegerOverflow, position - 1,
                     "variable-length integer exceeds 64 bits");
            }
            value = (value << 7) | static_cast<std::uint64_t>(byte & 0x7FU);

            if ((byte & 0x80U) == 0) {
                next_position = position;
                return value;
            }
        }

        fail(ErrorCode::EncodedIntegerOverflow, position,
             "variable-length integer has more than ten bytes");
    }

    static bool is_valid_utf8(const std::uint8_t* bytes, std::size_t length) noexcept {
        std::size_t index = 0;
        while (index < length) {
            const std::uint8_t leading = bytes[index];
            if (leading < 0x80U) {
                ++index;
                continue;
            }

            unsigned expected_length = 0;
            std::uint32_t codepoint = 0;
            if ((leading & 0xE0U) == 0xC0U) {
                expected_length = 2;
                codepoint = leading & 0x1FU;
            } else if ((leading & 0xF0U) == 0xE0U) {
                expected_length = 3;
                codepoint = leading & 0x0FU;
            } else if ((leading & 0xF8U) == 0xF0U) {
                expected_length = 4;
                codepoint = leading & 0x07U;
            } else {
                return false;
            }

            if (index + expected_length > length) {
                return false;
            }
            for (unsigned continuation = 1; continuation < expected_length; ++continuation) {
                if ((bytes[index + continuation] & 0xC0U) != 0x80U) {
                    return false;
                }
                codepoint = (codepoint << 6) |
                            static_cast<std::uint32_t>(bytes[index + continuation] & 0x3FU);
            }

            if ((expected_length == 2 && codepoint < 0x80U) ||
                (expected_length == 3 && codepoint < 0x800U) ||
                (expected_length == 4 && codepoint < 0x10000U) ||
                codepoint > 0x10FFFFU ||
                (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) {
                return false;
            }
            index += expected_length;
        }
        return true;
    }

    static int ascii_case_fold(std::uint8_t value) noexcept {
        if (value >= 'A' && value <= 'Z') {
            return value + ('a' - 'A');
        }
        return value;
    }

    static bool case_insensitive_less(std::string_view left, std::string_view right) noexcept {
        const std::size_t common = std::min(left.size(), right.size());
        for (std::size_t index = 0; index < common; ++index) {
            const int left_value = ascii_case_fold(static_cast<std::uint8_t>(left[index]));
            const int right_value = ascii_case_fold(static_cast<std::uint8_t>(right[index]));
            if (left_value != right_value) {
                return left_value < right_value;
            }
        }
        return left.size() < right.size();
    }

    static bool ends_with_ci(std::string_view value, std::string_view suffix) noexcept {
        if (value.size() < suffix.size()) {
            return false;
        }
        const std::size_t offset = value.size() - suffix.size();
        for (std::size_t index = 0; index < suffix.size(); ++index) {
            if (ascii_case_fold(static_cast<std::uint8_t>(value[offset + index])) !=
                ascii_case_fold(static_cast<std::uint8_t>(suffix[index]))) {
                return false;
            }
        }
        return true;
    }

    static bool contains_utf16le(std::span<const std::uint8_t> haystack,
                                std::string_view needle) {
        std::vector<std::uint8_t> encoded;
        encoded.reserve(needle.size() * 2);
        for (char ch : needle) {
            const std::uint16_t unit = static_cast<std::uint16_t>(static_cast<std::uint8_t>(ch));
            encoded.push_back(static_cast<std::uint8_t>(unit & 0xFFU));
            encoded.push_back(static_cast<std::uint8_t>((unit >> 8) & 0xFFU));
        }
        return std::search(haystack.begin(), haystack.end(), encoded.begin(), encoded.end()) !=
               haystack.end();
    }

    void parse_itsf() {
        if (size_ < 0x60) {
            fail(ErrorCode::TruncatedInput, size_, "ITSF header requires at least 0x60 bytes");
        }

        const std::uint32_t version = read_u32(4);
        if (version != 3) {
            fail(ErrorCode::UnsupportedVersion, 4, "only ITSF version 3 is verified", version);
        }

        const std::uint32_t header_length = read_u32(8);
        report_.itsf_header_length = header_length;
        if (header_length < 0x60 || header_length > size_) {
            fail(ErrorCode::InvalidHeaderLength, 8, "invalid ITSF header length", header_length);
        }
        if (read_u32(0x0C) != 1) {
            fail(ErrorCode::InvalidItsfHeader, 0x0C, "ITS F unknown field must be one");
        }

        const std::uint64_t section0_offset = read_u64(0x38);
        const std::uint64_t section0_length = read_u64(0x40);
        const std::uint64_t directory_offset = read_u64(0x48);
        const std::uint64_t directory_length = read_u64(0x50);
        content_base_ = read_u64(0x58);
        report_.directory_offset = directory_offset;
        report_.directory_length = directory_length;
        report_.content_offset = content_base_;

        require_range(section0_offset, section0_length, ErrorCode::SectionRangeOutOfBounds,
                      "ITSF header section 0");
        require_range(directory_offset, directory_length, ErrorCode::SectionRangeOutOfBounds,
                      "ITSF directory section");
        if (content_base_ > size_) {
            fail(ErrorCode::SectionRangeOutOfBounds, 0x58,
                 "content section offset is outside container", content_base_);
        }

        if (options_.strict_header_closure) {
            if (section0_offset != header_length) {
                fail(ErrorCode::InvalidItsfHeader, 0x38,
                     "header section 0 must immediately follow the ITSF header",
                     section0_offset);
            }
            if (section0_offset + section0_length != directory_offset) {
                fail(ErrorCode::InvalidItsfHeader, 0x40,
                     "header section 0 and ITSP directory are not contiguous");
            }
            if (directory_offset + directory_length != content_base_) {
                fail(ErrorCode::InvalidItsfHeader, 0x50,
                     "ITSP directory end must equal content section offset");
            }
        }

        if (section0_length < 0x18) {
            fail(ErrorCode::InvalidHeaderSection, section0_offset,
                 "header section 0 is too small");
        }
        if (read_u32(section0_offset) != 0x000001FEU) {
            fail(ErrorCode::InvalidHeaderSection, section0_offset,
                 "header section 0 magic/constant is invalid");
        }
        const std::uint64_t declared_file_size = read_u64(section0_offset + 8);
        if (declared_file_size != size_) {
            fail(ErrorCode::HeaderFileSizeMismatch, section0_offset + 8,
                 "header section 0 file size does not match the container span",
                 declared_file_size);
        }
        if (read_u32(section0_offset + 0x10) != 0 || read_u32(section0_offset + 0x14) != 0) {
            fail(ErrorCode::InvalidHeaderSection, section0_offset + 0x10,
                 "reserved header section 0 fields are nonzero");
        }

        parse_directory(directory_offset, directory_length);
    }

    void parse_directory(std::uint64_t directory_offset, std::uint64_t directory_length) {
        if (directory_length < 0x54) {
            fail(ErrorCode::DirectoryHeaderTruncated, directory_offset,
                 "ITSP directory header requires at least 0x54 bytes");
        }
        if (read_u32(directory_offset) != kSignatureItsp) {
            fail(ErrorCode::InvalidDirectoryHeader, directory_offset,
                 "directory section does not start with ITSP");
        }

        report_.directory_version = read_u32(directory_offset + 4);
        if (report_.directory_version != 1) {
            fail(ErrorCode::UnsupportedVersion, directory_offset + 4,
                 "only ITSP version 1 is verified", report_.directory_version);
        }

        const std::uint32_t directory_header_length = read_u32(directory_offset + 8);
        report_.directory_header_length = directory_header_length;
        if (directory_header_length < 0x54 || directory_header_length > directory_length) {
            fail(ErrorCode::InvalidDirectoryHeader, directory_offset + 8,
                 "invalid ITSP header length", directory_header_length);
        }

        const std::uint32_t chunk_size = read_u32(directory_offset + 0x10);
        report_.directory_chunk_size = chunk_size;
        if (chunk_size < 32) {
            fail(ErrorCode::InvalidChunkSize, directory_offset + 0x10,
                 "directory chunk size is too small", chunk_size);
        }

        const std::uint32_t density = read_u32(directory_offset + 0x14);
        report_.quickref_density = density;
        if (density > options_.max_quickref_density) {
            fail(ErrorCode::InvalidQuickrefDensity, directory_offset + 0x14,
                 "quickref density is outside the configured safe range", density);
        }

        report_.index_depth = read_u32(directory_offset + 0x18);
        if (report_.index_depth < 1 || report_.index_depth > 32) {
            fail(ErrorCode::InvalidDirectoryHeader, directory_offset + 0x18,
                 "index tree depth is invalid", report_.index_depth);
        }

        const auto block_reference = [](std::uint32_t raw) -> std::int64_t {
            return raw == 0xFFFFFFFFU ? -1 : static_cast<std::int64_t>(raw);
        };
        report_.root_index_block = block_reference(read_u32(directory_offset + 0x1C));
        report_.first_listing_block = block_reference(read_u32(directory_offset + 0x20));
        report_.last_listing_block = block_reference(read_u32(directory_offset + 0x24));
        const std::uint32_t directory_block_count = read_u32(directory_offset + 0x2C);
        report_.directory_block_count = directory_block_count;

        if (directory_header_length >= 0x48 &&
            read_u32(directory_offset + 0x44) != directory_header_length) {
            fail(ErrorCode::DirectoryLayoutMismatch, directory_offset + 0x44,
                 "duplicate ITSP header length does not match",
                 read_u32(directory_offset + 0x44));
        }

        if (directory_block_count > options_.max_directory_blocks) {
            fail(ErrorCode::TooManyBlocks, directory_offset + 0x2C,
                 "directory block count exceeds configured limit", directory_block_count);
        }

        std::uint64_t slot_bytes = static_cast<std::uint64_t>(directory_block_count) *
                                   static_cast<std::uint64_t>(chunk_size);
        if (directory_block_count != 0 &&
            chunk_size > std::numeric_limits<std::uint64_t>::max() / directory_block_count) {
            fail(ErrorCode::DirectoryLayoutMismatch, directory_offset + 0x2C,
                 "directory slot size multiplication overflows");
        }
        const std::uint64_t expected_directory_length =
            static_cast<std::uint64_t>(directory_header_length) + slot_bytes;
        if (expected_directory_length > directory_length) {
            fail(ErrorCode::DirectoryLayoutMismatch, directory_offset + 0x2C,
                 "ITSP header and block slots exceed directory section",
                 expected_directory_length);
        }
        if (options_.strict_header_closure && expected_directory_length != directory_length) {
            fail(ErrorCode::DirectoryLayoutMismatch, directory_offset + directory_length,
                 "ITSP section is not exactly header plus declared block slots",
                 expected_directory_length);
        }

        blocks_.resize(directory_block_count);

        for (std::uint32_t block_number = 0; block_number < directory_block_count;
             ++block_number) {
            const std::uint64_t slot_relative =
                static_cast<std::uint64_t>(directory_header_length) +
                static_cast<std::uint64_t>(block_number) * chunk_size;
            const std::uint64_t block_offset = directory_offset + slot_relative;
            const std::uint32_t signature = read_u32(block_offset);

            ParsedBlock parsed;
            parsed.record.number = block_number;
            parsed.record.file_offset = block_offset;
            parsed.record.signature = signature;

            std::uint32_t header_end = 0;
            if (signature == kSignaturePmgl) {
                parsed.record.is_listing = true;
                header_end = 0x14;
                parsed.record.previous_block = read_i32(block_offset + 0x0C);
                parsed.record.next_block = read_i32(block_offset + 0x10);
            } else if (signature == kSignaturePmgi) {
                parsed.record.is_index = true;
                header_end = 0x08;
            } else {
                fail(ErrorCode::BadBlockSignature, block_offset,
                     "directory block signature is neither PMGL nor PMGI", signature);
            }

            const std::uint32_t quickref_length = read_u32(block_offset + 4);
            parsed.record.quickref_length = quickref_length;
            if (quickref_length < 2 || quickref_length > chunk_size) {
                fail(ErrorCode::QuickrefLengthInvalid, block_offset + 4,
                     "quickref/free area length is outside [2, chunk_size]",
                     quickref_length);
            }

            const std::uint32_t entry_limit_relative = chunk_size - quickref_length;
            if (header_end > entry_limit_relative) {
                fail(ErrorCode::QuickrefLengthInvalid, block_offset + 4,
                     "quickref area leaves no room for the block header");
            }

            const std::uint64_t entry_limit_absolute = block_offset + entry_limit_relative;
            std::uint32_t cursor = header_end;
            std::uint32_t entry_count = 0;

            while (cursor < entry_limit_relative) {
                if (report_.entry_count >= options_.max_total_entries) {
                    fail(ErrorCode::TooManyEntries, block_offset + cursor,
                         "total directory entry count exceeds configured limit");
                }
                if (entry_count >= options_.max_entries_per_block) {
                    fail(ErrorCode::TooManyEntries, block_offset + cursor,
                         "entries in one block exceed configured limit");
                }

                parsed.entry_starts.push_back(cursor);
                const std::uint64_t encoding_offset = block_offset + cursor;
                std::uint64_t next_position = 0;
                std::uint64_t name_length =
                    decode_encint(encoding_offset, entry_limit_absolute, next_position);

                if (name_length > options_.max_name_bytes) {
                    fail(ErrorCode::NameTooLong, encoding_offset,
                         "directory name exceeds configured limit", name_length);
                }
                const std::uint64_t name_start = next_position;
                const std::uint64_t name_end = name_start + name_length;
                if (name_end > entry_limit_absolute) {
                    fail(ErrorCode::EntryRangeOutOfBounds, encoding_offset,
                         "directory name crosses the entry/quickref boundary", name_length);
                }
                if (name_length == 0 ||
                    !is_valid_utf8(data_.data() + static_cast<std::size_t>(name_start),
                                   static_cast<std::size_t>(name_length))) {
                    fail(ErrorCode::InvalidUtf8Name, name_start,
                         "directory name is empty or not valid UTF-8");
                }

                DirectoryEntry entry;
                entry.name.assign(
                    reinterpret_cast<const char*>(data_.data() + static_cast<std::size_t>(name_start)),
                    static_cast<std::size_t>(name_length));
                entry.block_number = block_number;
                entry.index_in_block = entry_count;
                entry.encoding_offset = encoding_offset;

                std::uint64_t field_position = name_end;
                if (parsed.record.is_listing) {
                    entry.section = decode_encint(field_position, entry_limit_absolute,
                                                  field_position);
                    entry.offset = decode_encint(field_position, entry_limit_absolute,
                                                  field_position);
                    entry.length = decode_encint(field_position, entry_limit_absolute,
                                                  field_position);
                } else {
                    entry.is_index = true;
                    const std::uint64_t child =
                        decode_encint(field_position, entry_limit_absolute, field_position);
                    if (child > std::numeric_limits<std::uint32_t>::max()) {
                        fail(ErrorCode::IndexChildOutOfBounds, field_position,
                             "PMGI child block number does not fit u32", child);
                    }
                    entry.child_block = static_cast<std::int64_t>(child);
                }

                cursor = static_cast<std::uint32_t>(field_position - block_offset);
                if (cursor > entry_limit_relative) {
                    fail(ErrorCode::EntryRangeOutOfBounds, encoding_offset,
                         "directory entry crosses the entry/quickref boundary");
                }

                report_.entries.push_back(std::move(entry));
                ++report_.entry_count;
                ++entry_count;
                parsed.entry_indices.push_back(report_.entries.size() - 1);
            }

            if (cursor != entry_limit_relative) {
                fail(ErrorCode::EntryRangeOutOfBounds, block_offset + cursor,
                     "directory entry region does not end at the quickref boundary");
            }

            parsed.record.entry_count = entry_count;
            parsed.record.entries_end_offset = block_offset + cursor;

            const std::uint16_t tail_count = read_u16(block_offset + chunk_size - 2);
            if (tail_count != entry_count) {
                fail(ErrorCode::QuickrefCountMismatch, block_offset + chunk_size - 2,
                     "quickref trailing entry count does not match parsed entries",
                     tail_count);
            }

            if (options_.verify_quickref) {
                validate_quickref(block_offset, chunk_size, header_end, parsed.entry_starts,
                                  entry_count, density);
            }

            blocks_[block_number] = std::move(parsed);
        }

        for (const ParsedBlock& block : blocks_) {
            report_.blocks.push_back(block.record);
        }

        validate_directory_graph(directory_offset);
        validate_content_and_reset_tables();
    }

    void validate_quickref(std::uint64_t block_offset, std::uint32_t chunk_size,
                           std::uint32_t header_end,
                           const std::vector<std::uint32_t>& entry_starts,
                           std::uint32_t entry_count, std::uint32_t density) {
        const std::uint64_t step = 1ULL + (1ULL << density);
        for (std::uint64_t sampled_index = step; sampled_index < entry_count;
             sampled_index += step) {
            const std::uint64_t quickref_index = sampled_index / step - 1;
            const std::uint64_t word_offset =
                block_offset + chunk_size - 4 - 2ULL * quickref_index;
            if (word_offset < block_offset + header_end ||
                word_offset + 2 > block_offset + chunk_size) {
                fail(ErrorCode::QuickrefOffsetMismatch, word_offset,
                     "quickref word position is outside its chunk");
            }

            const std::uint16_t stored_offset = read_u16(word_offset);
            const std::uint32_t expected_offset =
                entry_starts[static_cast<std::size_t>(sampled_index)] - header_end;
            if (stored_offset != expected_offset) {
                fail(ErrorCode::QuickrefOffsetMismatch, word_offset,
                     "quickref checkpoint does not point at the sampled entry",
                     stored_offset);
            }
        }
    }

    std::uint8_t block_kind(std::uint32_t number) const {
        if (number >= blocks_.size()) {
            return 0;
        }
        return blocks_[number].record.is_listing ? 1
             : blocks_[number].record.is_index  ? 2
                                                : 0;
    }

    void validate_directory_graph(std::uint64_t directory_offset) {
        const std::uint32_t block_count = report_.directory_block_count;

        if (report_.first_listing_block < 0 ||
            static_cast<std::uint64_t>(report_.first_listing_block) >= block_count ||
            block_kind(static_cast<std::uint32_t>(report_.first_listing_block)) != 1) {
            fail(ErrorCode::ListingChainClosure, directory_offset + 0x20,
                 "ITSP first PMGL block reference is invalid",
                 static_cast<std::uint64_t>(report_.first_listing_block));
        }
        if (report_.last_listing_block < 0 ||
            static_cast<std::uint64_t>(report_.last_listing_block) >= block_count ||
            block_kind(static_cast<std::uint32_t>(report_.last_listing_block)) != 1) {
            fail(ErrorCode::ListingChainClosure, directory_offset + 0x24,
                 "ITSP last PMGL block reference is invalid",
                 static_cast<std::uint64_t>(report_.last_listing_block));
        }
        if (report_.root_index_block != -1) {
            if (report_.root_index_block < 0 ||
                static_cast<std::uint64_t>(report_.root_index_block) >= block_count ||
                block_kind(static_cast<std::uint32_t>(report_.root_index_block)) != 2) {
                fail(ErrorCode::IndexRootInvalid, directory_offset + 0x1C,
                     "ITSP root PMGI block reference is invalid",
                     static_cast<std::uint64_t>(report_.root_index_block));
            }
        }

        std::vector<char> listing_visited(block_count, 0);
        std::vector<std::uint32_t> chain_order;
        chain_order.reserve(block_count);

        std::uint32_t current = static_cast<std::uint32_t>(report_.first_listing_block);
        std::int64_t expected_previous = -1;
        std::uint32_t listing_visited_count = 0;

        while (true) {
            if (current >= block_count || block_kind(current) != 1) {
                fail(ErrorCode::InvalidBlockNumber,
                     blocks_[current < block_count ? current : 0].record.file_offset,
                     "PMGL link points to an invalid block");
            }
            if (listing_visited[current]) {
                fail(ErrorCode::ListingLinkCycle, blocks_[current].record.file_offset + 0x10,
                     "PMGL next-link chain contains a cycle or self-reference");
            }
            listing_visited[current] = 1;
            ++listing_visited_count;
            chain_order.push_back(current);

            const BlockRecord& record = blocks_[current].record;
            if (record.previous_block != expected_previous) {
                fail(ErrorCode::ListingLinkMismatch, record.file_offset + 0x0C,
                     "PMGL previous-link does not match the traversal predecessor",
                     static_cast<std::uint64_t>(record.previous_block));
            }

            const std::int64_t next = record.next_block;
            if (next == -1) {
                if (current != static_cast<std::uint32_t>(report_.last_listing_block)) {
                    fail(ErrorCode::ListingChainClosure, record.file_offset + 0x10,
                         "PMGL chain terminates before the ITSP last listing block");
                }
                break;
            }
            if (next < 0 || static_cast<std::uint64_t>(next) >= block_count ||
                block_kind(static_cast<std::uint32_t>(next)) != 1) {
                fail(ErrorCode::ListingLinkMismatch, record.file_offset + 0x10,
                     "PMGL next-link does not point to a PMGL block",
                     static_cast<std::uint64_t>(next));
            }

            expected_previous = static_cast<std::int64_t>(current);
            current = static_cast<std::uint32_t>(next);
        }

        std::uint32_t physical_listing_count = 0;
        std::uint32_t physical_index_count = 0;
        for (std::uint32_t number = 0; number < block_count; ++number) {
            if (block_kind(number) == 1) {
                ++physical_listing_count;
                if (!listing_visited[number]) {
                    fail(ErrorCode::ListingChainClosure, blocks_[number].record.file_offset,
                         "a PMGL block is unreachable from the ITSP first listing block");
                }
            } else if (block_kind(number) == 2) {
                ++physical_index_count;
            }
        }
        if (listing_visited_count != physical_listing_count) {
            fail(ErrorCode::ListingChainClosure, directory_offset + 0x20,
                 "PMGL chain does not close over every listing block");
        }

        if (options_.verify_sort_order) {
            std::string previous_name;
            bool have_previous = false;
            for (std::uint32_t block_number : chain_order) {
                for (std::size_t entry_index : blocks_[block_number].entry_indices) {
                    const DirectoryEntry& entry = report_.entries[entry_index];
                    if (have_previous && case_insensitive_less(entry.name, previous_name)) {
                        fail(ErrorCode::DirectoryOrderMismatch, entry.encoding_offset,
                             "PMGL names are not in case-insensitive sorted order",
                             entry.name.size());
                    }
                    previous_name = entry.name;
                    have_previous = true;
                }
            }
        }

        std::vector<char> index_visited(block_count, 0);
        std::vector<std::uint32_t> parent_count(block_count, 0);
        std::vector<std::uint32_t> listing_reference_count(block_count, 0);

        if (report_.root_index_block == -1) {
            if (physical_index_count != 0) {
                fail(ErrorCode::IndexTreeClosure, directory_offset + 0x1C,
                     "ITSP declares no root index but PMGI blocks are present");
            }
            return;
        }

        std::vector<std::uint32_t> stack;
        stack.push_back(static_cast<std::uint32_t>(report_.root_index_block));

        while (!stack.empty()) {
            const std::uint32_t node = stack.back();
            stack.pop_back();

            if (index_visited[node]) {
                fail(ErrorCode::IndexCycle, blocks_[node].record.file_offset + 8,
                     "PMGI index tree contains a cycle or self-reference");
            }
            index_visited[node] = 1;

            if (block_kind(node) != 2) {
                fail(ErrorCode::IndexRootInvalid, blocks_[node].record.file_offset,
                     "index traversal reached a non-PMGI node");
            }

            for (std::size_t entry_index : blocks_[node].entry_indices) {
                const DirectoryEntry& entry = report_.entries[entry_index];
                const std::int64_t child = entry.child_block;
                if (child < 0 || static_cast<std::uint64_t>(child) >= block_count) {
                    fail(ErrorCode::IndexChildOutOfBounds, entry.encoding_offset,
                         "PMGI child block number is outside the directory block array",
                         static_cast<std::uint64_t>(child));
                }

                const std::uint32_t child_number = static_cast<std::uint32_t>(child);
                const std::uint8_t kind = block_kind(child_number);
                if (kind != 1 && kind != 2) {
                    fail(ErrorCode::IndexChildOutOfBounds, entry.encoding_offset,
                         "PMGI child is not a PMGL or PMGI block", child_number);
                }

                if (++parent_count[child_number] > 1) {
                    fail(ErrorCode::IndexTreeClosure, entry.encoding_offset,
                         "an index node or listing block has more than one tree parent");
                }

                if (kind == 1) {
                    ++listing_reference_count[child_number];
                } else {
                    stack.push_back(child_number);
                }
            }
        }

        for (std::uint32_t number = 0; number < block_count; ++number) {
            if (block_kind(number) == 2 && !index_visited[number]) {
                fail(ErrorCode::IndexTreeClosure, blocks_[number].record.file_offset,
                     "a PMGI block is unreachable from the root index");
            }
            if (block_kind(number) == 1 && listing_reference_count[number] != 1) {
                fail(ErrorCode::IndexTreeClosure, blocks_[number].record.file_offset,
                     "a PMGL block is not referenced exactly once by the PMGI tree",
                     listing_reference_count[number]);
            }
            if (block_kind(number) == 2 && number != report_.root_index_block &&
                parent_count[number] != 1) {
                fail(ErrorCode::IndexTreeClosure, blocks_[number].record.file_offset,
                     "a PMGI node does not have exactly one parent");
            }
        }
    }

    std::uint32_t detect_compressed_section() {
        std::uint32_t compressed_section = 1;
        for (const DirectoryEntry& entry : report_.entries) {
            if (entry.section != 0 || entry.name != "::DataSpace/NameList" ||
                entry.length == 0) {
                continue;
            }
            const std::uint64_t start = content_base_ + entry.offset;
            if (!has_range(start, entry.length)) {
                continue;
            }
            const std::span<const std::uint8_t> name_list(
                data_.data() + static_cast<std::size_t>(start),
                static_cast<std::size_t>(entry.length));
            if (contains_utf16le(name_list, "MSCompressed")) {
                compressed_section = 1;
            }
        }
        return compressed_section;
    }

    void validate_content_and_reset_tables() {
        if (options_.verify_content_ranges) {
            struct Interval {
                std::uint64_t start;
                std::uint64_t end;
                const DirectoryEntry* entry;
            };
            std::vector<Interval> intervals;
            intervals.reserve(report_.entries.size());

            for (const DirectoryEntry& entry : report_.entries) {
                if (entry.section != 0 || entry.length == 0) {
                    continue;
                }
                if (entry.offset > size_ - content_base_) {
                    fail(ErrorCode::EntryRangeOutOfBounds, entry.encoding_offset,
                         "section 0 object offset is outside the content area",
                         entry.offset);
                }
                const std::uint64_t start = content_base_ + entry.offset;
                const std::uint64_t end = start + entry.length;
                if (end > size_) {
                    fail(ErrorCode::EntryRangeOutOfBounds, entry.encoding_offset,
                         "section 0 object crosses the end of the container", end);
                }
                intervals.push_back({start, end, &entry});
            }

            std::sort(intervals.begin(), intervals.end(),
                      [](const Interval& left, const Interval& right) {
                          if (left.start != right.start) {
                              return left.start < right.start;
                          }
                          return left.end < right.end;
                      });
            for (std::size_t index = 1; index < intervals.size(); ++index) {
                if (intervals[index].start < intervals[index - 1].end) {
                    fail(ErrorCode::ContentObjectOverlap,
                         intervals[index].entry->encoding_offset,
                         "uncompressed content objects have overlapping byte ranges");
                }
            }
        }

        if (!options_.verify_reset_tables) {
            return;
        }

        const std::uint32_t compressed_section = detect_compressed_section();

        for (const DirectoryEntry& reset_entry : report_.entries) {
            if (!ends_with_ci(reset_entry.name, "ResetTable")) {
                continue;
            }
            if (reset_entry.section != 0) {
                fail(ErrorCode::ResetTableContentMismatch, reset_entry.encoding_offset,
                     "ResetTable must be stored in the uncompressed content section");
            }

            const std::uint64_t table_offset = content_base_ + reset_entry.offset;
            const std::uint64_t declared_length = reset_entry.length;
            if (declared_length < 0x28 || !has_range(table_offset, declared_length)) {
                fail(ErrorCode::ResetTableTruncated, table_offset,
                     "ResetTable is truncated or outside the container", declared_length);
            }

            const std::uint32_t version = read_u32(table_offset);
            if (version != 2 && version != 3) {
                fail(ErrorCode::ResetTableHeaderInvalid, table_offset,
                     "unsupported ResetTable version", version);
            }

            const std::uint32_t block_count = read_u32(table_offset + 4);
            const std::uint32_t entry_size = read_u32(table_offset + 8);
            const std::uint32_t header_size = read_u32(table_offset + 0x0C);
            const std::uint64_t uncompressed_length = read_u64(table_offset + 0x10);
            const std::uint64_t compressed_length = read_u64(table_offset + 0x18);
            const std::uint64_t block_length = read_u64(table_offset + 0x20);

            if (entry_size != 8) {
                fail(ErrorCode::ResetTableHeaderInvalid, table_offset + 8,
                     "ResetTable offset entry size must be 8", entry_size);
            }
            if (header_size != 40) {
                fail(ErrorCode::ResetTableHeaderInvalid, table_offset + 0x0C,
                     "ResetTable header size must be 40", header_size);
            }
            if (block_count > options_.max_reset_blocks) {
                fail(ErrorCode::TooManyBlocks, table_offset + 4,
                     "ResetTable block count exceeds configured limit", block_count);
            }

            std::uint64_t array_bytes = static_cast<std::uint64_t>(block_count) * 8ULL;
            if (block_count != 0 &&
                block_count > std::numeric_limits<std::uint64_t>::max() / 8ULL) {
                fail(ErrorCode::ResetTableSizeMismatch, table_offset + 4,
                     "ResetTable offset array size overflows");
            }
            if (static_cast<std::uint64_t>(header_size) + array_bytes != declared_length) {
                fail(ErrorCode::ResetTableSizeMismatch, table_offset + 4,
                     "ResetTable declared length does not match header plus offset array",
                     declared_length);
            }
            if (block_length == 0) {
                fail(ErrorCode::ResetTableBlockSizeInvalid, table_offset + 0x20,
                     "ResetTable block length must be nonzero");
            }

            const std::uint64_t expected_block_count =
                uncompressed_length / block_length +
                (uncompressed_length % block_length != 0 ? 1ULL : 0ULL);
            if (static_cast<std::uint64_t>(block_count) != expected_block_count) {
                fail(ErrorCode::ResetTableCountMismatch, table_offset + 4,
                     "ResetTable entry count does not match uncompressed block count",
                     block_count);
            }

            ResetTableInfo info;
            info.entry_name = reset_entry.name;
            info.directory_entry_offset = reset_entry.encoding_offset;
            info.table_file_offset = table_offset;
            info.declared_length = declared_length;
            info.version = version;
            info.block_count = block_count;
            info.entry_size = entry_size;
            info.header_size = header_size;
            info.uncompressed_length = uncompressed_length;
            info.compressed_length = compressed_length;
            info.block_length = block_length;
            info.block_offsets.reserve(block_count);

            std::uint64_t previous_offset = 0;
            for (std::uint32_t index = 0; index < block_count; ++index) {
                const std::uint64_t offset_position =
                    table_offset + header_size + static_cast<std::uint64_t>(index) * 8ULL;
                const std::uint64_t offset = read_u64(offset_position);
                info.block_offsets.push_back(offset);

                if (index == 0 && offset != 0) {
                    fail(ErrorCode::ResetTableHeaderInvalid, offset_position,
                         "zeroth ResetTable offset must be zero", offset);
                }
                if (index > 0) {
                    if (offset <= previous_offset) {
                        fail(ErrorCode::ResetTableOffsetOverlap, offset_position,
                             "ResetTable block offsets are not strictly increasing; "
                             "compressed block intervals overlap or reverse",
                             offset);
                    }
                    if (offset > compressed_length) {
                        fail(ErrorCode::ResetTableOffsetOutOfBounds, offset_position,
                             "ResetTable block offset exceeds compressed stream length",
                             offset);
                    }
                }
                previous_offset = offset;
            }

            if (!info.block_offsets.empty() &&
                info.block_offsets.back() > compressed_length) {
                fail(ErrorCode::ResetTableOffsetOutOfBounds,
                     table_offset + header_size +
                         static_cast<std::uint64_t>(block_count - 1) * 8ULL,
                     "final ResetTable offset exceeds compressed stream length",
                     info.block_offsets.back());
            }

            const DirectoryEntry* content_entry = nullptr;
            for (const DirectoryEntry& candidate : report_.entries) {
                if (candidate.section == 0 &&
                    candidate.name == "::DataSpace/Storage/MSCompressed/Content") {
                    content_entry = &candidate;
                    break;
                }
            }
            if (content_entry == nullptr) {
                fail(ErrorCode::ResetTableContentMismatch, reset_entry.encoding_offset,
                     "ResetTable has no matching MSCompressed/Content directory entry");
            }
            if (content_entry->length != compressed_length) {
                fail(ErrorCode::ResetTableContentMismatch, content_entry->encoding_offset,
                     "MSCompressed/Content length does not match ResetTable compressed length",
                     content_entry->length);
            }

            info.content_stream_file_offset = content_base_ + content_entry->offset;
            info.content_stream_length = content_entry->length;
            report_.reset_tables.push_back(std::move(info));

            for (const DirectoryEntry& entry : report_.entries) {
                if (entry.section != compressed_section) {
                    continue;
                }
                if (entry.offset > uncompressed_length ||
                    entry.length > uncompressed_length - entry.offset) {
                    fail(ErrorCode::EntryRangeOutOfBounds, entry.encoding_offset,
                         "compressed-section entry exceeds ResetTable uncompressed length",
                         entry.offset + entry.length);
                }
            }
        }
    }
};

} // namespace

Report verify(std::span<const std::uint8_t> container, const Options& options) {
    Report report;
    try {
        Parser parser(container, options, report);
        parser.run();
        report.valid = report.issues.empty();
        return report;
    } catch (const ParseFailure& failure) {
        report.issues.push_back(failure.issue);
        report.valid = false;
        return report;
    } catch (const std::exception& exception) {
        report.issues.push_back(
            Issue{ErrorCode::InternalError, 0, 0, std::string("verifier exception: ") + exception.what()});
        report.valid = false;
        return report;
    } catch (...) {
        report.issues.push_back(Issue{ErrorCode::InternalError, 0, 0,
                                      "verifier failed with an unknown exception"});
        report.valid = false;
        return report;
    }
}

Report verify_file(const std::filesystem::path& path, const Options& options) {
    Report report;
    try {
        std::ifstream stream(path, std::ios::binary);
        if (!stream) {
            report.issues.push_back(Issue{ErrorCode::InternalError, 0, 0,
                                          "cannot open container file: " + path.string()});
            return report;
        }

        stream.seekg(0, std::ios::end);
        const std::streamoff stream_size = stream.tellg();
        if (stream_size < 0) {
            report.issues.push_back(Issue{ErrorCode::InternalError, 0, 0,
                                          "cannot determine container file size"});
            return report;
        }

        const std::uint64_t file_size = static_cast<std::uint64_t>(stream_size);
        if (file_size > options.max_input_bytes) {
            report.issues.push_back(Issue{ErrorCode::InputTooLarge, file_size, file_size,
                                          "container file exceeds configured size limit"});
            return report;
        }

        std::vector<std::uint8_t> buffer(static_cast<std::size_t>(file_size));
        stream.seekg(0, std::ios::beg);
        if (file_size != 0) {
            stream.read(reinterpret_cast<char*>(buffer.data()),
                        static_cast<std::streamsize>(file_size));
            if (!stream) {
                report.issues.push_back(Issue{ErrorCode::TruncatedInput, file_size, file_size,
                                              "failed to read the complete container file"});
                return report;
            }
        }

        return verify(std::span<const std::uint8_t>(buffer.data(), buffer.size()), options);
    } catch (const std::bad_alloc&) {
        report.issues.push_back(Issue{ErrorCode::InternalError, 0, 0,
                                      "out of memory while reading container"});
        return report;
    } catch (const std::exception& exception) {
        report.issues.push_back(Issue{ErrorCode::InternalError, 0, 0,
                                      std::string("file verification failed: ") + exception.what()});
        return report;
    }
}

} // namespace itss
