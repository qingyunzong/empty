#include "segdir/segdir.hpp"
#include "test_util.hpp"

#include <atomic>
#include <cstdio>
#include <set>
#include <thread>
#include <unistd.h>

using namespace segdir;

static SegmentInfo newSegment(SegmentDirectory& sd, uint64_t id,
                              uint64_t docs) {
    SegmentInfo info;
    info.id = id;
    info.name = "seg" + std::to_string(id);
    info.doc_count = docs;
    const std::string path = sd.segmentFilePath(id, "data");
    FILE* f = std::fopen(path.c_str(), "wb");
    std::fwrite("d", 1, 1, f);
    std::fclose(f);
    info.files.push_back("seg-" + std::to_string(id) + "_data");
    return info;
}

TEST(concurrent_register_delete_merge) {
    const std::string dir = uniqueDir("stress");
    std::error_code ec;
    Options o;
    o.group_commit = true;
    o.group_commit_interval_ms = 2;
    auto sd = SegmentDirectory::open(dir, o, ec);
    CHECK(sd);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> merged_count{0};

    // Merger thread: repeatedly snapshot, merge two small segments.
    std::thread merger([&] {
        while (!stop.load()) {
            auto snap = sd->snapshot();
            if (snap->segments().size() < 2) {
                std::this_thread::yield();
                continue;
            }
            const uint64_t a = snap->segments()[0].id();
            const uint64_t b = snap->segments()[1].id();
            const uint64_t fresh_id = sd->allocateSegmentId();
            const uint64_t old[2] = {a, b};
            SegmentInfo info = newSegment(*sd, fresh_id, 8);
            if (sd->mergeSegments(old, info))
                merged_count.fetch_add(1);
        }
    });

    // Writer threads: register segments and delete docs concurrently.
    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&, t] {
            for (int i = 0; i < 200; ++i) {
                const uint64_t id = sd->allocateSegmentId();
                sd->registerSegment(newSegment(*sd, id, 8));
                for (uint32_t d = 0; d < 4; ++d)
                    sd->deleteDocument(id, (d + t) % 8);
            }
        });
    }
    for (auto& th : writers) th.join();
    stop.store(true);
    merger.join();
    sd->flush();

    // Invariant: every visible segment's files exist, ids unique.
    auto snap = sd->snapshot();
    std::set<uint64_t> ids;
    for (const SegmentView& v : snap->segments()) {
        CHECK(ids.insert(v.id()).second);
        for (const auto& f : v.info().files)
            CHECK(::access((dir + "/" + f).c_str(), F_OK) == 0);
    }

    // Reopen: identical observable state.
    auto sd2 = SegmentDirectory::open(dir, o, ec);
    CHECK(sd2);
    auto snap2 = sd2->snapshot();
    CHECK_EQ(snap->segments().size(), snap2->segments().size());
    for (const SegmentView& v : snap2->segments()) {
        const SegmentView* before = snap->find(v.id());
        CHECK(before);
        CHECK_EQ(before->deletedCount(), v.deletedCount());
    }
}

int main() {
    for (const auto& t : registry()) {
        std::printf("[ RUN  ] %s\n", t.name);
        t.fn();
        std::printf("[ PASS ] %s\n", t.name);
    }
    std::printf("All %zu stress tests passed\n", registry().size());
    return 0;
}
