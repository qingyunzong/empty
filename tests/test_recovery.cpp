#include "segdir/segdir.hpp"
#include "test_util.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace segdir;

static Options noGroupCommit() {
    Options o;
    o.group_commit = false;
    return o;
}

static SegmentInfo newSegment(SegmentDirectory& sd, uint64_t id,
                              uint64_t docs) {
    SegmentInfo info;
    info.id = id;
    info.name = "seg" + std::to_string(id);
    info.doc_count = docs;
    const std::string path = sd.segmentFilePath(id, "data");
    FILE* f = std::fopen(path.c_str(), "wb");
    std::fwrite("data", 1, 4, f);
    std::fclose(f);
    info.files.push_back("seg-" + std::to_string(id) + "_data");
    return info;
}

TEST(torn_wal_tail_is_discarded) {
    const std::string dir = uniqueDir("torn");
    std::error_code ec;
    uint64_t id;
    {
        auto sd = SegmentDirectory::open(dir, noGroupCommit(), ec);
        id = sd->allocateSegmentId();
        CHECK(sd->registerSegment(newSegment(*sd, id, 32)));
        CHECK(sd->deleteDocument(id, 1));
        sd->flush();
    }

    // Append garbage / a partial frame to the active WAL, simulating a
    // crash mid-write.
    auto files = detailList(dir);
    std::string wal;
    for (const auto& f : files)
        if (f.rfind("wal-", 0) == 0) wal = dir + "/" + f;
    CHECK(!wal.empty());
    const int fd = ::open(wal.c_str(), O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    static const char junk[] = "SDL1garbage!!";
    const ssize_t n = ::write(fd, junk, sizeof(junk) - 1);
    CHECK(n == static_cast<ssize_t>(sizeof(junk) - 1));
    ::close(fd);

    {
        auto sd = SegmentDirectory::open(dir, noGroupCommit(), ec);
        CHECK(sd);
        auto snap = sd->snapshot();
        const SegmentView* v = snap->find(id);
        CHECK(v);
        CHECK(v->isDeleted(1));
        CHECK(!v->isDeleted(2));
    }

    // The library must still append and flush after repairing the tail.
    {
        auto sd = SegmentDirectory::open(dir, noGroupCommit(), ec);
        CHECK(sd);
        CHECK(sd->deleteDocument(id, 2));
        sd->flush();
    }
    {
        auto sd = SegmentDirectory::open(dir, noGroupCommit(), ec);
        CHECK(sd);
        CHECK(sd->snapshot()->find(id)->isDeleted(2));
    }
}

TEST(corrupt_manifest_falls_back_to_older) {
    const std::string dir = uniqueDir("manifest");
    std::error_code ec;
    {
        auto sd = SegmentDirectory::open(dir, noGroupCommit(), ec);
        const uint64_t a = sd->allocateSegmentId();
        CHECK(sd->registerSegment(newSegment(*sd, a, 8)));
        const uint64_t b = sd->allocateSegmentId();
        CHECK(sd->registerSegment(newSegment(*sd, b, 8)));
        sd->checkpoint();
        // A second checkpoint keeps the previous 2-segment manifest as the
        // retained fallback.
        sd->checkpoint();
    }
    // Corrupt the newest manifest mid-file: recovery must fall back to the
    // retained older manifest without losing either segment.
    auto files = detailList(dir);
    std::sort(files.begin(), files.end());
    std::string newest;
    for (const auto& f : files)
        if (f.rfind("manifest-", 0) == 0) newest = dir + "/" + f;
    CHECK(!newest.empty());
    const int fd = ::open(newest.c_str(), O_WRONLY | O_TRUNC);
    CHECK(fd >= 0);
    CHECK(::write(fd, "abc", 3) == 3);
    ::close(fd);

    auto sd = SegmentDirectory::open(dir, noGroupCommit(), ec);
    CHECK(sd);
    CHECK_EQ(sd->snapshot()->segments().size(), 2u);
    // Recovery must have quarantined the bad manifest and kept functioning.
    CHECK(sd->deleteDocument(sd->snapshot()->segments().front().id(), 0));
    sd->flush();
}

TEST(hard_kill_recovery_keeps_bitmaps_consistent) {
    const std::string dir = uniqueDir("kill");
    const pid_t pid = ::fork();
    if (pid == 0) {
        // Child: churn until killed.
        std::error_code ec;
        Options o;
        o.group_commit = true;
        o.group_commit_interval_ms = 5;
        auto sd = SegmentDirectory::open(dir, o, ec);
        if (!sd) _exit(2);
        uint64_t counter = 0;
        for (;;) {
            const uint64_t id = sd->allocateSegmentId();
            SegmentInfo info;
            info.id = id;
            info.name = "s" + std::to_string(id);
            info.doc_count = 64;
            const std::string path = sd->segmentFilePath(id, "data");
            FILE* f = std::fopen(path.c_str(), "wb");
            std::fwrite("x", 1, 1, f);
            std::fclose(f);
            info.files.push_back("seg-" + std::to_string(id) + "_data");
            sd->registerSegment(info);
            for (uint32_t d = 0; d < 32; ++d)
                sd->deleteDocument(id, d);
            if ((counter++ % 4) == 0) sd->checkpoint();
        }
    }

    CHECK(pid > 0);
    struct timespec ts {0, 300 * 1000 * 1000};
    nanosleep(&ts, nullptr);
    ::kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);

    std::error_code ec;
    auto sd = SegmentDirectory::open(dir, noGroupCommit(), ec);
    CHECK(sd);
    auto snap = sd->snapshot();
    for (const SegmentView& v : snap->segments()) {
        // Every visible segment must reference an existing data file.
        for (const auto& f : v.info().files) {
            const std::string p = dir + "/" + f;
            CHECK(::access(p.c_str(), F_OK) == 0);
        }
        // No duplicates.
        uint64_t same = 0;
        for (const auto& o : snap->segments())
            if (o.id() == v.id()) ++same;
        CHECK_EQ(same, 1u);
        // A 64-doc segment either has 32 deletes (full register+delete made
        // it through) or 0 (only the register). Never a partial 1..31.
        CHECK(v.deletedCount() == 0 || v.deletedCount() == 32);
    }
}

int main() {
    for (const auto& t : registry()) {
        std::printf("[ RUN  ] %s\n", t.name);
        t.fn();
        std::printf("[ PASS ] %s\n", t.name);
    }
    std::printf("All %zu recovery tests passed\n", registry().size());
    return 0;
}
