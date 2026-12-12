#include "segdir/segdir.hpp"
#include "test_util.hpp"

#include <thread>

using namespace segdir;

// Helper that writes a valid segment data file directly inside the dir.
static SegmentInfo newSegment(SegmentDirectory& sd, uint64_t id,
                              uint64_t docs) {
    SegmentInfo info;
    info.id = id;
    info.name = "seg" + std::to_string(id);
    info.doc_count = docs;
    info.payload = {7, 8, 9};
    const std::string path = sd.segmentFilePath(id, "data");
    FILE* f = std::fopen(path.c_str(), "wb");
    std::fwrite("payload", 1, 7, f);
    std::fclose(f);
    info.files.push_back("seg-" + std::to_string(id) + "_data");
    return info;
}

static Options fastOpts() {
    Options o;
    o.group_commit = false;
    return o;
}

TEST(basic_register_and_snapshot) {
    const std::string dir = uniqueDir("basic");
    std::error_code ec;
    auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
    CHECK(sd && !ec);

    const uint64_t id = sd->allocateSegmentId();
    CHECK_EQ(id, 1u);
    CHECK(sd->registerSegment(newSegment(*sd, id, 100)));

    auto snap = sd->snapshot();
    CHECK_EQ(snap->segments().size(), 1u);
    CHECK_EQ(snap->segments().front().docCount(), 100u);
}

TEST(deletes_persist_across_reopen) {
    const std::string dir = uniqueDir("del");
    std::error_code ec;
    uint64_t id;
    {
        auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
        CHECK(sd);
        id = sd->allocateSegmentId();
        CHECK(sd->registerSegment(newSegment(*sd, id, 64)));
        for (uint32_t d = 0; d < 10; ++d)
            CHECK(sd->deleteDocument(id, d));
        // Out-of-range docs are rejected.
        CHECK(!sd->deleteDocument(id, 1000));
        CHECK_EQ(sd->flush(), sd->currentLsn());
    }
    {
        auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
        CHECK(sd);
        auto snap = sd->snapshot();
        const SegmentView* v = snap->find(id);
        CHECK(v);
        CHECK_EQ(v->deletedCount(), 10u);
        for (uint32_t d = 0; d < 10; ++d) CHECK(v->isDeleted(d));
        CHECK(!v->isDeleted(10));
    }
}

TEST(merge_is_atomic_across_reopen) {
    const std::string dir = uniqueDir("merge");
    std::error_code ec;
    uint64_t a, b, merged;
    {
        auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
        a = sd->allocateSegmentId();
        b = sd->allocateSegmentId();
        CHECK(sd->registerSegment(newSegment(*sd, a, 10)));
        CHECK(sd->registerSegment(newSegment(*sd, b, 20)));
        CHECK(sd->deleteDocument(a, 0));

        merged = sd->allocateSegmentId();
        const uint64_t ids[2] = {a, b};
        CHECK(sd->mergeSegments(ids, newSegment(*sd, merged, 29)));

        auto snap = sd->snapshot();
        CHECK_EQ(snap->segments().size(), 1u);
        CHECK_EQ(snap->segments().front().id(), merged);
        CHECK(!snap->find(a));
        CHECK(!snap->find(b));
        sd->flush();
    }
    {
        auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
        CHECK(sd);
        auto snap = sd->snapshot();
        CHECK_EQ(snap->segments().size(), 1u);
        CHECK_EQ(snap->segments().front().id(), merged);
        CHECK_EQ(snap->segments().front().docCount(), 29u);
    }
}

TEST(checkpoint_compacts_and_gcs) {
    const std::string dir = uniqueDir("cp");
    std::error_code ec;
    {
        auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
        for (int i = 0; i < 5; ++i) {
            const uint64_t id = sd->allocateSegmentId();
            CHECK(sd->registerSegment(newSegment(*sd, id, 4)));
            CHECK(sd->deleteDocument(id, 0));
        }
        sd->checkpoint();
        const auto files = detailList(dir);
        bool has_manifest = false, has_wal = false;
        for (const auto& f : files) {
            if (f.rfind("manifest-", 0) == 0) has_manifest = true;
            if (f.rfind("wal-", 0) == 0) has_wal = true;
        }
        CHECK(has_manifest);
        CHECK(has_wal); // fresh active wal exists
    }
    {
        auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
        CHECK(sd);
        auto snap = sd->snapshot();
        CHECK_EQ(snap->segments().size(), 5u);
        for (const auto& v : snap->segments())
            CHECK_EQ(v.deletedCount(), 1u);
    }
}

TEST(concurrent_deletes_are_complete) {
    const std::string dir = uniqueDir("conc");
    std::error_code ec;
    constexpr uint32_t kDocs = 20000;
    constexpr int kThreads = 8;
    uint64_t id;
    auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
    CHECK(sd);
    id = sd->allocateSegmentId();
    CHECK(sd->registerSegment(newSegment(*sd, id, kDocs)));

    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            for (uint32_t d = t; d < kDocs; d += kThreads)
                sd->deleteDocument(id, d);
        });
    }
    for (auto& th : workers) th.join();
    sd->flush();

    auto snap = sd->snapshot();
    const SegmentView* v = snap->find(id);
    CHECK(v);
    CHECK_EQ(v->deletedCount(), uint64_t(kDocs));
    for (uint32_t d = 0; d < kDocs; ++d) CHECK(v->isDeleted(d));
}

TEST(delete_after_merge_and_carried_bitmap) {
    const std::string dir = uniqueDir("postmerge");
    std::error_code ec;
    uint64_t a, b, merged;
    {
        auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
        a = sd->allocateSegmentId();
        b = sd->allocateSegmentId();
        CHECK(sd->registerSegment(newSegment(*sd, a, 16)));
        CHECK(sd->registerSegment(newSegment(*sd, b, 16)));

        merged = sd->allocateSegmentId();
        const uint64_t old[2] = {a, b};
        const uint32_t carried[3] = {0, 1, 2};
        CHECK(sd->mergeSegments(old, newSegment(*sd, merged, 30),
                                carried));

        // Old segment ids are gone: deletes against them are safe no-ops.
        CHECK(!sd->deleteDocument(a, 0));
        CHECK(!sd->deleteDocument(b, 5));

        auto snap = sd->snapshot();
        const SegmentView* v = snap->find(merged);
        CHECK(v);
        CHECK_EQ(v->deletedCount(), 3u);
        for (uint32_t d : carried) CHECK(v->isDeleted(d));
        CHECK(!v->isDeleted(3));
        sd->flush();
    }
    {
        auto sd = SegmentDirectory::open(dir, fastOpts(), ec);
        auto snap = sd->snapshot();
        CHECK_EQ(snap->segments().size(), 1u);
        const SegmentView* v = snap->find(merged);
        CHECK(v);
        CHECK_EQ(v->deletedCount(), 3u);
        CHECK(v->isDeleted(0) && v->isDeleted(1) && v->isDeleted(2));
    }
}

int main() {
    for (const auto& t : registry()) {
        std::printf("[ RUN  ] %s\n", t.name);
        t.fn();
        std::printf("[ PASS ] %s\n", t.name);
    }
    std::printf("All %zu tests passed\n", registry().size());
    return 0;
}
