#include "segdir_internal.hpp"
#include "manifest.hpp"
#include "wal.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <set>
#include <shared_mutex>
#include <thread>

#include <sys/stat.h>
#include <unistd.h>

namespace segdir {

using namespace detail;

bool SegmentView::isDeleted(uint32_t doc) const noexcept {
    return state_ && state_->isDeleted(doc);
}

uint64_t SegmentView::deletedCount() const noexcept {
    return state_ ? state_->deletedCount() : 0;
}

const SegmentView* Snapshot::find(uint64_t segment_id) const noexcept {
    for (const auto& s : segments_)
        if (s.id() == segment_id) return &s;
    return nullptr;
}

namespace detail {

static void encodeAlloc(Writer& w, uint64_t id, uint64_t lsn) {
    w.u8(kAlloc);
    w.u64(lsn);
    w.u64(id);
}

static void encodeRegister(Writer& w, const SegmentInfo& info,
                           uint64_t lsn) {
    w.u8(kRegister);
    w.u64(lsn);
    w.u64(info.id);
    w.str(info.name);
    w.u64(info.doc_count);
    w.bytes(std::span<const uint8_t>(info.payload));
    w.u32(static_cast<uint32_t>(info.files.size()));
    for (const auto& f : info.files) w.str(f);
}

static SegmentInfo decodeSegmentInfo(Reader& r) {
    SegmentInfo info;
    info.id = r.u64();
    info.name = std::string(r.str());
    info.doc_count = r.u64();
    auto payload = r.bytes();
    info.payload.assign(payload.begin(), payload.end());
    const uint32_t nfiles = r.u32();
    info.files.reserve(nfiles);
    for (uint32_t i = 0; i < nfiles; ++i)
        info.files.emplace_back(r.str());
    return info;
}

static void encodeMerge(
    Writer& w, std::span<const uint64_t> old_ids,
    const SegmentInfo& fresh, std::span<const uint32_t> fresh_deletes,
    uint64_t lsn) {
    w.u8(kMerge);
    w.u64(lsn);
    w.u32(static_cast<uint32_t>(old_ids.size()));
    for (uint64_t id : old_ids) w.u64(id);
    w.u64(fresh.id);
    w.str(fresh.name);
    w.u64(fresh.doc_count);
    w.bytes(std::span<const uint8_t>(fresh.payload));
    w.u32(static_cast<uint32_t>(fresh.files.size()));
    for (const auto& f : fresh.files) w.str(f);
    w.u32(static_cast<uint32_t>(fresh_deletes.size()));
    for (uint32_t d : fresh_deletes) w.u32(d);
}

} // namespace detail

struct SegmentDirectory::Impl {
    std::string dir;
    Options opts;

    // Single linearization point for every structural/durable mutation.
    mutable std::shared_mutex mutex_;
    std::map<uint64_t, std::shared_ptr<SegmentState>> segments;

    uint64_t next_id = 1;
    uint64_t current_lsn = 0;
    uint64_t durable_lsn = 0;

    std::unique_ptr<Wal> wal;
    uint64_t base_wal_seq = 0;
    uint64_t manifest_generation = 0;

    std::thread committer;
    std::atomic<bool> stopping{false};
    std::condition_variable_any cv;
    bool dirty = false;
    // Reused across mutations to avoid per-operation heap allocation.
    Writer scratch;

    static bool endsWithTmp(std::string_view name) {
        return name.size() >= kTmpSuffix.size() &&
               name.compare(name.size() - kTmpSuffix.size(),
                            kTmpSuffix.size(), kTmpSuffix) == 0;
    }

    void validateFiles(const SegmentInfo& info) const {
        const std::string prefix = "seg-" + std::to_string(info.id) + "_";
        for (const auto& f : info.files) {
            if (f.find('/') != std::string::npos ||
                f.rfind(prefix, 0) != 0)
                throw Error(std::make_error_code(std::errc::invalid_argument),
                            "segment file must use prefix " + prefix +
                                " and a relative name: " + f);
        }
    }

    void syncSegmentFiles(const SegmentInfo& info) const {
        if (opts.sync_data_files)
            for (const auto& f : info.files)
                fsyncPath(joinPath(dir, f));
        if (opts.sync_directory) fsyncDirectory(dir);
    }

    std::shared_ptr<SegmentState> findLocked(uint64_t id) const {
        auto it = segments.find(id);
        return it == segments.end() ? nullptr : it->second;
    }

    // Structural records (alloc/register/merge) are fsynced immediately by
    // default. With batch_structural_writes they ride the group-commit loop.
    void commitStructuralLocked() {
        if (opts.batch_structural_writes && opts.group_commit) {
            dirty = true;
            maybeRotateLocked();
            return;
        }
        wal->flush(opts.sync_wal);
        durable_lsn = current_lsn;
        dirty = false;
        cv.notify_all();
        maybeRotateLocked();
    }

    void applyRecord(std::span<const uint8_t> payload) {
        Reader r(payload);
        const RecordType type = static_cast<RecordType>(r.u8());
        const uint64_t lsn = r.u64();
        current_lsn = std::max(current_lsn, lsn);

        switch (type) {
        case kAlloc:
            next_id = std::max(next_id, r.u64() + 1);
            break;
        case kRegister: {
            SegmentInfo info = decodeSegmentInfo(r);
            next_id = std::max(next_id, info.id + 1);
            if (!segments.count(info.id))
                segments.emplace(info.id,
                                 std::make_shared<SegmentState>(info));
            break;
        }
        case kDelete: {
            const uint64_t id = r.u64();
            const uint32_t n = r.u32();
            if (auto st = findLocked(id))
                for (uint32_t i = 0; i < n; ++i) st->markDeleted(r.u32());
            else
                for (uint32_t i = 0; i < n; ++i) (void)r.u32();
            break;
        }
        case kMerge: {
            const uint32_t nold = r.u32();
            std::vector<uint64_t> old_ids(nold);
            for (uint32_t i = 0; i < nold; ++i) old_ids[i] = r.u64();
            SegmentInfo fresh = decodeSegmentInfo(r);
            const uint32_t ndel = r.u32();
            next_id = std::max(next_id, fresh.id + 1);

            auto fresh_state = std::make_shared<SegmentState>(fresh);
            for (uint32_t i = 0; i < ndel; ++i)
                fresh_state->markDeleted(r.u32());
            for (uint64_t id : old_ids) segments.erase(id);
            segments[fresh.id] = std::move(fresh_state);
            break;
        }
        default:
            throw Error(std::make_error_code(std::errc::protocol_error),
                        "unknown WAL record type");
        }
    }

    Manifest buildManifestLocked(uint64_t base_wal) const {
        Manifest m;
        m.generation = manifest_generation + 1;
        m.base_wal_seq = base_wal;
        m.next_segment_id = next_id;
        m.next_lsn = current_lsn + 1;
        m.segments.reserve(segments.size());
        for (const auto& [id, st] : segments) {
            ManifestSegment ms;
            ms.info = st->info;
            ms.bitmap = st->bitmapBytes();
            ms.deleted_count = st->deletedCount();
            m.segments.push_back(std::move(ms));
        }
        return m;
    }

    void loadManifestLocked(const Manifest& m) {
        manifest_generation = std::max(manifest_generation, m.generation);
        base_wal_seq = m.base_wal_seq;
        next_id = std::max(next_id, m.next_segment_id);
        current_lsn = std::max(current_lsn, m.next_lsn - 1);
        for (const auto& ms : m.segments) {
            auto st = std::make_shared<SegmentState>(ms.info);
            st->loadBitmap(ms.bitmap);
            segments[ms.info.id] = std::move(st);
        }
    }

    // Garbage collect everything not reachable from the newest two
    // manifests, the live segment set, or retained WAL generations.
    void garbageCollectLocked(uint64_t active_wal_seq) {
        std::set<std::string> keep;
        for (const auto& [id, st] : segments)
            for (const auto& f : st->info.files) keep.insert(f);
        if (manifest_generation > 0)
            keep.insert(manifestFileName(manifest_generation));
        if (manifest_generation > 1)
            keep.insert(manifestFileName(manifest_generation - 1));

        for (const auto& fname : listFiles(dir)) {
            const bool is_wal = fname.rfind(kWalPrefix, 0) == 0;
            const bool is_manifest =
                fname.rfind(kManifestPrefix, 0) == 0;
            const bool is_seg = fname.rfind(kSegmentPrefix, 0) == 0;

            if (endsWithTmp(fname)) {
                removeFile(joinPath(dir, fname));
                continue;
            }
            if (is_wal) {
                const uint64_t seq =
                    std::stoull(fname.substr(kWalPrefix.size()));
                if (seq >= base_wal_seq || seq == active_wal_seq)
                    keep.insert(fname);
            }
            if (keep.count(fname)) continue;
            if (is_wal || is_manifest || is_seg)
                removeFile(joinPath(dir, fname));
        }
        if (opts.sync_directory) fsyncDirectory(dir);
    }

    static std::unique_ptr<Impl> create(const std::string& path,
                                        const Options& options,
                                        std::error_code& ec) {
        auto self = std::make_unique<Impl>();
        self->dir = path;
        self->opts = options;

        try {
            if (::mkdir(path.c_str(), 0755) != 0 && errno != EEXIST)
                throw Error(std::error_code(errno, std::generic_category()),
                            "mkdir failed: " + path);

            for (const auto& fname : listFiles(path))
                if (endsWithTmp(fname))
                    removeFile(joinPath(path, fname));

            const uint64_t gen = findLatestManifest(path);
            if (gen != 0)
                self->loadManifestLocked(decodeManifest(
                    readWholeFile(joinPath(path, manifestFileName(gen)))));

            const uint64_t highest_wal = Wal::repairTornTails(path);
            Wal::replay(path, [&](uint64_t seq,
                                  std::span<const uint8_t> rec) {
                if (seq < self->base_wal_seq) return;
                self->applyRecord(rec);
            });

            const uint64_t active_seq =
                highest_wal == 0 ? self->base_wal_seq : highest_wal;
            self->wal = std::make_unique<Wal>(
                path, active_seq, options.sync_directory);
            self->durable_lsn = self->current_lsn;

            if (options.group_commit) self->startCommitter();
            return self;
        } catch (const Error& e) {
            ec = e.code();
            return nullptr;
        }
    }

    void startCommitter() {
        committer = std::thread([this] {
            const auto interval =
                std::chrono::milliseconds(opts.group_commit_interval_ms);
            std::unique_lock<std::shared_mutex> lock(mutex_);
            while (!stopping.load()) {
                cv.wait_for(lock, interval,
                            [&] { return stopping.load() || dirty; });
                if (stopping.load()) break;
                if (!dirty) continue;
                try {
                    wal->flush(opts.sync_wal);
                    durable_lsn = current_lsn;
                    dirty = false;
                    cv.notify_all();
                    maybeRotateLocked();
                } catch (...) {
                    break;
                }
            }
        });
    }

    void maybeRotateLocked() {
        if (wal->bytes() < opts.wal_rotate_bytes) return;
        doCheckpointLocked();
    }

    uint64_t doCheckpointLocked() {
        wal->flush(opts.sync_wal);
        durable_lsn = current_lsn;

        const uint64_t new_seq = wal->sequence() + 1;
        wal->rotate(new_seq);

        base_wal_seq = new_seq;
        Manifest m = buildManifestLocked(new_seq);
        writeManifestAtomic(dir, m, opts.sync_directory);
        manifest_generation = m.generation;

        garbageCollectLocked(new_seq);
        dirty = false;
        cv.notify_all();
        return manifest_generation;
    }

    uint64_t allocateId() {
        std::unique_lock lock(mutex_);
        const uint64_t id = next_id++;
        const uint64_t lsn = ++current_lsn;
        scratch.reset();
        encodeAlloc(scratch, id, lsn);
        wal->append(scratch.data());
        commitStructuralLocked();
        return id;
    }

    bool registerSegment(const SegmentInfo& info) {
        validateFiles(info);
        syncSegmentFiles(info);

        std::unique_lock lock(mutex_);
        if (segments.count(info.id)) return false;
        if (info.id >= next_id) next_id = info.id + 1;
        const uint64_t lsn = ++current_lsn;
        scratch.reset();
        encodeRegister(scratch, info, lsn);
        wal->append(scratch.data());
        commitStructuralLocked();
        segments.emplace(info.id, std::make_shared<SegmentState>(info));
        return true;
    }

    uint64_t deleteDocuments(uint64_t id, std::span<const uint32_t> docs) {
        if (docs.empty()) return 0;
        std::unique_lock lock(mutex_);
        auto st = findLocked(id);
        if (!st) return 0;

        if (docs.size() == 1) {
            const uint32_t doc = docs[0];
            if (doc >= st->info.doc_count || !st->markDeleted(doc))
                return 0;
            const uint64_t lsn = ++current_lsn;
            scratch.reset();
            scratch.u8(kDelete);
            scratch.u64(lsn);
            scratch.u64(id);
            scratch.u32(1);
            scratch.u32(doc);
            wal->append(scratch.data());
            dirty = true;
            maybeRotateLocked();
            return 1;
        }

        uint64_t applied = 0;
        for (uint32_t doc : docs)
            if (doc < st->info.doc_count && st->markDeleted(doc))
                ++applied;
        if (applied == 0) return 0;

        const uint64_t lsn = ++current_lsn;
        scratch.reset();
        scratch.u8(kDelete);
        scratch.u64(lsn);
        scratch.u64(id);
        scratch.u32(static_cast<uint32_t>(docs.size()));
        for (uint32_t d : docs) scratch.u32(d);
        wal->append(scratch.data());
        dirty = true;
        maybeRotateLocked();
        return applied;
    }

    bool mergeSegments(std::span<const uint64_t> old_ids,
                       const SegmentInfo& fresh,
                       std::span<const uint32_t> fresh_deletes) {
        validateFiles(fresh);
        syncSegmentFiles(fresh);

        std::unique_lock lock(mutex_);
        std::vector<uint64_t> present;
        present.reserve(old_ids.size());
        for (uint64_t id : old_ids)
            if (segments.count(id)) present.push_back(id);
        if (present.empty()) return false;

        if (fresh.id >= next_id) next_id = fresh.id + 1;
        const uint64_t lsn = ++current_lsn;
        scratch.reset();
        encodeMerge(scratch, present, fresh, fresh_deletes, lsn);
        wal->append(scratch.data());
        commitStructuralLocked();

        auto fresh_state = std::make_shared<SegmentState>(fresh);
        for (uint32_t d : fresh_deletes) fresh_state->markDeleted(d);
        for (uint64_t id : present) segments.erase(id);
        segments[fresh.id] = std::move(fresh_state);

        maybeRotateLocked();
        return true;
    }

    uint64_t flush() {
        std::unique_lock lock(mutex_);
        wal->flush(opts.sync_wal);
        durable_lsn = current_lsn;
        dirty = false;
        cv.notify_all();
        return durable_lsn;
    }

    uint64_t checkpoint() {
        std::unique_lock lock(mutex_);
        return doCheckpointLocked();
    }

    std::shared_ptr<Snapshot> makeSnapshot() const {
        std::shared_lock lock(mutex_);
        auto snap = std::make_shared<Snapshot>();
        snap->segments_.reserve(segments.size());
        for (const auto& [id, st] : segments) {
            SegmentView view;
            view.info_ = st->info;
            view.state_ = st;
            snap->segments_.push_back(std::move(view));
        }
        return snap;
    }
};

std::unique_ptr<SegmentDirectory> SegmentDirectory::open(
    const std::string& path, const Options& options, std::error_code& ec) {
    auto engine = Impl::create(path, options, ec);
    if (!engine) return nullptr;
    auto self = std::unique_ptr<SegmentDirectory>(new SegmentDirectory());
    self->impl_ = std::move(engine);
    return self;
}

SegmentDirectory::~SegmentDirectory() {
    if (!impl_) return;
    impl_->stopping.store(true);
    impl_->cv.notify_all();
    if (impl_->committer.joinable()) impl_->committer.join();
    try {
        std::unique_lock lock(impl_->mutex_);
        impl_->wal->flush(impl_->opts.sync_wal);
        impl_->durable_lsn = impl_->current_lsn;
        impl_->wal->close();
    } catch (...) {
        // Best-effort shutdown; a failed fsync surfaces on the next open.
    }
}

uint64_t SegmentDirectory::allocateSegmentId() {
    return impl_->allocateId();
}

bool SegmentDirectory::registerSegment(const SegmentInfo& info) {
    return impl_->registerSegment(info);
}

bool SegmentDirectory::deleteDocument(uint64_t segment_id, uint32_t doc) {
    return impl_->deleteDocuments(segment_id,
                                  std::span<const uint32_t>(&doc, 1)) > 0;
}

uint64_t SegmentDirectory::deleteDocuments(
    uint64_t segment_id, std::span<const uint32_t> docs) {
    return impl_->deleteDocuments(segment_id, docs);
}

bool SegmentDirectory::mergeSegments(
    std::span<const uint64_t> old_ids, const SegmentInfo& new_segment,
    std::span<const uint32_t> new_deleted_docs) {
    return impl_->mergeSegments(old_ids, new_segment, new_deleted_docs);
}

uint64_t SegmentDirectory::flush() { return impl_->flush(); }

uint64_t SegmentDirectory::checkpoint() { return impl_->checkpoint(); }

std::shared_ptr<const Snapshot> SegmentDirectory::snapshot() const {
    return impl_->makeSnapshot();
}

uint64_t SegmentDirectory::currentLsn() const noexcept {
    return impl_->current_lsn;
}

uint64_t SegmentDirectory::durableLsn() const noexcept {
    return impl_->durable_lsn;
}

std::string SegmentDirectory::segmentFilePath(
    uint64_t segment_id, std::string_view suffix) const {
    return detail::joinPath(
        impl_->dir, "seg-" + std::to_string(segment_id) + "_" +
                        std::string(suffix));
}

std::string SegmentDirectory::tempFilePath(std::string_view suffix) const {
    return detail::joinPath(
        impl_->dir, "tmp-" + std::to_string(impl_->current_lsn + 1) + "_" +
                        std::to_string(
                            std::chrono::steady_clock::now()
                                .time_since_epoch()
                                .count()) +
                        "_" + std::string(suffix) +
                        std::string(detail::kTmpSuffix));
}

void SegmentDirectory::fsyncFile(const std::string& path) {
    detail::fsyncPath(path);
}

} // namespace segdir
