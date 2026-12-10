#ifndef EVTX_GUARD_EVTX_GUARD_HPP
#define EVTX_GUARD_EVTX_GUARD_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace evtx_guard {

inline constexpr std::uint32_t kFileHeaderSize = 4096U;
inline constexpr std::uint32_t kChunkSize = 65536U;
inline constexpr std::uint32_t kChunkHeaderSize = 512U;
inline constexpr std::uint32_t kRecordHeaderSize = 24U;
inline constexpr std::uint32_t kMinimumRecordSize = 28U;

inline constexpr std::uint32_t kFileCrcCoveredSize = 0x78U;
inline constexpr std::uint32_t kFileChecksumOffset = 0x7CU;

inline constexpr std::uint32_t kChunkFlagsOffset = 0x78U;
inline constexpr std::uint32_t kChunkChecksumOffset = 0x7CU;
inline constexpr std::uint32_t kChunkHeaderCrcFirstSize = 0x78U;
inline constexpr std::uint32_t kChunkHeaderCrcSecondOffset = 0x80U;
inline constexpr std::uint32_t kChunkHeaderCrcSecondSize = 0x180U;
inline constexpr std::uint32_t kChunkDataOffset = 0x200U;
inline constexpr std::uint32_t kChunkDataChecksumOffset = 52U;
inline constexpr std::uint32_t kChunkFreeSpaceOffsetField = 48U;
inline constexpr std::uint32_t kChunkLastRecordOffsetField = 44U;
inline constexpr std::uint32_t kChunkTemplateTableOffset = 0x180U;

inline constexpr std::uint32_t kChunkFlagNoCrc32 = 0x4U;

inline constexpr std::array<char, 8> kFileMagic = {
    'E', 'l', 'f', 'F', 'i', 'l', 'e', '\0'};
inline constexpr std::array<char, 8> kChunkMagic = {
    'E', 'l', 'f', 'C', 'h', 'n', 'k', '\0'};
inline constexpr std::array<std::uint8_t, 4> kRecordMagic = {
    0x2AU, 0x2AU, 0x00U, 0x00U};

enum class Severity : std::uint8_t { Info, Warning, Error };

enum class Code : std::uint32_t {
    Ok = 0,
    InputTooShort,
    InputTooLarge,
    IoError,
    FileMagicMismatch,
    FileHeaderCrcMismatch,
    ChunkMagicMismatch,
    ChunkHeaderTruncated,
    ChunkHeaderCrcMismatch,
    ChunkDataCrcMismatch,
    ChunkBoundsInvalid,
    RecordMagicMismatch,
    RecordLengthMismatch,
    RecordTruncated,
    RecordOutOfChunk,
    RecordTrailingBytes,
    ChunkCounterMismatch,
    BinxmlTruncated,
    BinxmlDepthExceeded,
    BinxmlCycleDetected,
    BinxmlOffsetOutOfRange,
    BinxmlTemplateLimit,
    BinxmlMalformed,
    IssueLimitReached
};

inline const char* code_name(Code code) noexcept {
    switch (code) {
    case Code::Ok: return "OK";
    case Code::InputTooShort: return "INPUT_TOO_SHORT";
    case Code::InputTooLarge: return "INPUT_TOO_LARGE";
    case Code::IoError: return "IO_ERROR";
    case Code::FileMagicMismatch: return "FILE_MAGIC_MISMATCH";
    case Code::FileHeaderCrcMismatch: return "FILE_HEADER_CRC_MISMATCH";
    case Code::ChunkMagicMismatch: return "CHUNK_MAGIC_MISMATCH";
    case Code::ChunkHeaderTruncated: return "CHUNK_HEADER_TRUNCATED";
    case Code::ChunkHeaderCrcMismatch: return "CHUNK_HEADER_CRC_MISMATCH";
    case Code::ChunkDataCrcMismatch: return "CHUNK_DATA_CRC_MISMATCH";
    case Code::ChunkBoundsInvalid: return "CHUNK_BOUNDS_INVALID";
    case Code::RecordMagicMismatch: return "RECORD_MAGIC_MISMATCH";
    case Code::RecordLengthMismatch: return "RECORD_LENGTH_MISMATCH";
    case Code::RecordTruncated: return "RECORD_TRUNCATED";
    case Code::RecordOutOfChunk: return "RECORD_OUT_OF_CHUNK";
    case Code::RecordTrailingBytes: return "RECORD_TRAILING_BYTES";
    case Code::ChunkCounterMismatch: return "CHUNK_COUNTER_MISMATCH";
    case Code::BinxmlTruncated: return "BINXML_TRUNCATED";
    case Code::BinxmlDepthExceeded: return "BINXML_DEPTH_EXCEEDED";
    case Code::BinxmlCycleDetected: return "BINXML_CYCLE_DETECTED";
    case Code::BinxmlOffsetOutOfRange: return "BINXML_OFFSET_OUT_OF_RANGE";
    case Code::BinxmlTemplateLimit: return "BINXML_TEMPLATE_LIMIT";
    case Code::BinxmlMalformed: return "BINXML_MALFORMED";
    case Code::IssueLimitReached: return "ISSUE_LIMIT_REACHED";
    }
    return "UNKNOWN";
}

struct Issue {
    Code code = Code::Ok;
    Severity severity = Severity::Error;
    std::uint64_t file_offset = 0;
    std::uint64_t chunk_index = 0;
    std::uint64_t record_index = 0;
    std::string message;
};

struct FileHeaderReport {
    bool magic_valid = false;
    std::uint64_t first_chunk_number = 0;
    std::uint64_t last_chunk_number = 0;
    std::uint64_t next_record_identifier = 0;
    std::uint16_t header_block_size = 0;
    std::uint16_t declared_chunk_count = 0;
    std::uint32_t flags = 0;
    std::uint32_t stored_crc = 0;
    std::uint32_t computed_crc = 0;
    bool crc_checked = false;
    bool crc_valid = false;
};

struct ChunkReport {
    std::uint64_t index = 0;
    std::uint64_t file_offset = 0;
    bool magic_valid = false;
    std::uint32_t flags = 0;
    std::uint32_t stored_header_crc = 0;
    std::uint32_t computed_header_crc = 0;
    bool header_crc_checked = false;
    bool header_crc_valid = false;
    std::uint32_t stored_data_crc = 0;
    std::uint32_t computed_data_crc = 0;
    bool data_crc_checked = false;
    bool data_crc_valid = false;
    bool data_crc_skipped = false;
    std::uint32_t free_space_offset = 0;
    std::uint32_t last_record_offset = 0;
    std::uint64_t first_record_number = 0;
    std::uint64_t last_record_number = 0;
    std::uint64_t first_record_identifier = 0;
    std::uint64_t last_record_identifier = 0;
    std::uint32_t record_count = 0;
    bool lengths_consistent = true;
};

struct RecordReport {
    std::uint64_t chunk_index = 0;
    std::uint32_t offset_in_chunk = 0;
    std::uint64_t file_offset = 0;
    std::uint32_t head_size = 0;
    std::uint32_t tail_size = 0;
    bool length_match = false;
    std::uint64_t record_identifier = 0;
};

struct Options {
    bool verify_file_crc = true;
    bool verify_chunk_header_crc = true;
    bool verify_chunk_data_crc = true;
    bool verify_record_lengths = true;
    bool verify_binxml_templates = true;
    bool cross_check_counters = true;
    bool retain_chunks = false;
    std::uint32_t max_binxml_depth = 64;
    std::uint32_t max_template_nodes = 256;
    std::uint32_t max_binxml_references = 4096;
    std::uint32_t max_template_scan_bytes = 8192;
    std::uint32_t max_issues = 128;
    std::uint64_t max_input_bytes = (1ULL << 40);
};

class VerificationListener {
public:
    virtual ~VerificationListener() = default;
    virtual void on_issue(const Issue&) {}
    virtual void on_chunk(const ChunkReport&) {}
    virtual void on_record(const RecordReport&) {}
};

struct VerificationReport {
    bool ok = false;
    std::uint64_t input_bytes = 0;
    std::uint64_t file_headers = 0;
    std::uint64_t chunk_count = 0;
    std::uint64_t records = 0;
    std::uint64_t binxml_fragments = 0;
    std::uint64_t template_references = 0;
    std::uint64_t template_nodes_visited = 0;
    std::uint32_t errors = 0;
    std::uint32_t warnings = 0;
    bool issues_truncated = false;
    FileHeaderReport file_header;
    std::vector<Issue> issues;
    std::vector<ChunkReport> chunks;
};

inline std::uint16_t load_le16(const std::byte* pointer) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(static_cast<unsigned char>(pointer[0])) |
        (static_cast<std::uint16_t>(static_cast<unsigned char>(pointer[1])) << 8));
}

inline std::uint32_t load_le32(const std::byte* pointer) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(pointer);
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

inline std::uint64_t load_le64(const std::byte* pointer) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(pointer);
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    }
    return value;
}

inline std::string hex32(std::uint32_t value) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%08x", value);
    return std::string(buffer);
}

inline bool has_magic(std::span<const std::byte> data,
                      std::string_view magic) noexcept {
    return data.size() >= magic.size() &&
           std::memcmp(data.data(), magic.data(), magic.size()) == 0;
}

class Crc32 {
public:
    Crc32() noexcept = default;

    void update(const std::byte* data, std::size_t size) noexcept {
        const Tables& tables = this->tables();
        const auto* pointer = reinterpret_cast<const unsigned char*>(data);
        std::uint32_t crc = state_;
        std::size_t remaining = size;

        while (remaining >= 4) {
            const std::uint32_t word = load_le32(data + (size - remaining));
            crc ^= word;
            crc = tables.t3[crc & 0xFFU] ^
                  tables.t2[(crc >> 8) & 0xFFU] ^
                  tables.t1[(crc >> 16) & 0xFFU] ^
                  tables.t0[(crc >> 24) & 0xFFU];
            pointer += 4;
            remaining -= 4;
        }

        while (remaining > 0) {
            crc = (crc >> 8) ^
                  tables.t0[(crc ^ static_cast<std::uint32_t>(*pointer)) & 0xFFU];
            ++pointer;
            --remaining;
        }
        state_ = crc;
    }

    void update(std::span<const std::byte> data) noexcept {
        update(data.data(), data.size());
    }

    std::uint32_t finish() const noexcept {
        return state_ ^ 0xFFFFFFFFU;
    }

    static std::uint32_t compute(std::span<const std::byte> data) noexcept {
        Crc32 crc;
        crc.update(data);
        return crc.finish();
    }

private:
    struct Tables {
        std::array<std::uint32_t, 256> t0{};
        std::array<std::uint32_t, 256> t1{};
        std::array<std::uint32_t, 256> t2{};
        std::array<std::uint32_t, 256> t3{};

        Tables() noexcept {
            for (std::uint32_t i = 0; i < 256; ++i) {
                std::uint32_t value = i;
                for (int bit = 0; bit < 8; ++bit) {
                    value = (value & 1U) != 0
                                ? (value >> 1) ^ 0xEDB88320U
                                : value >> 1;
                }
                t0[i] = value;
            }
            for (std::uint32_t i = 0; i < 256; ++i) {
                t1[i] = (t0[i] >> 8) ^ t0[t0[i] & 0xFFU];
                t2[i] = (t1[i] >> 8) ^ t0[t1[i] & 0xFFU];
                t3[i] = (t2[i] >> 8) ^ t0[t2[i] & 0xFFU];
            }
        }
    };

    static const Tables& tables() noexcept {
        static const Tables instance;
        return instance;
    }

    std::uint32_t state_ = 0xFFFFFFFFU;
};

class IssueWriter {
public:
    IssueWriter(VerificationReport& report, const Options& options,
                VerificationListener* listener) noexcept
        : report_(report), options_(options), listener_(listener) {}

    VerificationReport& report() noexcept { return report_; }

    void add(Code code, Severity severity, std::uint64_t file_offset,
             std::uint64_t chunk_index, std::uint64_t record_index,
             std::string message) {
        Issue issue{code, severity, file_offset, chunk_index, record_index,
                    std::move(message)};
        if (options_.max_issues != 0 &&
            report_.issues.size() < options_.max_issues) {
            report_.issues.push_back(issue);
        } else {
            report_.issues_truncated = true;
        }
        if (listener_ != nullptr) {
            listener_->on_issue(issue);
        }
        if (severity == Severity::Error) {
            ++report_.errors;
        } else {
            ++report_.warnings;
        }
    }

private:
    VerificationReport& report_;
    const Options& options_;
    VerificationListener* listener_;
};

inline FileHeaderReport verify_file_header(
    std::span<const std::byte> header, const Options& options,
    IssueWriter& writer) {
    FileHeaderReport result;
    if (header.size() < kFileHeaderSize) {
        writer.add(Code::InputTooShort, Severity::Error, 0, 0, 0,
                   "File header is shorter than 4096 bytes");
        return result;
    }

    result.magic_valid = has_magic(header.first(8),
                                   std::string_view(kFileMagic.data(),
                                                   kFileMagic.size()));
    if (!result.magic_valid) {
        writer.add(Code::FileMagicMismatch, Severity::Error, 0, 0, 0,
                   "Expected ElfFile\\0 signature");
    }

    result.first_chunk_number = load_le64(header.data() + 8);
    result.last_chunk_number = load_le64(header.data() + 16);
    result.next_record_identifier = load_le64(header.data() + 24);
    result.header_block_size = load_le16(header.data() + 40);
    result.declared_chunk_count = load_le16(header.data() + 42);
    result.flags = load_le32(header.data() + kChunkFlagsOffset);
    result.stored_crc = load_le32(header.data() + kFileChecksumOffset);
    result.computed_crc = Crc32::compute(header.first(kFileCrcCoveredSize));
    result.crc_checked = options.verify_file_crc;
    result.crc_valid = result.stored_crc == result.computed_crc;

    if (options.verify_file_crc && !result.crc_valid) {
        writer.add(Code::FileHeaderCrcMismatch, Severity::Error,
                   kFileChecksumOffset, 0, 0,
                   "File header CRC32 mismatch: stored=0x" +
                       hex32(result.stored_crc) +
                       " computed=0x" + hex32(result.computed_crc));
    }
    return result;
}

class BinXmlChunkGuard {
public:
    BinXmlChunkGuard(std::span<const std::byte> chunk, const Options& options,
                     IssueWriter& writer, std::uint64_t chunk_index,
                     std::uint64_t chunk_file_offset)
        : chunk_(chunk),
          options_(options),
          writer_(writer),
          chunk_index_(chunk_index),
          chunk_file_offset_(chunk_file_offset),
          state_(chunk.size(), 0) {}

    void verify_fragment(std::span<const std::byte> fragment,
                         std::uint32_t fragment_chunk_offset,
                         std::uint64_t record_index) {
        if (!options_.verify_binxml_templates) {
            return;
        }
        ++writer_.report().binxml_fragments;
        roots_.clear();
        collect_template_references(fragment, fragment_chunk_offset,
                                   record_index, roots_);
        for (std::uint32_t target : roots_) {
            stack_.push_back(Task{false, target, 1});
        }
        run(record_index);
    }

    void verify_template_table() {
        if (!options_.verify_binxml_templates) {
            return;
        }
        for (std::uint32_t index = 0; index < 32; ++index) {
            const std::uint32_t field_offset =
                kChunkTemplateTableOffset + index * 4U;
            std::uint32_t target = 0;
            if (!read_u32(field_offset, target)) {
                continue;
            }
            if (target == 0) {
                continue;
            }
            if (target < kChunkDataOffset ||
                static_cast<std::uint64_t>(target) + 9 > chunk_.size()) {
                report_at(Code::BinxmlOffsetOutOfRange, field_offset, 0,
                          "Chunk template table entry 0x" + hex32(target) +
                              " is outside the chunk template area");
                continue;
            }
            stack_.push_back(Task{false, target, 1});
        }
        run(0);
    }

private:
    struct Task {
        bool exit_task;
        std::uint32_t node;
        std::uint32_t depth;
    };

    void report_at(Code code, std::uint32_t chunk_offset,
                   std::uint64_t record_index, std::string message) {
        writer_.add(code, Severity::Error,
                    chunk_file_offset_ + chunk_offset, chunk_index_,
                    record_index, std::move(message));
    }

    bool read_u32(std::uint32_t offset, std::uint32_t& value) const {
        if (static_cast<std::uint64_t>(offset) + 4 > chunk_.size()) {
            return false;
        }
        value = load_le32(chunk_.data() + offset);
        return true;
    }

    void collect_template_references(
            std::span<const std::byte> stream, std::uint32_t base_offset,
            std::uint64_t record_index, std::vector<std::uint32_t>& targets) {
        for (std::size_t index = 0; index + 10 <= stream.size(); ++index) {
            if (static_cast<unsigned char>(stream[index]) != 0x0CU) {
                continue;
            }

            const std::uint32_t target =
                load_le32(stream.data() + index + 6);
            const std::uint32_t field_offset =
                base_offset + static_cast<std::uint32_t>(index) + 6;
            ++writer_.report().template_references;
            ++markers_seen_;

            if (markers_seen_ > options_.max_binxml_references) {
                report_at(Code::BinxmlTemplateLimit, field_offset,
                          record_index,
                          "BinXML template reference count exceeds limit");
                return;
            }
            if (target < kChunkDataOffset ||
                static_cast<std::uint64_t>(target) + 9 > chunk_.size()) {
                report_at(Code::BinxmlOffsetOutOfRange, field_offset,
                          record_index,
                          "Template offset 0x" + hex32(target) +
                              " is outside the chunk template area");
                continue;
            }
            targets.push_back(target);
        }
    }

    bool template_body(std::uint32_t target,
                       std::span<const std::byte>& body,
                       std::uint32_t& body_base) {
        const std::uint32_t fallback_length =
            std::min(options_.max_template_scan_bytes,
                     static_cast<std::uint32_t>(chunk_.size() - target));
        body = chunk_.subspan(target, fallback_length);
        body_base = target;

        std::uint32_t data_offset = 0;
        if (!read_u32(target + 5, data_offset)) {
            return true;
        }
        if (data_offset < kChunkDataOffset ||
            static_cast<std::uint64_t>(data_offset) + 24 > chunk_.size()) {
            return true;
        }

        std::uint32_t data_size = 0;
        if (!read_u32(data_offset + 16, data_size)) {
            return true;
        }
        if (data_size > kChunkSize ||
            static_cast<std::uint64_t>(data_offset) + 24 + data_size >
                chunk_.size()) {
            return true;
        }

        body = chunk_.subspan(data_offset + 24, data_size);
        body_base = data_offset + 24;
        return true;
    }

    void run(std::uint64_t record_index) {
        while (!stack_.empty()) {
            const Task task = stack_.back();
            stack_.pop_back();

            if (task.exit_task) {
                state_[task.node] = 2;
                continue;
            }
            if (state_[task.node] == 2) {
                continue;
            }
            if (state_[task.node] == 1) {
                report_at(Code::BinxmlCycleDetected, task.node,
                          record_index,
                          "BinXML template offset graph contains a cycle at 0x" +
                              hex32(task.node));
                continue;
            }
            if (task.depth > options_.max_binxml_depth) {
                report_at(Code::BinxmlDepthExceeded, task.node,
                          record_index,
                          "BinXML template nesting depth exceeds " +
                              std::to_string(options_.max_binxml_depth));
                continue;
            }
            if (nodes_visited_ >= options_.max_template_nodes) {
                report_at(Code::BinxmlTemplateLimit, task.node,
                          record_index,
                          "BinXML distinct template node limit exceeded");
                continue;
            }

            state_[task.node] = 1;
            ++nodes_visited_;
            ++writer_.report().template_nodes_visited;

            std::span<const std::byte> body;
            std::uint32_t body_base = 0;
            if (!template_body(task.node, body, body_base)) {
                state_[task.node] = 2;
                continue;
            }

            children_.clear();
            collect_template_references(body, body_base, record_index,
                                        children_);

            stack_.push_back(Task{true, task.node, task.depth});
            for (auto iterator = children_.rbegin();
                 iterator != children_.rend(); ++iterator) {
                stack_.push_back(Task{false, *iterator, task.depth + 1});
            }
        }
    }

    std::span<const std::byte> chunk_;
    const Options& options_;
    IssueWriter& writer_;
    std::uint64_t chunk_index_;
    std::uint64_t chunk_file_offset_;
    std::vector<std::uint8_t> state_;
    std::vector<Task> stack_;
    std::vector<std::uint32_t> roots_;
    std::vector<std::uint32_t> children_;
    std::uint32_t nodes_visited_ = 0;
    std::uint32_t markers_seen_ = 0;
};

inline ChunkReport verify_chunk(std::span<const std::byte> chunk,
                                std::uint64_t chunk_index,
                                std::uint64_t file_offset,
                                const Options& options, IssueWriter& writer,
                                VerificationListener* listener = nullptr) {
    ChunkReport report;
    report.index = chunk_index;
    report.file_offset = file_offset;

    if (chunk.size() < kChunkHeaderSize) {
        writer.add(Code::ChunkHeaderTruncated, Severity::Error, file_offset,
                   chunk_index, 0,
                   "Chunk header is shorter than 512 bytes");
        if (listener != nullptr) {
            listener->on_chunk(report);
        }
        return report;
    }

    report.magic_valid =
        has_magic(chunk.first(8),
                   std::string_view(kChunkMagic.data(), kChunkMagic.size()));
    if (!report.magic_valid) {
        writer.add(Code::ChunkMagicMismatch, Severity::Error, file_offset,
                   chunk_index, 0, "Expected ElfChnk\\0 signature");
    }

    report.flags = load_le32(chunk.data() + kChunkFlagsOffset);
    report.stored_header_crc =
        load_le32(chunk.data() + kChunkChecksumOffset);
    Crc32 header_crc;
    header_crc.update(chunk.data(), kChunkHeaderCrcFirstSize);
    header_crc.update(chunk.data() + kChunkHeaderCrcSecondOffset,
                      kChunkHeaderCrcSecondSize);
    report.computed_header_crc = header_crc.finish();
    report.header_crc_checked = options.verify_chunk_header_crc;
    report.header_crc_valid =
        report.stored_header_crc == report.computed_header_crc;

    if (options.verify_chunk_header_crc && !report.header_crc_valid) {
        writer.add(Code::ChunkHeaderCrcMismatch, Severity::Error,
                   file_offset + kChunkChecksumOffset, chunk_index, 0,
                   "Chunk header CRC32 mismatch: stored=0x" +
                       hex32(report.stored_header_crc) +
                       " computed=0x" +
                       hex32(report.computed_header_crc));
    }

    report.stored_data_crc =
        load_le32(chunk.data() + kChunkDataChecksumOffset);
    report.free_space_offset =
        load_le32(chunk.data() + kChunkFreeSpaceOffsetField);
    report.last_record_offset =
        load_le32(chunk.data() + kChunkLastRecordOffsetField);
    report.first_record_number = load_le64(chunk.data() + 8);
    report.last_record_number = load_le64(chunk.data() + 16);
    report.first_record_identifier = load_le64(chunk.data() + 24);
    report.last_record_identifier = load_le64(chunk.data() + 32);

    const bool bounds_valid =
        report.free_space_offset >= kChunkDataOffset &&
        static_cast<std::uint64_t>(report.free_space_offset) <= chunk.size();
    if (!bounds_valid) {
        writer.add(Code::ChunkBoundsInvalid, Severity::Error,
                   file_offset + kChunkFreeSpaceOffsetField, chunk_index, 0,
                   "free_space_offset 0x" +
                       hex32(report.free_space_offset) +
                       " is outside [0x200, chunk end]");
    }

    report.data_crc_skipped = (report.flags & kChunkFlagNoCrc32) != 0;
    report.data_crc_checked = options.verify_chunk_data_crc && bounds_valid;
    if (options.verify_chunk_data_crc && bounds_valid) {
        if (report.data_crc_skipped) {
            report.data_crc_valid = true;
        } else {
            const auto data_range = chunk.subspan(
                kChunkDataOffset,
                report.free_space_offset - kChunkDataOffset);
            report.computed_data_crc = Crc32::compute(data_range);
            report.data_crc_valid =
                report.stored_data_crc == report.computed_data_crc;
            if (!report.data_crc_valid) {
                writer.add(Code::ChunkDataCrcMismatch, Severity::Error,
                           file_offset + kChunkDataChecksumOffset,
                           chunk_index, 0,
                           "Event records CRC32 mismatch: stored=0x" +
                               hex32(report.stored_data_crc) +
                               " computed=0x" +
                               hex32(report.computed_data_crc));
            }
        }
    }

    BinXmlChunkGuard binxml(chunk, options, writer, chunk_index, file_offset);
    for (std::uint32_t index = 0; index < 64; ++index) {
        const std::uint32_t field_offset = kChunkHeaderCrcSecondOffset + index * 4U;
        const std::uint32_t table_offset = load_le32(chunk.data() + field_offset);
        if (table_offset != 0 &&
            (table_offset < kChunkDataOffset ||
             static_cast<std::uint64_t>(table_offset) + 4 > chunk.size())) {
            writer.add(Code::ChunkBoundsInvalid, Severity::Error,
                       file_offset + field_offset, chunk_index, 0,
                       "Chunk string offset table entry 0x" +
                           hex32(table_offset) +
                           " crosses the chunk boundary");
        }
    }
    binxml.verify_template_table();
    const std::uint32_t walk_end =
        bounds_valid ? report.free_space_offset : kChunkDataOffset;
    std::uint32_t cursor = kChunkDataOffset;
    std::uint32_t last_record_start = 0;
    bool last_offset_reached = false;

    while (cursor + 8 <= walk_end) {
        if (!has_magic(chunk.subspan(cursor, 4),
                       std::string_view(reinterpret_cast<const char*>(
                                             kRecordMagic.data()),
                                         kRecordMagic.size()))) {
            bool all_zero = true;
            for (std::uint32_t offset = cursor; offset < walk_end; ++offset) {
                if (static_cast<unsigned char>(chunk[offset]) != 0) {
                    all_zero = false;
                    break;
                }
            }
            if (!all_zero) {
                writer.add(Code::RecordMagicMismatch, Severity::Error,
                           file_offset + cursor, chunk_index,
                           report.record_count,
                           "Record does not start with 2A 2A 00 00");
            }
            break;
        }

        const std::uint32_t head_size = load_le32(chunk.data() + cursor + 4);
        if (head_size < kMinimumRecordSize ||
            static_cast<std::uint64_t>(cursor) + head_size > walk_end) {
            writer.add(Code::RecordOutOfChunk, Severity::Error,
                       file_offset + cursor + 4, chunk_index,
                       report.record_count,
                       "Record length " + std::to_string(head_size) +
                           " is smaller than minimum or crosses data area");
            report.lengths_consistent = false;
            break;
        }

        const std::uint32_t tail_offset = cursor + head_size - 4;
        const std::uint32_t tail_size = load_le32(chunk.data() + tail_offset);
        const bool length_match = head_size == tail_size;
        const std::uint64_t record_identifier =
            load_le64(chunk.data() + cursor + 8);

        RecordReport record_report;
        record_report.chunk_index = chunk_index;
        record_report.offset_in_chunk = cursor;
        record_report.file_offset = file_offset + cursor;
        record_report.head_size = head_size;
        record_report.tail_size = tail_size;
        record_report.length_match = length_match;
        record_report.record_identifier = record_identifier;

        if (options.verify_record_lengths && !length_match) {
            report.lengths_consistent = false;
            writer.add(Code::RecordLengthMismatch, Severity::Error,
                       file_offset + tail_offset, chunk_index,
                       report.record_count,
                       "Record length declarations disagree: head=" +
                           std::to_string(head_size) +
                           " tail=" + std::to_string(tail_size));
        }

        const std::uint32_t payload_offset = cursor + kRecordHeaderSize;
        const std::uint32_t payload_size =
            head_size - kRecordHeaderSize - 4;
        binxml.verify_fragment(chunk.subspan(payload_offset, payload_size),
                               payload_offset, report.record_count);

        if (listener != nullptr) {
            listener->on_record(record_report);
        }

        if (!length_match) {
            break;
        }

        if (report.record_count == 0) {
            report.first_record_identifier = record_identifier;
        }
        report.last_record_identifier = record_identifier;
        ++report.record_count;
        last_record_start = cursor;
        cursor += head_size;

        if (report.last_record_offset != 0 &&
            last_record_start == report.last_record_offset) {
            last_offset_reached = true;
            break;
        }
    }

    if (cursor < walk_end && walk_end - cursor < 8) {
        for (std::uint32_t offset = cursor; offset < walk_end; ++offset) {
            if (static_cast<unsigned char>(chunk[offset]) != 0) {
                writer.add(Code::RecordTrailingBytes, Severity::Warning,
                           file_offset + cursor, chunk_index,
                           report.record_count,
                           "Fewer than eight trailing bytes remain after records");
                break;
            }
        }
    }

    if (options.cross_check_counters && report.record_count > 0) {
        if (report.last_record_number >= report.first_record_number) {
            const std::uint64_t expected_count =
                report.last_record_number - report.first_record_number + 1;
            if (expected_count != report.record_count) {
                writer.add(Code::ChunkCounterMismatch, Severity::Warning,
                           file_offset + 8, chunk_index, report.record_count,
                           "Declared record number range implies " +
                               std::to_string(expected_count) +
                               " records but framing found " +
                               std::to_string(report.record_count));
            }
        }
        if (report.last_record_offset != 0 && !last_offset_reached &&
            last_record_start != report.last_record_offset) {
            writer.add(Code::ChunkCounterMismatch, Severity::Warning,
                       file_offset + kChunkLastRecordOffsetField, chunk_index,
                       report.record_count,
                       "LastRecordOffset does not match the final framed record");
        }
    }

    if (listener != nullptr) {
        listener->on_chunk(report);
    }
    return report;
}

inline void finalize_report(VerificationReport& report) {
    report.ok = report.errors == 0 && !report.issues_truncated;
}

inline VerificationReport verify_buffer(std::span<const std::byte> input,
                                       const Options& options = {},
                                       VerificationListener* listener = nullptr) {
    VerificationReport report;
    report.input_bytes = input.size();
    IssueWriter writer(report, options, listener);

    if (input.size() > options.max_input_bytes) {
        writer.add(Code::InputTooLarge, Severity::Error, 0, 0, 0,
                   "Input exceeds configured maximum size");
        finalize_report(report);
        return report;
    }
    if (input.size() < kFileHeaderSize) {
        writer.add(Code::InputTooShort, Severity::Error, 0, 0, 0,
                   "EVTX input must contain a 4096-byte file header");
        finalize_report(report);
        return report;
    }

    report.file_header =
        verify_file_header(input.first(kFileHeaderSize), options, writer);
    report.file_headers = 1;

    std::uint64_t chunk_index = 0;
    std::size_t offset = kFileHeaderSize;
    while (offset + kChunkSize <= input.size()) {
        auto chunk = input.subspan(offset, kChunkSize);
        ChunkReport chunk_report = verify_chunk(
            chunk, chunk_index, static_cast<std::uint64_t>(offset), options,
            writer, listener);
        if (options.retain_chunks) {
            report.chunks.push_back(chunk_report);
        }
        report.records += chunk_report.record_count;
        ++report.chunk_count;
        ++chunk_index;
        offset += kChunkSize;
    }

    if (offset < input.size()) {
        writer.add(Code::ChunkHeaderTruncated, Severity::Error,
                   static_cast<std::uint64_t>(offset), chunk_index, 0,
                   "Trailing partial ElfChnk chunk or unexpected bytes");
    }

    finalize_report(report);
    return report;
}

inline VerificationReport verify_file(const std::filesystem::path& path,
                                     const Options& options = {},
                                     VerificationListener* listener = nullptr) {
    VerificationReport report;
    IssueWriter writer(report, options, listener);

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        writer.add(Code::IoError, Severity::Error, 0, 0, 0,
                   "Cannot open EVTX file: " + path.string());
        finalize_report(report);
        return report;
    }

    std::error_code size_error;
    const std::uintmax_t file_size = std::filesystem::file_size(path, size_error);
    if (!size_error) {
        report.input_bytes = static_cast<std::uint64_t>(file_size);
    }

    std::array<std::byte, kFileHeaderSize> header{};
    input.read(reinterpret_cast<char*>(header.data()),
               static_cast<std::streamsize>(header.size()));
    if (input.gcount() != static_cast<std::streamsize>(kFileHeaderSize)) {
        writer.add(Code::InputTooShort, Severity::Error, 0, 0, 0,
                   "Could not read the 4096-byte EVTX file header");
        finalize_report(report);
        return report;
    }

    report.file_header = verify_file_header(
        std::span<const std::byte>(header), options, writer);
    report.file_headers = 1;

    std::array<std::byte, kChunkSize> chunk{};
    std::uint64_t chunk_index = 0;
    std::uint64_t file_offset = kFileHeaderSize;
    while (true) {
        input.read(reinterpret_cast<char*>(chunk.data()),
                   static_cast<std::streamsize>(chunk.size()));
        const std::streamsize read_count = input.gcount();
        if (read_count == 0) {
            break;
        }
        if (read_count != static_cast<std::streamsize>(kChunkSize)) {
            writer.add(Code::ChunkHeaderTruncated, Severity::Error,
                       file_offset, chunk_index, 0,
                       "Could not read a complete 65536-byte ElfChnk chunk");
            break;
        }

        ChunkReport chunk_report = verify_chunk(
            std::span<const std::byte>(chunk), chunk_index, file_offset,
            options, writer, listener);
        if (options.retain_chunks) {
            report.chunks.push_back(chunk_report);
        }
        report.records += chunk_report.record_count;
        ++report.chunk_count;
        ++chunk_index;
        file_offset += kChunkSize;
        if (!input) {
            break;
        }
    }

    if (input.bad()) {
        writer.add(Code::IoError, Severity::Error, file_offset, chunk_index,
                   0, "I/O error while reading EVTX file");
    }

    finalize_report(report);
    return report;
}

} // namespace evtx_guard

#endif
