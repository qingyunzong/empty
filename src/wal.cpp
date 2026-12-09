#include "ps/wal.hpp"

#include "ps/crc32.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <sstream>

namespace ps {

namespace {

constexpr std::array<char, 4> kFrameMagic = {'P', 'S', 'W', 'L'};
constexpr std::array<char, 8> kSegmentMagic = {'P', 'S', 'W', 'A', 'L', 'S', 'E', 'G'};
constexpr std::uint16_t kFrameVersion = 1;
constexpr std::uint16_t kSegmentVersion = 1;
constexpr std::size_t kFrameHeaderSize = 32;
constexpr std::size_t kSegmentHeaderSize = 32;

void write_u16_le(std::uint8_t* output, std::uint16_t value) {
    output[0] = static_cast<std::uint8_t>(value & 0xFFU);
    output[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
}

void write_u32_le(std::uint8_t* output, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        output[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFU);
    }
}

void write_u64_le(std::uint8_t* output, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        output[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFU);
    }
}

std::uint16_t read_u16_le(const std::uint8_t* input) {
    return static_cast<std::uint16_t>(input[0]) |
           (static_cast<std::uint16_t>(input[1]) << 8);
}

std::uint32_t read_u32_le(const std::uint8_t* input) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(input[i]) << (8 * i);
    }
    return value;
}

std::uint64_t read_u64_le(const std::uint8_t* input) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(input[i]) << (8 * i);
    }
    return value;
}

std::vector<std::uint8_t> encode_frame(
    WalOperation operation, Seq sequence, Key key, std::string_view value) {
    std::vector<std::uint8_t> frame;
    frame.reserve(kFrameHeaderSize + value.size() + sizeof(std::uint32_t));

    std::uint8_t header[kFrameHeaderSize]{};
    std::copy(kFrameMagic.begin(), kFrameMagic.end(), header);
    write_u16_le(header + 4, kFrameVersion);
    write_u16_le(header + 6, static_cast<std::uint16_t>(operation));
    write_u64_le(header + 8, sequence);
    write_u64_le(header + 16, key);
    write_u32_le(header + 24, static_cast<std::uint32_t>(value.size()));
    write_u32_le(header + 28, Crc32::checksum(std::span<const std::uint8_t>(header, 28)));

    frame.insert(frame.end(), header, header + kFrameHeaderSize);
    frame.insert(frame.end(), reinterpret_cast<const std::uint8_t*>(value.data()),
                 reinterpret_cast<const std::uint8_t*>(value.data()) + value.size());

    const std::uint32_t payload_crc = Crc32::checksum(
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(value.data()),
                                      value.size()));
    std::uint8_t crc_bytes[4];
    write_u32_le(crc_bytes, payload_crc);
    frame.insert(frame.end(), crc_bytes, crc_bytes + sizeof(crc_bytes));
    return frame;
}

void merge_summary(WalScanSummary& destination, const WalScanSummary& source) {
    destination.records += source.records;
    destination.bytes_scanned += source.bytes_scanned;
    destination.last_sequence = std::max(destination.last_sequence, source.last_sequence);
    destination.incomplete_bytes += source.incomplete_bytes;
    destination.incomplete_tail = destination.incomplete_tail || source.incomplete_tail;
}

} // namespace

std::string wal_segment_filename(std::uint64_t segment_id) {
    std::string digits = std::to_string(segment_id);
    std::string name = "wal-";
    if (digits.size() < 20) {
        name.append(20 - digits.size(), '0');
    }
    name += digits;
    name += ".log";
    return name;
}

std::optional<std::uint64_t> parse_wal_segment_filename(const std::string& filename) {
    constexpr std::string_view prefix = "wal-";
    constexpr std::string_view suffix = ".log";
    if (filename.size() < prefix.size() + suffix.size() + 1) {
        return std::nullopt;
    }
    if (filename.compare(0, prefix.size(), prefix) != 0) {
        return std::nullopt;
    }
    if (filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return std::nullopt;
    }
    const std::string digits = filename.substr(prefix.size(), filename.size() - prefix.size() - suffix.size());
    if (digits.empty() || !std::all_of(digits.begin(), digits.end(),
                                       [](unsigned char character) { return character >= '0' && character <= '9'; })) {
        return std::nullopt;
    }
    try {
        return std::stoull(digits);
    } catch (...) {
        return std::nullopt;
    }
}

WalLog::WalLog(std::filesystem::path directory, Config config)
    : directory_(std::move(directory)), config_(std::move(config)) {
    ensure_directory(directory_);

    const std::vector<WalSegmentInfo> segments = list_segments();
    if (segments.empty()) {
        active_segment_id_ = 1;
        create_segment_file(active_segment_id_);
    } else {
        active_segment_id_ = segments.back().id;
        active_file_ = File::open_append_create(directory_ / wal_segment_filename(active_segment_id_));
    }
}

WalLog::~WalLog() {
    close();
}

void WalLog::create_segment_file(std::uint64_t id) {
    const std::filesystem::path final_path = directory_ / wal_segment_filename(id);
    const std::filesystem::path temporary_path = directory_ / ("wal-" + std::to_string(id) + ".tmp");

    std::uint8_t header[kSegmentHeaderSize]{};
    std::copy(kSegmentMagic.begin(), kSegmentMagic.end(), header);
    write_u16_le(header + 8, kSegmentVersion);
    write_u16_le(header + 10, static_cast<std::uint16_t>(kSegmentHeaderSize));
    write_u32_le(header + 12, 0);
    write_u64_le(header + 16, id);
    write_u64_le(header + 24, 0);

    {
        File temporary = File::open_write_create(temporary_path);
        temporary.write_all(std::span<const std::uint8_t>(header, kSegmentHeaderSize));
        if (config_.artifact_fsync) {
            temporary.fsync();
        }
        temporary.close();
    }
    rename_atomic(temporary_path, final_path);
    fsync_directory(directory_);
    active_file_ = File::open_append_create(final_path);
}

Seq WalLog::append(WalOperation operation, Key key, std::string_view value) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    const Seq sequence = next_sequence_++;
    std::vector<std::uint8_t> frame = encode_frame(operation, sequence, key, value);

    std::size_t write_length = frame.size();
    if (config_.faults.wal_partial_prefix) {
        const std::optional<std::size_t> prefix =
            config_.faults.wal_partial_prefix(sequence, frame.size());
        if (prefix.has_value()) {
            write_length = std::min(*prefix, frame.size());
        }
    }

    active_file_.write_all(std::span<const std::uint8_t>(frame.data(), write_length));
    if (write_length < frame.size()) {
        throw PowerLossSimulated("injected torn WAL frame at sequence " + std::to_string(sequence));
    }

    if (config_.wal_fsync) {
        active_file_.fsync();
    }
    last_sequence_.store(sequence, std::memory_order_release);
    return sequence;
}

void WalLog::rotate() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (active_file_.valid()) {
        if (config_.wal_fsync) {
            active_file_.fsync();
        }
        active_file_.close();
    }
    ++active_segment_id_;
    create_segment_file(active_segment_id_);
}

void WalLog::sync_current() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (active_file_.valid()) {
        active_file_.fsync();
    }
}

void WalLog::close() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    active_file_.close();
}

std::uint64_t WalLog::current_segment_id() const {
    std::lock_guard<std::mutex> lock(write_mutex_);
    return active_segment_id_;
}

std::uint64_t WalLog::current_segment_size() const {
    std::lock_guard<std::mutex> lock(write_mutex_);
    return active_file_.size();
}

std::vector<WalSegmentInfo> WalLog::list_segments() const {
    std::vector<WalSegmentInfo> segments;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory_, error)) {
        if (error || !entry.is_regular_file()) {
            continue;
        }
        const std::optional<std::uint64_t> id = parse_wal_segment_filename(entry.path().filename().string());
        if (!id.has_value()) {
            continue;
        }
        std::uint64_t size = 0;
        std::error_code size_error;
        size = entry.file_size(size_error);
        if (size_error) {
            size = 0;
        }
        segments.push_back(WalSegmentInfo{*id, entry.path(), size});
    }
    std::sort(segments.begin(), segments.end(),
              [](const WalSegmentInfo& left, const WalSegmentInfo& right) { return left.id < right.id; });
    return segments;
}

WalScanSummary WalLog::scan_segment(
    const std::filesystem::path& path,
    std::uint64_t start_offset,
    Seq minimum_sequence,
    const WalRecordVisitor& visitor,
    bool should_repair_tail) {
    WalScanSummary summary;
    File file = File::open_read(path);
    const std::uint64_t file_size = file.size();
    std::uint64_t position = start_offset;
    std::uint64_t valid_end = start_offset;

    while (position < file_size) {
        std::uint8_t header[kFrameHeaderSize];
        const std::size_t header_read = file.pread_some(header, position);
        if (header_read == 0) {
            break;
        }
        if (header_read < kFrameHeaderSize) {
            summary.incomplete_tail = true;
            summary.incomplete_bytes = file_size - position;
            break;
        }

        if (std::memcmp(header, kFrameMagic.data(), kFrameMagic.size()) != 0 ||
            read_u16_le(header + 4) != kFrameVersion) {
            summary.incomplete_tail = true;
            summary.incomplete_bytes = file_size - position;
            break;
        }

        const std::uint32_t stored_header_crc = read_u32_le(header + 28);
        const std::uint32_t actual_header_crc =
            Crc32::checksum(std::span<const std::uint8_t>(header, 28));
        const WalOperation operation = static_cast<WalOperation>(read_u16_le(header + 6));
        const Seq sequence = read_u64_le(header + 8);
        const Key key = read_u64_le(header + 16);
        const std::uint32_t value_size = read_u32_le(header + 24);

        const std::uint64_t frame_size = kFrameHeaderSize +
                                         static_cast<std::uint64_t>(value_size) + sizeof(std::uint32_t);
        if (stored_header_crc != actual_header_crc || value_size > config_.max_value_size ||
            position + frame_size > file_size) {
            summary.incomplete_tail = true;
            summary.incomplete_bytes = file_size - position;
            break;
        }

        std::string value(value_size, '\0');
        file.pread_exact(std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(value.data()), value_size),
                         position + kFrameHeaderSize);

        std::uint8_t crc_bytes[sizeof(std::uint32_t)];
        file.pread_exact(crc_bytes, position + kFrameHeaderSize + value_size);
        const std::uint32_t stored_payload_crc = read_u32_le(crc_bytes);
        const std::uint32_t actual_payload_crc = Crc32::checksum(
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(value.data()), value_size));
        if (stored_payload_crc != actual_payload_crc) {
            summary.incomplete_tail = true;
            summary.incomplete_bytes = file_size - position;
            break;
        }

        if (sequence > minimum_sequence) {
            WalRecord record{operation, sequence, key, std::move(value), position};
            visitor(record);
        }

        summary.records++;
        summary.bytes_scanned += frame_size;
        summary.last_sequence = std::max(summary.last_sequence, sequence);
        valid_end = position + frame_size;
        position = valid_end;
    }

    if (summary.incomplete_tail && should_repair_tail && valid_end < file_size) {
        repair_tail(path, valid_end);
    }
    return summary;
}

void WalLog::repair_tail(const std::filesystem::path& path, std::uint64_t valid_end) {
    File repair = File::open_read_write(path);
    repair.truncate(valid_end);
    repair.fsync();
}

WalScanSummary WalLog::replay_from_anchor(
    std::uint64_t anchor_segment,
    std::uint64_t anchor_offset,
    Seq anchor_sequence,
    const WalRecordVisitor& visitor) {
    WalScanSummary total;
    const std::vector<WalSegmentInfo> segments = list_segments();
    for (const WalSegmentInfo& segment : segments) {
        if (segment.id == anchor_segment) {
            WalScanSummary part = scan_segment(segment.path, anchor_offset, anchor_sequence, visitor, true);
            merge_summary(total, part);
        } else if (segment.id > anchor_segment) {
            WalScanSummary part = scan_segment(segment.path, kSegmentHeaderSize, anchor_sequence, visitor, true);
            merge_summary(total, part);
        }
    }
    return total;
}

WalScanSummary WalLog::replay_all(const WalRecordVisitor& visitor) {
    WalScanSummary total;
    for (const WalSegmentInfo& segment : list_segments()) {
        WalScanSummary part = scan_segment(segment.path, kSegmentHeaderSize, 0, visitor, true);
        merge_summary(total, part);
    }
    return total;
}

std::uint64_t WalLog::remove_segments_up_to(std::uint64_t segment_id) {
    std::uint64_t removed = 0;
    const std::uint64_t active_id = current_segment_id();
    for (const WalSegmentInfo& segment : list_segments()) {
        if (segment.id <= segment_id && segment.id != active_id) {
            remove_path_if_exists(segment.path);
            ++removed;
        }
    }
    if (removed > 0) {
        fsync_directory(directory_);
    }
    return removed;
}

std::uint64_t WalLog::cleanup_temporary_files() {
    std::uint64_t removed = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory_, error)) {
        if (error || !entry.is_regular_file()) {
            continue;
        }
        const std::string filename = entry.path().filename().string();
        if (filename.size() >= 4 && filename.compare(filename.size() - 4, 4, ".tmp") == 0) {
            remove_path_if_exists(entry.path());
            ++removed;
        }
    }
    if (removed > 0) {
        fsync_directory(directory_);
    }
    return removed;
}

void WalLog::adopt_sequence(Seq sequence) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    next_sequence_ = std::max(next_sequence_, sequence + 1);
    last_sequence_.store(std::max(last_sequence_.load(std::memory_order_acquire), sequence),
                        std::memory_order_release);
}

} // namespace ps
