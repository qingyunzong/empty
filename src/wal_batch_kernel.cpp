#include "gsb/wal_batch_kernel.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace gsb::wal {

namespace {

constexpr std::uint32_t kMagic = 0x31425347U;  // "GSB1" in little-endian order
constexpr std::uint16_t kVersion = 1;
constexpr std::uint16_t kFlagBegin = 0x0001U;
constexpr std::uint16_t kFlagEnd = 0x0002U;
constexpr std::size_t kHeaderSize = 36;
constexpr std::size_t kEndPayloadSize = 24;
constexpr std::uint32_t kMaxPayloadBytes = 256U * 1024U * 1024U;

const std::array<std::uint32_t, 256>& crc_table() {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1U) ? (0xEDB88320U ^ (value >> 1))
                                      : (value >> 1);
            }
            result[i] = value;
        }
        return result;
    }();
    return table;
}

class Crc32 {
public:
    Crc32() : crc_(0xFFFFFFFFU) {}

    void update(const void* data, std::size_t size) {
        const auto* bytes = static_cast<const unsigned char*>(data);
        const auto& table = crc_table();
        for (std::size_t i = 0; i < size; ++i) {
            crc_ = table[(crc_ ^ bytes[i]) & 0xFFU] ^ (crc_ >> 8);
        }
    }

    std::uint32_t value() const { return crc_ ^ 0xFFFFFFFFU; }

    static std::uint32_t checksum(const void* data, std::size_t size) {
        Crc32 crc;
        crc.update(data, size);
        return crc.value();
    }

private:
    std::uint32_t crc_;
};

void put_u16(std::byte* target, std::uint16_t value) {
    target[0] = static_cast<std::byte>(value & 0xFFU);
    target[1] = static_cast<std::byte>((value >> 8) & 0xFFU);
}

void put_u32(std::byte* target, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        target[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFU);
    }
}

void put_u64(std::byte* target, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        target[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFU);
    }
}

std::uint16_t get_u16(const std::byte* source) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(source);
    return static_cast<std::uint16_t>(bytes[0] | (static_cast<std::uint16_t>(bytes[1]) << 8));
}

std::uint32_t get_u32(const std::byte* source) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(source);
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(bytes[i]) << (8 * i);
    }
    return value;
}

std::uint64_t get_u64(const std::byte* source) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(source);
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    }
    return value;
}

struct FrameHeader {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t flags;
    std::uint64_t batch_id;
    std::uint64_t sequence;
    std::uint32_t payload_len;
    std::uint32_t payload_crc32;
    std::uint32_t header_crc32;
};

void encode_header(std::byte* buffer, const FrameHeader& header) {
    put_u32(buffer + 0, header.magic);
    put_u16(buffer + 4, header.version);
    put_u16(buffer + 6, header.flags);
    put_u64(buffer + 8, header.batch_id);
    put_u64(buffer + 16, header.sequence);
    put_u32(buffer + 24, header.payload_len);
    put_u32(buffer + 28, header.payload_crc32);
    put_u32(buffer + 32, Crc32::checksum(buffer, 32));
}

FrameHeader decode_header(const std::byte* buffer) {
    return FrameHeader{
        get_u32(buffer + 0),
        get_u16(buffer + 4),
        get_u16(buffer + 6),
        get_u64(buffer + 8),
        get_u64(buffer + 16),
        get_u32(buffer + 24),
        get_u32(buffer + 28),
        get_u32(buffer + 32),
    };
}

void write_all_fd(int fd, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const char*>(data);
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t written = ::write(fd, bytes + offset, size - offset);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(std::string("WAL write failed: ") +
                                     std::strerror(errno));
        }
        if (written == 0) {
            throw std::runtime_error("WAL write made no progress");
        }
        offset += static_cast<std::size_t>(written);
    }
}

std::size_t read_all_fd(int fd, void* data, std::size_t size) {
    auto* bytes = static_cast<unsigned char*>(data);
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t read_count = ::read(fd, bytes + offset, size - offset);
        if (read_count == 0) {
            break;
        }
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(std::string("WAL read failed: ") +
                                     std::strerror(errno));
        }
        offset += static_cast<std::size_t>(read_count);
    }
    return offset;
}

class FdGuard {
public:
    explicit FdGuard(int fd) : fd_(fd) {}
    ~FdGuard() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;

private:
    int fd_;
};

std::string segment_file_name(std::uint64_t segment_number) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "wal-%016llu.log",
                  static_cast<unsigned long long>(segment_number));
    return buffer;
}

std::optional<std::uint64_t> parse_segment_number(const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    const std::string prefix = "wal-";
    const std::string suffix = ".log";
    if (name.size() < prefix.size() + suffix.size() ||
        name.compare(0, prefix.size(), prefix) != 0 ||
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return std::nullopt;
    }
    const std::string digits = name.substr(
        prefix.size(), name.size() - prefix.size() - suffix.size());
    if (digits.empty() ||
        !std::all_of(digits.begin(), digits.end(),
                     [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(std::stoull(digits));
}

std::vector<std::pair<std::uint64_t, std::filesystem::path>>
list_segment_files(const std::filesystem::path& directory) {
    std::vector<std::pair<std::uint64_t, std::filesystem::path>> segments;
    std::error_code error;
    if (!std::filesystem::exists(directory, error)) {
        return segments;
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
        if (error) {
            throw std::runtime_error(std::string("WAL directory scan failed: ") +
                                     error.message());
        }
        std::error_code file_error;
        if (!entry.is_regular_file(file_error)) {
            continue;
        }
        if (auto number = parse_segment_number(entry.path())) {
            segments.emplace_back(*number, entry.path());
        }
    }
    std::sort(segments.begin(), segments.end(),
              [](const auto& left, const auto& right) {
                  return left.first < right.first;
              });
    return segments;
}

struct OpenBatchState {
    bool active = false;
    std::uint64_t id = 0;
    std::uint64_t begin_segment = 0;
    std::size_t record_count = 0;
    std::uint64_t payload_bytes = 0;
    Crc32 payload_crc;
    std::vector<RecoveredRecord> records;
};

struct ScanResult {
    RecoveryReport report;
    std::uint64_t max_batch_id = 0;
    std::uint64_t max_sequence = 0;
};

ScanResult scan_directory(const std::filesystem::path& directory,
                         const RecoveryCallback& replay) {
    ScanResult result;
    RecoveryReport& report = result.report;
    OpenBatchState open_batch;

    for (const auto& [segment_number, path] : list_segment_files(directory)) {
        ++report.segments_scanned;
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            throw std::runtime_error(std::string("cannot open WAL segment ") +
                                     path.string() + ": " + std::strerror(errno));
        }
        FdGuard fd_guard(fd);

        std::array<std::byte, kHeaderSize> header{};
        while (true) {
            const std::size_t header_read =
                read_all_fd(fd, header.data(), header.size());
            if (header_read == 0) {
                break;
            }
            if (header_read < kHeaderSize) {
                ++report.torn_frames;
                ++report.truncated_segments;
                break;
            }

            const FrameHeader frame = decode_header(header.data());
            const std::uint32_t stored_header_crc = get_u32(header.data() + 32);
            if (frame.magic != kMagic || frame.version != kVersion ||
                Crc32::checksum(header.data(), 32) != stored_header_crc) {
                ++report.checksum_failures;
                ++report.torn_frames;
                break;
            }
            if (frame.payload_len > kMaxPayloadBytes) {
                ++report.checksum_failures;
                break;
            }

            std::vector<std::byte> payload(frame.payload_len);
            const std::size_t payload_read =
                read_all_fd(fd, payload.data(), payload.size());
            if (payload_read < payload.size()) {
                ++report.torn_frames;
                ++report.truncated_segments;
                break;
            }
            if (Crc32::checksum(payload.data(), payload.size()) !=
                frame.payload_crc32) {
                ++report.checksum_failures;
                break;
            }

            ++report.valid_frames;
            result.max_sequence = std::max(result.max_sequence, frame.sequence);
            result.max_batch_id = std::max(result.max_batch_id, frame.batch_id);

            const bool is_begin = (frame.flags & kFlagBegin) != 0;
            const bool is_end = (frame.flags & kFlagEnd) != 0;

            if (is_begin && is_end) {
                ++report.orphan_frames;
                continue;
            }

            if (is_begin) {
                if (open_batch.active) {
                    ++report.discarded_orphan_batches;
                }
                open_batch = OpenBatchState{};
                open_batch.active = true;
                open_batch.id = frame.batch_id;
                open_batch.begin_segment = segment_number;
                continue;
            }

            if (is_end) {
                if (!open_batch.active || open_batch.id != frame.batch_id ||
                    payload.size() != kEndPayloadSize) {
                    ++report.discarded_corrupt_batches;
                    ++report.orphan_frames;
                    open_batch = OpenBatchState{};
                    continue;
                }

                const std::uint32_t end_count = get_u32(payload.data() + 0);
                const std::uint64_t end_bytes = get_u64(payload.data() + 8);
                const std::uint32_t end_crc = get_u32(payload.data() + 16);
                const bool anchor_valid =
                    end_count == open_batch.record_count &&
                    end_bytes == open_batch.payload_bytes &&
                    end_crc == open_batch.payload_crc.value();

                if (!anchor_valid) {
                    ++report.discarded_corrupt_batches;
                    open_batch = OpenBatchState{};
                    continue;
                }

                RecoveredBatch recovered;
                recovered.batch_id = open_batch.id;
                recovered.begin_segment = open_batch.begin_segment;
                recovered.end_segment = segment_number;
                recovered.crosses_segment =
                    open_batch.begin_segment != segment_number;
                recovered.records = std::move(open_batch.records);

                ++report.complete_batches;
                report.recovered_records += recovered.records.size();
                if (recovered.crosses_segment) {
                    ++report.cross_segment_batches;
                }
                if (replay) {
                    replay(recovered);
                }
                open_batch = OpenBatchState{};
                continue;
            }

            if (!open_batch.active || open_batch.id != frame.batch_id) {
                ++report.orphan_frames;
                continue;
            }

            open_batch.records.push_back(
                RecoveredRecord{frame.sequence, std::move(payload)});
            ++open_batch.record_count;
            open_batch.payload_bytes += frame.payload_len;
            open_batch.payload_crc.update(
                open_batch.records.back().payload.data(), frame.payload_len);
            ++report.valid_data_frames;
        }
    }

    if (open_batch.active) {
        ++report.discarded_orphan_batches;
    }
    return result;
}

}  // namespace

DynamicWaitPolicy::DynamicWaitPolicy(WalConfig config)
    : config_(std::move(config)) {}

WaitDecision DynamicWaitPolicy::decide(const LoadSnapshot& snapshot) const {
    if (snapshot.batch_records == 0) {
        return WaitDecision{true, Duration::zero(), 0.0, "empty"};
    }
    if (snapshot.batch_records >= config_.target_batch_records ||
        snapshot.batch_bytes >= config_.target_batch_bytes) {
        return WaitDecision{true, Duration::zero(), 1.0, "target-full"};
    }
    if (snapshot.batch_records >= config_.max_batch_records ||
        snapshot.batch_bytes >= config_.max_batch_bytes) {
        return WaitDecision{true, Duration::zero(), 1.0, "hard-full"};
    }

    const std::size_t captured = snapshot.batch_records + snapshot.queued_records;
    const std::size_t missing_active =
        snapshot.active_submitters > captured
            ? snapshot.active_submitters - captured
            : 0;

    const double active_pressure =
        config_.burst_submitters > 1
            ? std::clamp(static_cast<double>(
                             snapshot.active_submitters > 0
                                 ? snapshot.active_submitters - 1
                                 : 0) /
                             static_cast<double>(config_.burst_submitters),
                         0.0, 1.0)
            : 1.0;
    const double queue_pressure =
        std::clamp(static_cast<double>(snapshot.queued_records) /
                       static_cast<double>(config_.burst_submitters),
                   0.0, 1.0);
    const double pressure = std::max(active_pressure, queue_pressure);

    const bool light_load =
        snapshot.active_submitters <= config_.low_load_submitters &&
        snapshot.queued_records == 0 &&
        snapshot.batch_records <= config_.low_load_submitters;

    if (light_load || missing_active == 0) {
        return WaitDecision{true, config_.min_merge_wait, pressure,
                             light_load ? "light-load" : "all-active-captured"};
    }

    const std::int64_t min_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            config_.min_merge_wait)
            .count();
    const std::int64_t max_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            config_.max_merge_wait)
            .count();

    // High pressure means a burst is already arriving or queued; use a short
    // catch window. Moderate pressure gets a somewhat longer coalescing
    // window, always bounded by max_merge_wait.
    const double window_ratio = 0.10 + 0.22 * (1.0 - pressure);
    std::int64_t window_ns =
        min_ns + static_cast<std::int64_t>(
                     static_cast<double>(max_ns - min_ns) * window_ratio);

    const double fill = smoothed_fill_.load(std::memory_order_relaxed);
    if (fill > 0.80) {
        window_ns = static_cast<std::int64_t>(window_ns * 0.75);
    } else if (fill > 0.0 && fill < 0.20 && pressure > 0.25) {
        window_ns = static_cast<std::int64_t>(window_ns * 1.20);
    }
    window_ns = std::clamp(window_ns, min_ns, max_ns);
    if (window_ns <= 0) {
        window_ns = 1;
    }

    latest_wait_ns_.store(static_cast<std::int64_t>(window_ns),
                          std::memory_order_relaxed);
    return WaitDecision{
        false,
        Duration{std::chrono::nanoseconds(window_ns)},
        pressure,
        pressure > 0.5 ? "burst-catch-window" : "adaptive-catch-window",
    };
}

void DynamicWaitPolicy::record_batch(std::size_t records, std::size_t bytes,
                                    Duration /*waited*/) {
    (void)bytes;
    const double ratio =
        config_.target_batch_records == 0
            ? 1.0
            : std::min(1.0, static_cast<double>(records) /
                                static_cast<double>(config_.target_batch_records));
    const double previous = smoothed_fill_.load(std::memory_order_relaxed);
    const double next = previous <= 0.0 ? ratio : previous * 0.6 + ratio * 0.4;
    smoothed_fill_.store(std::clamp(next, 0.0, 1.0),
                         std::memory_order_relaxed);
}

std::uint64_t DynamicWaitPolicy::latest_wait_ns() const noexcept {
    return static_cast<std::uint64_t>(
        latest_wait_ns_.load(std::memory_order_relaxed));
}

double DynamicWaitPolicy::smoothed_fill() const noexcept {
    return smoothed_fill_.load(std::memory_order_relaxed);
}

struct SegmentWal::Impl {
    WalConfig config;
    std::filesystem::path directory;
    int fd = -1;
    std::uint64_t segment_number = 0;
    std::uint64_t segment_bytes = 0;
    std::vector<std::byte> write_buffer;
    std::uint64_t next_batch_id = 1;
    std::uint64_t next_frame_sequence = 1;

    bool batch_open = false;
    std::uint64_t active_batch_id = 0;
    std::uint64_t active_begin_segment = 0;
    std::uint64_t active_first_data_sequence = 0;
    std::uint64_t active_last_data_sequence = 0;
    std::size_t active_record_count = 0;
    std::uint64_t active_payload_bytes = 0;
    Crc32 active_crc;

    explicit Impl(WalConfig cfg) : config(std::move(cfg)), directory(config.directory) {}

    ~Impl() { close(); }

    std::filesystem::path segment_path(std::uint64_t number) const {
        return directory / segment_file_name(number);
    }

    void open_current_segment() {
        const std::string path = segment_path(segment_number).string();
        fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
                    0644);
        if (fd < 0) {
            throw std::runtime_error("cannot create WAL segment " + path + ": " +
                                     std::strerror(errno));
        }
        segment_bytes = 0;
        write_buffer.clear();
    }

    void open() {
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error) {
            throw std::runtime_error("cannot create WAL directory " +
                                     directory.string() + ": " + error.message());
        }

        const auto segments = list_segment_files(directory);
        std::uint64_t max_segment = 0;
        if (!segments.empty()) {
            max_segment = segments.back().first;
        }

        const ScanResult scan = scan_directory(directory, {});
        segment_number = max_segment + 1;
        next_batch_id = scan.max_batch_id + 1;
        next_frame_sequence = scan.max_sequence + 1;
        open_current_segment();
    }

    void flush_buffer() {
        if (fd < 0 || write_buffer.empty()) {
            return;
        }
        write_all_fd(fd, write_buffer.data(), write_buffer.size());
        write_buffer.clear();
    }

    void close() noexcept {
        if (fd < 0) {
            return;
        }
        const int closing_fd = fd;
        try {
            flush_buffer();
        } catch (...) {
            // The descriptor is still closed below.
        }
        fd = -1;
        if (config.fsync_on_commit) {
            (void)::fsync(closing_fd);
        }
        (void)::close(closing_fd);
        write_buffer.clear();
    }

    void sync() {
        if (fd < 0) {
            throw std::runtime_error("WAL segment is not open");
        }
        flush_buffer();
        if (::fsync(fd) != 0) {
            throw std::runtime_error(std::string("WAL fsync failed: ") +
                                     std::strerror(errno));
        }
    }

    void rotate_segment() {
        if (fd < 0) {
            throw std::runtime_error("WAL segment is not open");
        }
        flush_buffer();
        if (config.fsync_on_commit) {
            if (::fsync(fd) != 0) {
                throw std::runtime_error(std::string("WAL fsync failed: ") +
                                         std::strerror(errno));
            }
        }
        (void)::close(fd);
        fd = -1;
        ++segment_number;
        open_current_segment();
    }

    void write_frame(std::uint16_t flags, std::uint64_t batch_id,
                     std::uint64_t sequence, std::span<const std::byte> payload,
                     std::uint32_t payload_crc) {
        if (fd < 0) {
            throw std::runtime_error("WAL segment is not open");
        }
        const std::size_t frame_size = kHeaderSize + payload.size();
        if (segment_bytes > 0 &&
            segment_bytes + frame_size > config.segment_max_bytes) {
            rotate_segment();
        }

        std::vector<std::byte> frame(frame_size);
        const FrameHeader header{
            kMagic,
            kVersion,
            flags,
            batch_id,
            sequence,
            static_cast<std::uint32_t>(payload.size()),
            payload_crc,
            0,
        };
        encode_header(frame.data(), header);
        if (!payload.empty()) {
            std::memcpy(frame.data() + kHeaderSize, payload.data(),
                        payload.size());
        }
        write_buffer.insert(write_buffer.end(), frame.begin(), frame.end());
        segment_bytes += frame_size;
    }

    std::uint64_t begin_batch() {
        if (batch_open) {
            throw std::runtime_error("another WAL batch is already open");
        }
        active_batch_id = next_batch_id++;
        active_begin_segment = segment_number;
        active_record_count = 0;
        active_payload_bytes = 0;
        active_crc = Crc32{};

        const std::uint64_t sequence = next_frame_sequence++;
        write_frame(kFlagBegin, active_batch_id, sequence, {}, 0);
        batch_open = true;
        return active_batch_id;
    }

    std::uint64_t append_record(std::span<const std::byte> payload) {
        if (!batch_open) {
            throw std::runtime_error("WAL batch has no BEGIN anchor");
        }
        if (payload.size() > kMaxPayloadBytes) {
            throw std::runtime_error("WAL record payload is too large");
        }
        const std::uint32_t payload_crc =
            Crc32::checksum(payload.data(), payload.size());
        const std::uint64_t sequence = next_frame_sequence++;
        write_frame(0, active_batch_id, sequence, payload, payload_crc);

        if (active_record_count == 0) {
            active_first_data_sequence = sequence;
        }
        active_last_data_sequence = sequence;
        ++active_record_count;
        active_payload_bytes += payload.size();
        active_crc.update(payload.data(), payload.size());
        return sequence;
    }

    WrittenBatchInfo commit_batch() {
        if (!batch_open) {
            throw std::runtime_error("WAL batch has no BEGIN anchor");
        }
        if (active_record_count > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("WAL batch has too many records");
        }

        std::array<std::byte, kEndPayloadSize> end_payload{};
        put_u32(end_payload.data() + 0,
                static_cast<std::uint32_t>(active_record_count));
        put_u32(end_payload.data() + 4, 0);
        put_u64(end_payload.data() + 8, active_payload_bytes);
        put_u32(end_payload.data() + 16, active_crc.value());
        put_u32(end_payload.data() + 20, 0);

        const std::uint32_t end_crc =
            Crc32::checksum(end_payload.data(), end_payload.size());
        const std::uint64_t end_sequence = next_frame_sequence++;
        write_frame(kFlagEnd, active_batch_id, end_sequence, end_payload,
                    end_crc);
        flush_buffer();

        WrittenBatchInfo info;
        info.batch_id = active_batch_id;
        info.first_sequence = active_first_data_sequence;
        info.last_sequence = active_last_data_sequence;
        info.record_count = active_record_count;
        info.payload_bytes = active_payload_bytes;
        info.begin_segment = active_begin_segment;
        info.end_segment = segment_number;
        info.crosses_segment = active_begin_segment != segment_number;

        if (config.fsync_on_commit) {
            sync();
        }
        batch_open = false;
        active_batch_id = 0;
        active_begin_segment = 0;
        active_record_count = 0;
        active_payload_bytes = 0;
        return info;
    }
};

SegmentWal::SegmentWal(WalConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

SegmentWal::~SegmentWal() = default;

void SegmentWal::open() { impl_->open(); }

void SegmentWal::close() noexcept { impl_->close(); }

std::uint64_t SegmentWal::begin_batch() { return impl_->begin_batch(); }

std::uint64_t SegmentWal::append_record(std::span<const std::byte> payload) {
    return impl_->append_record(payload);
}

void SegmentWal::rotate_segment() { impl_->rotate_segment(); }

WrittenBatchInfo SegmentWal::commit_batch() { return impl_->commit_batch(); }

void SegmentWal::sync() { impl_->sync(); }

std::uint64_t SegmentWal::current_segment() const noexcept {
    return impl_->segment_number;
}

std::uint64_t SegmentWal::bytes_in_segment() const noexcept {
    return impl_->segment_bytes;
}

RecoveryReport SegmentWal::recover(const std::filesystem::path& directory,
                                  const RecoveryCallback& replay) {
    return scan_directory(directory, replay).report;
}

std::vector<RecoveredBatch> SegmentWal::recover_all(
    const std::filesystem::path& directory) {
    std::vector<RecoveredBatch> batches;
    scan_directory(directory, [&batches](const RecoveredBatch& batch) {
        batches.push_back(batch);
    });
    return batches;
}

WalBatchKernel::WalBatchKernel(WalConfig config)
    : config_(std::move(config)), policy_(config_) {
    wal_ = std::make_unique<SegmentWal>(config_);
}

WalBatchKernel::~WalBatchKernel() { stop(); }

void WalBatchKernel::start() {
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    try {
        wal_->open();
    } catch (...) {
        started_.store(false, std::memory_order_release);
        throw;
    }
    stop_requested_.store(false, std::memory_order_release);
    fatal_.store(false, std::memory_order_release);
    worker_ = std::thread([this] { worker_loop(); });
}

void WalBatchKernel::stop() noexcept {
    stop_requested_.store(true, std::memory_order_release);
    queue_cv_.notify_all();
    if (worker_.joinable()) {
        try {
            worker_.join();
        } catch (...) {
            // join() only throws for invalid state; the worker owns its own
            // exception handling and always reaches a terminal state.
        }
    }
    if (wal_) {
        wal_->close();
    }
    started_.store(false, std::memory_order_release);
}

CommitOutcome WalBatchKernel::submit(std::span<const std::byte> payload) {
    if (!started_.load(std::memory_order_acquire) ||
        stop_requested_.load(std::memory_order_acquire) ||
        fatal_.load(std::memory_order_acquire)) {
        throw std::runtime_error("WalBatchKernel is not running");
    }

    submissions_.fetch_add(1, std::memory_order_relaxed);
    active_submitters_.fetch_add(1, std::memory_order_acq_rel);
    struct ActiveGuard {
        std::atomic<std::uint64_t>& counter;
        ~ActiveGuard() { counter.fetch_sub(1, std::memory_order_release); }
    } active_guard{active_submitters_};

    auto promise = std::make_shared<std::promise<CommitOutcome>>();
    std::future<CommitOutcome> future = promise->get_future();
    const Clock::time_point enqueued_at = Clock::now();
    const std::int64_t now_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            enqueued_at.time_since_epoch())
            .count();
    const std::int64_t previous_ns =
        last_submit_ns_.exchange(now_ns, std::memory_order_acq_rel);
    if (previous_ns != 0 && now_ns >= previous_ns) {
        const std::int64_t inter_arrival = now_ns - previous_ns;
        if (inter_arrival > 0 && inter_arrival < 1'000'000'000) {
            const std::int64_t old_ema =
                arrival_ema_ns_.load(std::memory_order_acquire);
            const std::int64_t next_ema =
                old_ema < 0 ? inter_arrival
                            : old_ema + (inter_arrival - old_ema) / 4;
            arrival_ema_ns_.store(next_ema, std::memory_order_release);
        }
    }

    PendingRecord record;
    record.payload.assign(payload.begin(), payload.end());
    record.enqueued = enqueued_at;
    record.promise = std::move(promise);

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (stop_requested_.load(std::memory_order_acquire)) {
            throw std::runtime_error("WalBatchKernel is stopping");
        }
        queue_.push_back(std::move(record));
    }
    queue_cv_.notify_one();

    return future.get();
}

void WalBatchKernel::worker_loop() {
    try {
        while (true) {
            std::vector<PendingRecord> group;
            std::size_t group_bytes = 0;
            Duration merge_wait = Duration::zero();
            bool immediate = false;
            bool deadline_hit = false;
            bool early_catch = false;
            WaitDecision decision;

            {
                std::unique_lock<std::mutex> lock(queue_mutex_);
                queue_cv_.wait(lock, [this] {
                    return stop_requested_.load(std::memory_order_acquire) ||
                           !queue_.empty();
                });

                if (stop_requested_.load(std::memory_order_acquire) &&
                    queue_.empty()) {
                    break;
                }

                PendingRecord first = std::move(queue_.front());
                queue_.pop_front();
                group_bytes = first.payload.size();
                group.push_back(std::move(first));
                const auto batch_start = Clock::now();

                auto drain_group = [&] {
                    while (!queue_.empty() &&
                           group.size() < config_.max_batch_records) {
                        const PendingRecord& next = queue_.front();
                        if (!group.empty() &&
                            group_bytes + next.payload.size() >
                                config_.max_batch_bytes) {
                            break;
                        }
                        group_bytes += next.payload.size();
                        group.push_back(std::move(queue_.front()));
                        queue_.pop_front();
                    }
                };

                while (true) {
                    drain_group();

                    LoadSnapshot snapshot;
                    snapshot.active_submitters =
                        active_submitters_.load(std::memory_order_acquire);
                    snapshot.queued_records = queue_.size();
                    snapshot.batch_records = group.size();
                    snapshot.batch_bytes = group_bytes;
                    snapshot.ema_inter_arrival_ns =
                        arrival_ema_ns_.load(std::memory_order_acquire);
                    snapshot.elapsed_batch_age = Clock::now() - batch_start;

                    decision = policy_.decide(snapshot);
                    immediate = decision.flush_now;
                    if (immediate) {
                        break;
                    }

                    Duration budget = decision.wait;
                    if (budget > config_.max_merge_wait) {
                        budget = config_.max_merge_wait;
                    }
                    const auto deadline = Clock::now() + budget;

                    while (true) {
                        drain_group();

                        if (group.size() >= config_.target_batch_records ||
                            group_bytes >= config_.target_batch_bytes ||
                            group.size() >= config_.max_batch_records ||
                            group_bytes >= config_.max_batch_bytes) {
                            break;
                        }

                        const std::size_t represented =
                            group.size() + queue_.size();
                        if (active_submitters_.load(std::memory_order_acquire) <=
                            represented) {
                            early_catch = true;
                            break;
                        }

                        const auto now = Clock::now();
                        if (now >= deadline) {
                            deadline_hit = true;
                            break;
                        }
                        if (stop_requested_.load(std::memory_order_acquire)) {
                            break;
                        }

                        queue_cv_.wait_for(lock, deadline - Clock::now());
                    }

                    merge_wait = Clock::now() - batch_start;
                    break;
                }

                if (immediate) {
                    merge_wait = Clock::now() - batch_start;
                }
            }

            const bool committed = commit_group(
                group, group_bytes, merge_wait, immediate, deadline_hit,
                early_catch);
            if (!committed) {
                fail_queued_records(std::make_exception_ptr(
                    std::runtime_error("WAL batch commit failed")));
                fatal_.store(true, std::memory_order_release);
                break;
            }
        }
    } catch (...) {
        fatal_.store(true, std::memory_order_release);
        fail_queued_records(std::current_exception());
    }
}

bool WalBatchKernel::commit_group(std::vector<PendingRecord>& group,
                                 std::size_t group_bytes,
                                 Duration merge_wait,
                                 bool immediate,
                                 bool deadline_hit,
                                 bool early_catch) {
    try {
        std::vector<std::uint64_t> sequences;
        sequences.reserve(group.size());

        wal_->begin_batch();
        for (PendingRecord& record : group) {
            const auto payload =
                std::span<const std::byte>(record.payload.data(),
                                           record.payload.size());
            sequences.push_back(wal_->append_record(payload));
        }
        const WrittenBatchInfo info = wal_->commit_batch();

        policy_.record_batch(group.size(), group_bytes, merge_wait);
        batches_committed_.fetch_add(1, std::memory_order_relaxed);
        records_committed_.fetch_add(group.size(), std::memory_order_relaxed);
        total_merge_wait_ns_.fetch_add(
            std::chrono::duration_cast<std::chrono::nanoseconds>(merge_wait)
                .count(),
            std::memory_order_relaxed);
        if (immediate) {
            immediate_batches_.fetch_add(1, std::memory_order_relaxed);
        } else if (deadline_hit) {
            deadline_batches_.fetch_add(1, std::memory_order_relaxed);
        } else {
            adaptive_batches_.fetch_add(1, std::memory_order_relaxed);
        }
        if (early_catch) {
            early_catch_batches_.fetch_add(1, std::memory_order_relaxed);
        }

        std::uint64_t previous_max =
            max_batch_records_.load(std::memory_order_relaxed);
        while (static_cast<std::uint64_t>(group.size()) > previous_max &&
               !max_batch_records_.compare_exchange_weak(
                   previous_max, group.size(), std::memory_order_relaxed)) {
        }

        const auto completion_time = Clock::now();
        for (std::size_t i = 0; i < group.size(); ++i) {
            CommitOutcome outcome;
            outcome.batch_id = info.batch_id;
            outcome.record_sequence = sequences[i];
            outcome.batch_records = info.record_count;
            outcome.batch_bytes = static_cast<std::size_t>(info.payload_bytes);
            outcome.merge_wait = merge_wait;
            outcome.total_wait = completion_time - group[i].enqueued;
            group[i].promise->set_value(outcome);
        }
        return true;
    } catch (...) {
        const std::exception_ptr error = std::current_exception();
        for (PendingRecord& record : group) {
            try {
                record.promise->set_exception(error);
            } catch (...) {
                // The promise may already have been satisfied only by this
                // same failed commit path; leave it to the waiting caller.
            }
        }
        fatal_.store(true, std::memory_order_release);
        return false;
    }
}

void WalBatchKernel::fail_queued_records(const std::exception_ptr& error) {
    std::deque<PendingRecord> pending;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        pending.swap(queue_);
    }
    for (PendingRecord& record : pending) {
        try {
            record.promise->set_exception(error);
        } catch (...) {
            // Ignore promises that were already completed.
        }
    }
}

RecoveryReport WalBatchKernel::recover(
    const RecoveryCallback& replay) const {
    return SegmentWal::recover(config_.directory, replay);
}

RecoveryReport WalBatchKernel::recover_directory(
    const std::filesystem::path& directory,
    const RecoveryCallback& replay) {
    return SegmentWal::recover(directory, replay);
}

KernelStats WalBatchKernel::stats() const {
    KernelStats result;
    result.submissions = submissions_.load(std::memory_order_relaxed);
    result.batches_committed = batches_committed_.load(std::memory_order_relaxed);
    result.records_committed = records_committed_.load(std::memory_order_relaxed);
    result.immediate_batches = immediate_batches_.load(std::memory_order_relaxed);
    result.adaptive_batches = adaptive_batches_.load(std::memory_order_relaxed);
    result.deadline_batches = deadline_batches_.load(std::memory_order_relaxed);
    result.early_catch_batches =
        early_catch_batches_.load(std::memory_order_relaxed);
    result.max_batch_records =
        max_batch_records_.load(std::memory_order_relaxed);
    result.current_dynamic_wait_ns = policy_.latest_wait_ns();
    result.smoothed_fill = policy_.smoothed_fill();
    result.running = started_.load(std::memory_order_acquire);
    result.fatal = fatal_.load(std::memory_order_acquire);

    const std::uint64_t batches = result.batches_committed;
    if (batches != 0) {
        result.average_merge_wait_ns = static_cast<std::uint64_t>(
            total_merge_wait_ns_.load(std::memory_order_relaxed) /
            static_cast<std::int64_t>(batches));
    }

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        result.queue_depth = queue_.size();
    }
    return result;
}

const WalConfig& WalBatchKernel::config() const noexcept {
    return config_;
}

}  // namespace gsb::wal
