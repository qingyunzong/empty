#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace segdir {

inline constexpr uint32_t kFormatVersion = 1;

// Metadata describing one immutable on-disk inverted-index segment.
struct SegmentInfo {
    uint64_t id = 0;
    std::string name;
    uint64_t doc_count = 0;
    // Opaque engine metadata (checksums, schema version, ...).
    std::vector<uint8_t> payload;
    // Data file names relative to the directory, owned and garbage collected
    // by the library. Every name must use the seg-<id>_ prefix produced by
    // SegmentDirectory::segmentFilePath().
    std::vector<std::string> files;
};

namespace detail {
struct SegmentState;
} // namespace detail

// Immutable view of one segment plus its live deletion bitmap.
// A view stays valid for the lifetime of the Snapshot even if the segment is
// merged away concurrently.
class SegmentView {
public:
    SegmentView() = default;

    const SegmentInfo& info() const noexcept { return info_; }
    uint64_t id() const noexcept { return info_.id; }
    uint64_t docCount() const noexcept { return info_.doc_count; }

    bool isDeleted(uint32_t doc) const noexcept;
    uint64_t deletedCount() const noexcept;

private:
    friend class SegmentDirectory;
    SegmentInfo info_;
    std::shared_ptr<detail::SegmentState> state_;
};

// Point-in-time, consistent read-only view of the whole segment directory.
// Search threads hold this by shared_ptr; building it takes a brief shared
// lock and never blocks concurrent writers except during map reshaping.
class Snapshot {
public:
    Snapshot() = default;

    const std::vector<SegmentView>& segments() const noexcept { return segments_; }
    const SegmentView* find(uint64_t segment_id) const noexcept;

private:
    friend class SegmentDirectory;
    std::vector<SegmentView> segments_;
};

struct Options {
    // Background group commit: periodically fsync the WAL. Amortizes the
    // fsync cost across thousands of mutations while bounding the window of
    // possibly-lost writes to one interval.
    bool group_commit = true;
    uint32_t group_commit_interval_ms = 10;

    // Rotate the WAL (and write a fresh manifest snapshot + garbage collect)
    // once the active WAL exceeds this size.
    uint64_t wal_rotate_bytes = 64ull * 1024 * 1024;

    // Durability switches. Turning any of these off is only appropriate for
    // benchmarks / ephemeral indexes; crash safety guarantees require them on.
    bool sync_wal = true;
    bool sync_data_files = true;
    bool sync_directory = true;

    // When true, register/merge/id-alloc records follow the same group-commit
    // cadence as deletes instead of forcing a per-call fsync. The crash-safety
    // invariants still hold (everything fsynced is recovered atomically);
    // only the window of possibly-lost recent writes grows to one commit
    // interval. Requires group_commit=true.
    bool batch_structural_writes = false;
};

// Fatal I/O or on-disk corruption. Logical misses (unknown segment id) are
// reported via return values instead.
class Error : public std::runtime_error {
public:
    Error(std::error_code ec, const std::string& what)
        : std::runtime_error(what), ec_(ec) {}
    std::error_code code() const noexcept { return ec_; }

private:
    std::error_code ec_;
};

class SegmentDirectory {
public:
    // Opens or creates a persistent directory at path. Returns nullptr and
    // fills ec on unrecoverable corruption.
    static std::unique_ptr<SegmentDirectory> open(const std::string& path,
                                                  const Options& options,
                                                  std::error_code& ec);

    ~SegmentDirectory();

    SegmentDirectory(const SegmentDirectory&) = delete;
    SegmentDirectory& operator=(const SegmentDirectory&) = delete;
    SegmentDirectory(SegmentDirectory&&) = delete;
    SegmentDirectory& operator=(SegmentDirectory&&) = delete;

    // Monotonic, crash-safe id allocation. The id is reserved in the WAL
    // immediately, so it is never reused after a crash.
    uint64_t allocateSegmentId();

    // Publishes a fully written segment. The library fsyncs every listed data
    // file (and the directory) before the REGISTER record becomes durable, so
    // a recovered segment can never reference missing files.
    bool registerSegment(const SegmentInfo& info);

    // Marks one document deleted. Visible to new snapshots immediately;
    // durable after the next WAL flush. Returns false if the segment is
    // unknown (already merged away).
    bool deleteDocument(uint64_t segment_id, uint32_t doc);

    // Batched variant: one lock/WAL record for many docs. Returns the number
    // of marks applied to a live segment.
    uint64_t deleteDocuments(uint64_t segment_id, std::span<const uint32_t> docs);

    // Atomically replaces old_ids with new_segment. The MERGE record is the
    // single linearization point: a recovered directory never exposes the old
    // and the merged segment at the same time. new_deleted_docs carries any
    // deletions that apply inside the merged segment (usually empty when the
    // merge drops deleted documents).
    bool mergeSegments(std::span<const uint64_t> old_ids,
                       const SegmentInfo& new_segment,
                       std::span<const uint32_t> new_deleted_docs = {});

    // Forces every buffered mutation to disk. Returns the durable LSN.
    uint64_t flush();

    // Writes a manifest snapshot, rotates the WAL and garbage collects files
    // that no reachable state references. Returns the manifest generation.
    uint64_t checkpoint();

    // Consistent snapshot for search threads.
    std::shared_ptr<const Snapshot> snapshot() const;

    uint64_t currentLsn() const noexcept;
    uint64_t durableLsn() const noexcept;

    // Path helpers. Data files written through these names are eligible for
    // library-managed garbage collection.
    std::string segmentFilePath(uint64_t segment_id, std::string_view suffix) const;
    std::string tempFilePath(std::string_view suffix) const;

    // fsyncs one file, throwing Error on failure.
    static void fsyncFile(const std::string& path);

private:
    SegmentDirectory() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace segdir
