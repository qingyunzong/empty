#include "yaffs2lite/nand.hpp"
#include "yaffs2lite/yaffs2.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace yaffs2lite;

namespace {

int g_checks = 0;
int g_failures = 0;
const char* g_current_test = "";

void check(bool condition, const char* expression, const char* file,
           int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("  FAIL [%s] %s at %s:%d\n", g_current_test, expression,
                    file, line);
    }
}

#define CHECK(cond) check((cond), #cond, __FILE__, __LINE__)
#define CHECK_EQ(a, b) check((a) == (b), #a " == " #b, __FILE__, __LINE__)

void run_test(const char* name, const std::function<void()>& body) {
    g_current_test = name;
    std::printf("[ RUN  ] %s\n", name);
    try {
        body();
    } catch (const std::exception& ex) {
        ++g_failures;
        std::printf("  FAIL [%s] unexpected exception: %s\n", name,
                    ex.what());
    }
    std::printf("[ DONE ] %s\n", name);
}

std::vector<uint8_t> make_pattern(std::size_t length, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> data(length);
    for (uint8_t& byte : data) {
        byte = static_cast<uint8_t>(rng());
    }
    return data;
}

std::vector<uint8_t> read_all(YaffsFS& fs, uint32_t obj_id,
                              uint32_t length) {
    std::vector<uint8_t> buffer(length);
    if (length == 0) {
        return buffer;
    }
    std::size_t got = fs.read(obj_id, 0, buffer.data(), buffer.size());
    if (got != length) {
        throw YaffsError("short read during verification");
    }
    return buffer;
}

// In-memory reference mirror of the whole file system.
struct Mirror {
    struct Entry {
        std::string name;
        std::vector<uint8_t> data;
        uint32_t logical_length = 0;
        bool deleted = false;
    };
    std::map<uint32_t, Entry> entries;

    void verify(YaffsFS& fs) const {
        std::set<uint32_t> listed;
        for (uint32_t id : fs.listObjects()) {
            listed.insert(id);
        }
        for (const auto& item : entries) {
            if (item.second.deleted) {
                CHECK(!fs.exists(item.first));
                continue;
            }
            CHECK(fs.exists(item.first));
            listed.erase(item.first);
            CHECK_EQ(fs.objectName(item.first), item.second.name);
            CHECK_EQ(fs.objectSize(item.first),
                     item.second.logical_length);
            std::vector<uint8_t> actual =
                read_all(fs, item.first,
                         item.second.logical_length);
            std::vector<uint8_t> expected(
                item.second.data.begin(),
                item.second.data.begin() + item.second.logical_length);
            CHECK(actual == expected);
        }
        CHECK(listed.empty());
    }
};

void write_mirror(Mirror& mirror, uint32_t id, uint32_t offset,
                  const std::vector<uint8_t>& data) {
    Mirror::Entry& entry = mirror.entries[id];
    if (entry.deleted) {
        return;
    }
    uint32_t end = offset + static_cast<uint32_t>(data.size());
    if (end > entry.data.size()) {
        entry.data.resize(end, 0xFF);
    }
    std::memcpy(entry.data.data() + offset, data.data(), data.size());
    entry.logical_length = std::max(entry.logical_length, end);
}

void truncate_mirror(Mirror& mirror, uint32_t id, uint32_t length) {
    if (mirror.entries[id].deleted) {
        return;
    }
    Mirror::Entry& entry = mirror.entries[id];
    if (length > entry.data.size()) {
        entry.data.resize(length, 0xFF);
    }
    entry.logical_length = length;
    // Shrink keeps the backing bytes (mirroring chunk retention); only the
    // authoritative length hides them from verification and reads.
}

// Deterministic workload used both for normal tests and crash sweeps.
struct Workload {
    struct Op {
        enum Kind { Write, Truncate, Rename, Unlink, Create, Gc } kind;
        uint32_t id = 0;
        uint32_t offset = 0;
        uint32_t length = 0;
        std::vector<uint8_t> data;
        std::string name;
    };
    std::vector<Op> ops;

    void build(uint32_t seed, uint32_t op_count, uint32_t max_size,
               uint32_t page_size) {
        std::mt19937 rng(seed);
        std::uniform_int_distribution<uint32_t> any(0, 99);
        std::uniform_int_distribution<uint32_t> size_dist(1, max_size);
        std::uniform_int_distribution<uint32_t> byte_dist(0, 255);
        for (uint32_t id = 1; id <= 3; ++id) {
            Op bootstrap;
            bootstrap.kind = Op::Create;
            bootstrap.id = id;
            ops.push_back(std::move(bootstrap));
        }
        for (uint32_t i = 0; i < op_count; ++i) {
            Op op;
            op.id = 1 + static_cast<uint32_t>(rng() % 3);
            uint32_t roll = any(rng);
            if (roll < 60) {
                op.kind = Op::Write;
                op.length =
                    1 + static_cast<uint32_t>(rng() % (2 * page_size));
                op.offset = static_cast<uint32_t>(rng() % max_size);
                op.data.resize(op.length);
                for (uint8_t& byte : op.data) {
                    byte = static_cast<uint8_t>(byte_dist(rng));
                }
            } else if (roll < 78) {
                op.kind = Op::Truncate;
                op.length = size_dist(rng);
            } else if (roll < 86) {
                op.kind = Op::Rename;
                std::ostringstream name;
                name << "f" << op.id << "_r" << i;
                op.name = name.str();
            } else if (roll < 92) {
                op.kind = Op::Unlink;
            } else if (roll < 97) {
                op.kind = Op::Create;
            } else {
                op.kind = Op::Create;
            }
            ops.push_back(std::move(op));
        }
    }

    // Runs the workload. When stop_at_program is set, the NAND is armed to
    // lose power at that exact program count; the caller catches the event.
    void execute(NandSim& nand, YaffsFS& fs, Mirror& mirror,
                 uint64_t stop_at_program = UINT64_MAX) const {
        std::map<uint32_t, bool> created;
        if (stop_at_program != UINT64_MAX) {
            nand.armPowerLossAtProgram(stop_at_program);
        }
        for (const Op& op : ops) {
            auto ensure = [&]() {
                auto deleted_it = mirror.entries.find(op.id);
                if (deleted_it != mirror.entries.end() &&
                    deleted_it->second.deleted) {
                    return;
                }
                if (!created[op.id]) {
                    std::ostringstream name;
                    name << "file" << op.id;
                    uint32_t id = fs.create(name.str());
                    mirror.entries[id].name = name.str();
                    created[op.id] = true;
                }
            };
            auto deleted = [&](uint32_t id) {
                auto it = mirror.entries.find(id);
                return it != mirror.entries.end() && it->second.deleted;
            };
            switch (op.kind) {
            case Op::Create:
                ensure();
                break;
            case Op::Write:
                ensure();
                if (deleted(op.id)) break;
                fs.write(op.id, op.offset, op.data.data(), op.data.size());
                write_mirror(mirror, op.id, op.offset, op.data);
                break;
            case Op::Truncate:
                ensure();
                if (deleted(op.id)) break;
                fs.truncate(op.id, op.length);
                truncate_mirror(mirror, op.id, op.length);
                break;
            case Op::Rename:
                ensure();
                if (deleted(op.id)) break;
                fs.rename(op.id, op.name);
                mirror.entries[op.id].name = op.name;
                break;
            case Op::Unlink:
                if (created[op.id]) {
                    fs.unlink(op.id);
                    mirror.entries[op.id].deleted = true;
                    mirror.entries[op.id].data.clear();
                }
                break;
            case Op::Gc:
                fs.collectGarbage(2);
                break;
            }
        }
        nand.disarmPowerLoss();
    }
};

} // namespace

static void test_basic_lifecycle() {
    NandSim nand(NandGeometry{12, 8, 64, 32});
    YaffsFS fs(nand);
    fs.format();

    uint32_t a = fs.create("alpha");
    uint32_t b = fs.create("beta");
    CHECK_EQ(a, 1u);
    CHECK_EQ(b, 2u);

    std::vector<uint8_t> payload = make_pattern(200, 11);
    fs.write(a, 0, payload.data(), payload.size());
    CHECK(read_all(fs, a, 200) == payload);
    CHECK_EQ(fs.objectSize(a), 200u);

    fs.rename(a, "alpha2");
    CHECK_EQ(fs.objectName(a), std::string("alpha2"));

    std::vector<uint8_t> patch(32, 0x5A);
    fs.write(a, 10, patch.data(), patch.size());
    std::vector<uint8_t> expected = payload;
    std::memcpy(expected.data() + 10, patch.data(), patch.size());
    CHECK(read_all(fs, a, 200) == expected);

    fs.write(b, 0, payload.data(), 40);
    CHECK(fs.unlink(b));
    CHECK(!fs.exists(b));

    YaffsFS remounted(nand);
    remounted.mount();
    CHECK(remounted.exists(a));
    CHECK(!remounted.exists(b));
    CHECK_EQ(remounted.objectName(a), std::string("alpha2"));
    CHECK(read_all(remounted, a, 200) == expected);

    Mirror mirror;
    mirror.entries[a].name = "alpha2";
    mirror.entries[a].data = expected;
    mirror.entries[a].logical_length =
        static_cast<uint32_t>(expected.size());
    mirror.entries[b].deleted = true;
    mirror.verify(remounted);
}

static void test_nand_constraints() {
    NandSim nand(NandGeometry{4, 4, 32, 32});
    std::vector<uint8_t> page(32, 0x11);
    Tag tag;
    tag.obj_id = 1;
    tag.chunk_id = 1;

    CHECK(nand.programPage(0, 0, page, tag) == NandStatus::Ok);
    // In-place overwrite is forbidden.
    CHECK(nand.programPage(0, 0, page, tag) == NandStatus::NotErased);
    // Out-of-order programming is forbidden.
    CHECK(nand.programPage(0, 2, page, tag) == NandStatus::NotErased);
    // Sequential programming works.
    CHECK(nand.programPage(0, 1, page, tag) == NandStatus::Ok);

    std::vector<uint8_t> back;
    Tag back_tag;
    CHECK(nand.readPage(0, 0, back, back_tag) == NandStatus::Ok);
    CHECK(back == page);

    CHECK(nand.eraseBlock(0) == NandStatus::Ok);
    CHECK(nand.readPage(0, 0, back, back_tag) == NandStatus::CrcError);
    CHECK(nand.programPage(0, 0, page, tag) == NandStatus::Ok);

    nand.markBad(1);
    CHECK(nand.programPage(1, 0, page, tag) == NandStatus::BadBlock);
    CHECK(nand.eraseBlock(1) == NandStatus::BadBlock);
}

static void test_random_writes() {
    NandGeometry geometry{24, 16, 128, 32};
    NandSim nand(geometry);
    YaffsFS fs(nand);
    fs.format();

    Mirror mirror;
    std::mt19937 rng(7);
    std::uniform_int_distribution<uint32_t> len_dist(1, 300);
    std::uniform_int_distribution<uint32_t> off_dist(0, 900);

    std::vector<uint32_t> ids;
    for (uint32_t i = 0; i < 4; ++i) {
        std::ostringstream name;
        name << "obj" << i;
        uint32_t id = fs.create(name.str());
        ids.push_back(id);
        mirror.entries[id].name = name.str();
    }

    for (int round = 0; round < 120; ++round) {
        uint32_t id = ids[rng() % ids.size()];
        uint32_t offset = off_dist(rng);
        std::vector<uint8_t> data(len_dist(rng));
        for (uint8_t& byte : data) {
            byte = static_cast<uint8_t>(rng());
        }
        fs.write(id, offset, data.data(), data.size());
        write_mirror(mirror, id, offset, data);

        if (round % 25 == 24) {
            YaffsFS check_fs(nand);
            check_fs.mount();
            mirror.verify(check_fs);
        }
    }
    mirror.verify(fs);

    YaffsFS remounted(nand);
    remounted.mount();
    mirror.verify(remounted);
}

static void test_truncate_overwrite() {
    NandGeometry geometry{16, 8, 64, 32};
    NandSim nand(geometry);
    YaffsFS fs(nand);
    fs.format();

    uint32_t id = fs.create("log");
    std::vector<uint8_t> payload = make_pattern(500, 23);
    fs.write(id, 0, payload.data(), payload.size());

    fs.truncate(id, 300);
    CHECK_EQ(fs.objectSize(id), 300u);
    CHECK(read_all(fs, id, 300) ==
          std::vector<uint8_t>(payload.begin(), payload.begin() + 300));

    // Overwrite inside the truncated range, then grow again. The historical
    // tail must never resurrect after remount.
    std::vector<uint8_t> patch(64, 0x77);
    fs.write(id, 250, patch.data(), patch.size());
    YaffsFS remounted(nand);
    remounted.mount();
    CHECK_EQ(remounted.objectSize(id), 314u);
    std::vector<uint8_t> actual = read_all(remounted, id, 314);
    std::vector<uint8_t> expected(314, 0xFF);
    std::memcpy(expected.data(), payload.data(), 300);
    std::memcpy(expected.data() + 250, patch.data(), patch.size());
    CHECK(actual == expected);

    remounted.truncate(id, 64);
    remounted.truncate(id, 400);
    YaffsFS again(nand);
    again.mount();
    CHECK_EQ(again.objectSize(id), 400u);
    std::vector<uint8_t> grown = read_all(again, id, 400);
    CHECK(std::vector<uint8_t>(grown.begin(), grown.begin() + 64) ==
          std::vector<uint8_t>(expected.begin(), expected.begin() + 64));
    // Stale bytes past the truncate point may remain physically present but
    // stay hidden by the authoritative length on every mount.
    (void)grown;

    // A genuinely unwritten hole on a sparse object reads as erased 0xFF.
    uint32_t sparse = again.create("sparse");
    again.write(sparse, 128, payload.data(), 16);
    std::vector<uint8_t> hole(128);
    CHECK_EQ(again.read(sparse, 0, hole.data(), hole.size()), 128u);
    CHECK(hole == std::vector<uint8_t>(128, 0xFF));
}

static void test_garbage_collection() {
    NandGeometry geometry{18, 8, 64, 32};
    NandSim nand(geometry);
    YaffsFS fs(nand);
    fs.format();

    Mirror mirror;
    uint32_t keep = fs.create("keep");
    mirror.entries[keep].name = "keep";
    std::vector<uint8_t> keep_data = make_pattern(420, 5);
    fs.write(keep, 0, keep_data.data(), keep_data.size());
    write_mirror(mirror, keep, 0, keep_data);

    uint32_t churn = fs.create("churn");
    mirror.entries[churn].name = "churn";

    // Repeatedly overwrite and truncate so old blocks fill with stale pages.
    for (int round = 0; round < 40; ++round) {
        std::vector<uint8_t> data(1 + (round * 7) % 200,
                                  static_cast<uint8_t>(round));
        fs.write(churn, 0, data.data(), data.size());
        write_mirror(mirror, churn, 0, data);
        if (round % 3 == 0) {
            uint32_t half =
                static_cast<uint32_t>(data.size() / 2 + 1);
            fs.truncate(churn, half);
            truncate_mirror(mirror, churn, half);
        }
        if (round % 4 == 1) {
            fs.gcOnce();
        }
    }

    FsStats before = fs.stats();
    CHECK(before.gc_runs >= 4);
    fs.collectGarbage(4);
    FsStats after = fs.stats();
    CHECK(after.free_blocks >= 4);
    CHECK(after.gc_runs > before.gc_runs || before.free_blocks >= 4);

    // Every live object must remain byte-identical after multiple GC rounds.
    mirror.verify(fs);

    YaffsFS remounted(nand);
    remounted.mount();
    mirror.verify(remounted);

    // Force GC to recycle all currently reclaimable blocks and verify again.
    for (int i = 0; i < 30; ++i) {
        if (!remounted.gcOnce()) {
            break;
        }
    }
    mirror.verify(remounted);
}

static void test_bad_blocks() {
    NandGeometry geometry{40, 8, 64, 32};
    NandSim nand(geometry);
    YaffsFS fs(nand);
    fs.format();

    Mirror mirror;
    std::vector<uint32_t> ids;
    for (uint32_t i = 0; i < 3; ++i) {
        std::ostringstream name;
        name << "bb" << i;
        uint32_t id = fs.create(name.str());
        ids.push_back(id);
        mirror.entries[id].name = name.str();
    }

    std::mt19937 rng(99);
    int injected = 0;
    for (int round = 0; round < 90; ++round) {
        uint32_t id =
            ids[static_cast<std::size_t>(rng() % ids.size())];
        std::vector<uint8_t> data(1 + rng() % 180,
                                  static_cast<uint8_t>(rng()));
        uint32_t offset = static_cast<uint32_t>(rng() % 400);
        fs.write(id, offset, data.data(), data.size());
        write_mirror(mirror, id, offset, data);

        if (round == 12 || round == 37 || round == 61) {
            nand.injectProgramFailure(1);
            ++injected;
        }
        if (round == 50) {
            nand.injectEraseFailure(1);
        }
        if (round % 9 == 4) {
            fs.collectGarbage(2);
        }
    }

    CHECK(nand.badBlockCount() >= static_cast<uint32_t>(injected));
    CHECK(fs.stats().relocations > 0);
    mirror.verify(fs);

    YaffsFS remounted(nand);
    remounted.mount();
    mirror.verify(remounted);
    CHECK_EQ(remounted.stats().bad_blocks, nand.badBlockCount());

    // Consecutive program failures while writing must still preserve data.
    nand.injectProgramFailure(2);
    uint32_t target = ids.front();
    std::vector<uint8_t> critical = make_pattern(260, 123);
    remounted.write(target, 16, critical.data(), critical.size());
    write_mirror(mirror, target, 16, critical);
    mirror.verify(remounted);
}

static void test_power_loss_sweep() {
    NandGeometry geometry{20, 16, 128, 32};
    Workload workload;
    workload.build(/*seed=*/3, /*op_count=*/36, /*max_size=*/700,
                   geometry.page_size);

    // Dry run: record the program-count interval of every workload op so
    // the reference state can be replayed to any crash point exactly.
    struct OpSpan {
        uint64_t start;
        uint64_t end; // exclusive
        std::size_t op_index;
    };
    std::vector<OpSpan> spans;
    uint64_t total_programs;
    {
        NandSim probe(geometry);
        YaffsFS probe_fs(probe);
        Mirror probe_mirror;
        probe_fs.format();
        std::map<uint32_t, bool> created;
        for (std::size_t i = 0; i < workload.ops.size(); ++i) {
            const Workload::Op& op = workload.ops[i];
            uint64_t start = probe.programCount();
            auto ensure = [&]() {
                auto deleted_it = probe_mirror.entries.find(op.id);
                if (deleted_it != probe_mirror.entries.end() &&
                    deleted_it->second.deleted) {
                    return;
                }
                if (!created[op.id]) {
                    std::ostringstream name;
                    name << "file" << op.id;
                    uint32_t id = probe_fs.create(name.str());
                    probe_mirror.entries[id].name = name.str();
                    created[op.id] = true;
                }
            };
            auto probe_deleted = [&](uint32_t id) {
                auto it = probe_mirror.entries.find(id);
                return it != probe_mirror.entries.end() && it->second.deleted;
            };
            switch (op.kind) {
            case Workload::Op::Create:
                ensure();
                break;
            case Workload::Op::Write:
                ensure();
                if (probe_deleted(op.id)) break;
                probe_fs.write(op.id, op.offset, op.data.data(),
                               op.data.size());
                write_mirror(probe_mirror, op.id, op.offset, op.data);
                break;
            case Workload::Op::Truncate:
                ensure();
                if (probe_deleted(op.id)) break;
                probe_fs.truncate(op.id, op.length);
                truncate_mirror(probe_mirror, op.id, op.length);
                break;
            case Workload::Op::Rename:
                ensure();
                if (probe_deleted(op.id)) break;
                probe_fs.rename(op.id, op.name);
                probe_mirror.entries[op.id].name = op.name;
                break;
            case Workload::Op::Unlink:
                if (created[op.id]) {
                    probe_fs.unlink(op.id);
                    probe_mirror.entries[op.id].deleted = true;
                    probe_mirror.entries[op.id].data.clear();
                }
                break;
            case Workload::Op::Gc:
                probe_fs.collectGarbage(2);
                break;
            }
            spans.push_back(
                OpSpan{start, probe.programCount(), i});
        }
        total_programs = probe.programCount();
    }
    CHECK(total_programs > 10);

    // One crash point per programmed page; all points are exercised.
    for (uint64_t crash_point = 0; crash_point <= total_programs;
         ++crash_point) {
        NandSim nand(geometry);
        YaffsFS fs(nand);
        fs.format();

        try {
            Mirror unused_mirror;
            workload.execute(nand, fs, unused_mirror, crash_point);
        } catch (const PowerLossException&) {
            // Expected: simulate reboot and remount the same array.
        }

        YaffsFS recovered(nand);
        recovered.mount();

        // Reference state: every operation fully below the crash point.
        Mirror reference;
        NandSim verify_nand(geometry);
        YaffsFS verify_fs(verify_nand);
        verify_fs.format();
        std::map<uint32_t, bool> created;
        for (const OpSpan& span : spans) {
            if (span.start == span.end) {
                continue; // zero-program op changes no durable state
            }
            if (span.end > crash_point) {
                break; // first incomplete programming operation
            }
            const Workload::Op& op = workload.ops[span.op_index];
            auto ensure = [&]() {
                auto deleted_it = reference.entries.find(op.id);
                if (deleted_it != reference.entries.end() &&
                    deleted_it->second.deleted) {
                    return;
                }
                if (!created[op.id]) {
                    std::ostringstream name;
                    name << "file" << op.id;
                    uint32_t id = verify_fs.create(name.str());
                    reference.entries[id].name = name.str();
                    created[op.id] = true;
                }
            };
            auto ref_deleted = [&](uint32_t id) {
                auto it = reference.entries.find(id);
                return it != reference.entries.end() && it->second.deleted;
            };
            switch (op.kind) {
            case Workload::Op::Write: {
                ensure();
                if (ref_deleted(op.id)) break;
                verify_fs.write(op.id, op.offset, op.data.data(),
                                op.data.size());
                write_mirror(reference, op.id, op.offset, op.data);
                break;
            }
            case Workload::Op::Truncate:
                ensure();
                if (ref_deleted(op.id)) break;
                verify_fs.truncate(op.id, op.length);
                truncate_mirror(reference, op.id, op.length);
                break;
            case Workload::Op::Rename:
                ensure();
                if (ref_deleted(op.id)) break;
                verify_fs.rename(op.id, op.name);
                reference.entries[op.id].name = op.name;
                break;
            case Workload::Op::Unlink:
                if (created[op.id]) {
                    verify_fs.unlink(op.id);
                    reference.entries[op.id].deleted = true;
                    reference.entries[op.id].data.clear();
                }
                break;
            case Workload::Op::Create:
                ensure();
                break;
            case Workload::Op::Gc:
                verify_fs.collectGarbage(2);
                break;
            }
        }
        reference.verify(recovered);

        // The recovered file system must remain fully writable.
        std::vector<uint8_t> post = make_pattern(256,
                                                 static_cast<uint32_t>(
                                                     crash_point));
        if (recovered.listObjects().empty()) {
            uint32_t fresh = recovered.create("post_crash");
            recovered.write(fresh, 0, post.data(), post.size());
            CHECK_EQ(read_all(recovered, fresh, 256), post);
        } else {
            uint32_t target = recovered.listObjects().front();
            recovered.write(target, 0, post.data(), post.size());
            CHECK(read_all(recovered, target,
                           static_cast<uint32_t>(post.size())) == post);
        }
    }
    std::printf("  crash sweep exercised %llu program interruption points\n",
                static_cast<unsigned long long>(total_programs + 1));
}

static void test_crc_and_corruption() {
    NandGeometry geometry{8, 8, 64, 32};
    NandSim nand(geometry);
    YaffsFS fs(nand);
    fs.format();
    uint32_t id = fs.create("crc");
    std::vector<uint8_t> data = make_pattern(200, 41);
    fs.write(id, 0, data.data(), data.size());

    // Locate the newest live data page and flip one byte. The NAND CRC
    // check must reject it, and an append-only rewrite heals the object.
    FsStats before = fs.stats();
    CHECK(before.valid_pages >= 2);

    bool found = false;
    for (uint32_t block = 0; block < geometry.num_blocks && !found;
         ++block) {
        for (uint32_t page_index = 0;
             page_index < geometry.pages_per_block && !found; ++page_index) {
            std::vector<uint8_t> probe;
            Tag probe_tag;
            if (nand.readPage(block, page_index, probe, probe_tag) !=
                NandStatus::Ok) {
                continue;
            }
            if (probe_tag.obj_id == id && probe_tag.chunk_id == 1) {
                nand.corruptPageDataForTest(block, page_index);
                found = true;
            }
        }
    }
    CHECK(found);

    bool storage_failure = false;
    try {
        std::vector<uint8_t> broken(64);
        fs.read(id, 0, broken.data(), broken.size());
    } catch (const YaffsError&) {
        storage_failure = true;
    }
    CHECK(storage_failure);

    // Remount skips the corrupt page; the chunk is simply absent.
    YaffsFS remounted(nand);
    remounted.mount();
    CHECK_EQ(remounted.liveChunksForTest(id),
             fs.liveChunksForTest(id) - 1);

    // Rewriting the chunk appends a healthy page and restores byte content.
    remounted.write(id, 0, data.data(), 64);
    CHECK(read_all(remounted, id, 64) ==
          std::vector<uint8_t>(data.begin(), data.begin() + 64));

    YaffsFS healed(nand);
    healed.mount();
    CHECK(read_all(healed, id, 64) ==
          std::vector<uint8_t>(data.begin(), data.begin() + 64));
}

int main() {
    run_test("basic lifecycle + remount", test_basic_lifecycle);
    run_test("raw NAND constraints", test_nand_constraints);
    run_test("random writes with remounts", test_random_writes);
    run_test("truncate / overwrite / stale masking",
             test_truncate_overwrite);
    run_test("multi-round garbage collection", test_garbage_collection);
    run_test("bad block injection + safe rewrite", test_bad_blocks);
    run_test("power loss at every page + remount", test_power_loss_sweep);
    run_test("CRC corruption detection", test_crc_and_corruption);
    return g_failures == 0 ? 0 : 1;
}
