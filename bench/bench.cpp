#include "segdir/segdir.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#include <unistd.h>
#endif

using namespace segdir;
using clock_ = std::chrono::steady_clock;

static void pinToCpu0() {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    ::sched_setaffinity(0, sizeof(set), &set);
#endif
}

static std::string benchDir() {
    const char* base = std::getenv("TMPDIR");
    std::string root = base ? base : "/tmp";
    return root + "/segdir-bench-" +
           std::to_string(static_cast<long long>(
               clock_::now().time_since_epoch().count()));
}

static void writeDataFile(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "wb");
    char buf[512];
    std::fwrite(buf, 1, sizeof(buf), f);
    std::fclose(f);
}

static double rate(uint64_t ops,
                   std::chrono::steady_clock::duration elapsed) {
    const double sec =
        std::chrono::duration_cast<std::chrono::duration<double>>(elapsed)
            .count();
    return static_cast<double>(ops) / sec;
}

// deleteDocument on a fixed live segment: the hottest path.
static void benchDeletes(SegmentDirectory& sd, uint64_t id, uint64_t docs,
                         uint64_t iterations) {
    const auto start = clock_::now();
    uint64_t applied = 0;
    for (uint64_t i = 0; i < iterations; ++i)
        applied += sd.deleteDocument(id,
                                     static_cast<uint32_t>(i % docs));
    const auto elapsed = clock_::now() - start;
    std::printf("  deleteDocument   : %12.0f ops/s (%llu applied)\n",
                rate(iterations, elapsed),
                static_cast<unsigned long long>(applied));
}

// Register/delete loop. Each segment's data file is created first, exactly as
// an engine must before publishing a segment. Pure metadata throughput (no
// data IO) is represented by the delete and snapshot numbers above.
static void benchMixed(SegmentDirectory& sd, uint64_t iterations,
                       uint32_t docs_per_seg) {
    const auto start = clock_::now();
    for (uint64_t i = 0; i < iterations; ++i) {
        const uint64_t id = sd.allocateSegmentId();
        SegmentInfo info;
        info.id = id;
        info.name = "seg" + std::to_string(id);
        info.doc_count = docs_per_seg;
        info.files.push_back("seg-" + std::to_string(id) + "_data");
        writeDataFile(sd.segmentFilePath(id, "data"));
        sd.registerSegment(info);
        sd.deleteDocument(id, static_cast<uint32_t>(i % docs_per_seg));
        if (i % 256 == 0) sd.snapshot();
    }
    const auto elapsed = clock_::now() - start;
    const uint64_t ops = iterations * 3;
    std::printf("  mixed alloc+reg+del: %11.0f ops/s (incl. data file IO)\n",
                rate(ops, elapsed));
}

// Physical cost of creating + fsyncing a segment data file, reported
// separately so disk-barrier cost stays distinguishable from metadata cost.
static void benchDataFileCost(SegmentDirectory& sd, uint64_t iterations) {
    const auto start = clock_::now();
    for (uint64_t i = 0; i < iterations; ++i) {
        const std::string path = sd.tempFilePath("iocost");
        writeDataFile(path);
        SegmentDirectory::fsyncFile(path);
        std::remove(path.c_str());
    }
    const auto elapsed = clock_::now() - start;
    std::printf("  data file create+fsync: %8.0f files/s (physical IO)\n",
                rate(iterations, elapsed));
}

static void benchSnapshots(SegmentDirectory& sd, uint64_t iterations) {
    const auto start = clock_::now();
    for (uint64_t i = 0; i < iterations; ++i) {
        if (sd.snapshot()->segments().empty()) return;
    }
    const auto elapsed = clock_::now() - start;
    std::printf("  snapshot acquire : %12.0f ops/s\n",
                rate(iterations, elapsed));
}

int main(int argc, char** argv) {
    pinToCpu0();
    const bool durable = argc > 1 && std::string(argv[1]) == "durable";
    const uint64_t kDeletes = 2'000'000;
    const uint64_t kMixed = 200'000;
    const uint64_t kSnaps = 2'000'000;

    Options opts;
    if (durable) {
        // Real durability: group-commit fsync every 10 ms.
        opts.group_commit = true;
        opts.group_commit_interval_ms = 10;
        std::printf("Mode: durable (10 ms group commit, fsync on)\n");
    } else {
        // Measures the lock + WAL-append + atomic bitmap fast path with
        // physical fsync disabled (same code path, minus the disk barrier).
        opts.group_commit = false;
        opts.sync_wal = false;
        opts.sync_data_files = false;
        opts.sync_directory = false;
        std::printf("Mode: no-sync fast path (crash-safe code, no fsync)\n");
    }

    const std::string dir = benchDir();
    std::error_code ec;
    if (!durable) opts.batch_structural_writes = true;
    auto sd = SegmentDirectory::open(dir, opts, ec);
    if (!sd) {
        std::fprintf(stderr, "open failed\n");
        return 1;
    }

    constexpr uint32_t kHotDocs = 1u << 20;
    const uint64_t id = sd->allocateSegmentId();
    {
        SegmentInfo info;
        info.id = id;
        info.name = "hot";
        info.doc_count = kHotDocs;
        info.files.push_back("seg-" + std::to_string(id) + "_data");
        writeDataFile(sd->segmentFilePath(id, "data"));
        sd->registerSegment(info);
    }

    std::printf("Single-core (cpu0 pinned) results:\n");
    benchDeletes(*sd, id, kHotDocs, kDeletes);
    benchSnapshots(*sd, kSnaps);
    benchMixed(*sd, durable ? 20'000 : kMixed, 64);
    if (durable) benchDataFileCost(*sd, 2000);
    sd->flush();
    std::printf("Final LSN: current=%llu durable=%llu\n",
                static_cast<unsigned long long>(sd->currentLsn()),
                static_cast<unsigned long long>(sd->durableLsn()));
    return 0;
}
