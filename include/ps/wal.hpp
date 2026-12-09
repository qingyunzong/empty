#pragma once

#include "ps/types.hpp"
#include "ps/file_io.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ps {

struct WalRecord {
    WalOperation operation = WalOperation::Put;
    Seq sequence = 0;
    Key key = 0;
    std::string value;
    std::uint64_t frame_offset = 0;
};

struct WalSegmentInfo {
    std::uint64_t id = 0;
    std::filesystem::path path;
    std::uint64_t size = 0;
};

struct WalScanSummary {
    std::uint64_t records = 0;
    std::uint64_t bytes_scanned = 0;
    std::uint64_t last_sequence = 0;
    std::uint64_t incomplete_bytes = 0;
    bool incomplete_tail = false;
};

using WalRecordVisitor = std::function<void(const WalRecord&)>;

// Append-only, CRC-framed WAL split into immutable sequence segments.
//
// A checkpoint anchors (segment_id, offset, sequence). It rotates the active
// segment while holding the store checkpoint barrier, so the anchored segment
// ends exactly at the anchor record. Recovery seeks to that alignment point and
// then replays only newer segments; it never parses the accumulated prefix.
class WalLog {
public:
    WalLog(std::filesystem::path directory, Config config);
    ~WalLog();

    WalLog(const WalLog&) = delete;
    WalLog& operator=(const WalLog&) = delete;

    Seq append(WalOperation operation, Key key, std::string_view value);
    void rotate();
    void sync_current();
    void close();

    [[nodiscard]] std::uint64_t current_segment_id() const;
    [[nodiscard]] std::uint64_t current_segment_size() const;
    [[nodiscard]] Seq last_sequence() const noexcept { return last_sequence_.load(std::memory_order_acquire); }
    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return directory_; }

    [[nodiscard]] std::vector<WalSegmentInfo> list_segments() const;

    // Replays the anchored segment at anchor_offset (normally its EOF) and all
    // segments with larger ids. Incomplete tails are truncated in place.
    WalScanSummary replay_from_anchor(
        std::uint64_t anchor_segment,
        std::uint64_t anchor_offset,
        Seq anchor_sequence,
        const WalRecordVisitor& visitor);

    WalScanSummary replay_all(const WalRecordVisitor& visitor);

    // Removes complete segment files with id <= segment_id. Returns files removed.
    std::uint64_t remove_segments_up_to(std::uint64_t segment_id);
    std::uint64_t cleanup_temporary_files();

    void adopt_sequence(Seq sequence);

private:
    struct SegmentHeader {
        std::uint64_t id = 0;
    };

    void initialize_active_segment();
    void create_segment_file(std::uint64_t id);
    WalScanSummary scan_segment(
        const std::filesystem::path& path,
        std::uint64_t start_offset,
        Seq minimum_sequence,
        const WalRecordVisitor& visitor,
        bool repair_tail);
    void repair_tail(const std::filesystem::path& path, std::uint64_t valid_end);

    std::filesystem::path directory_;
    Config config_;
    mutable std::mutex write_mutex_;
    File active_file_;
    std::uint64_t active_segment_id_ = 0;
    Seq next_sequence_ = 1;
    std::atomic<Seq> last_sequence_{0};
};

std::string wal_segment_filename(std::uint64_t segment_id);
std::optional<std::uint64_t> parse_wal_segment_filename(const std::string& filename);

} // namespace ps
