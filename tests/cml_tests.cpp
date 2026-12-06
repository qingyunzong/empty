#include "coda/coda_cml.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace coda;

class CodaTestFailure : public std::runtime_error {
public:
    CodaTestFailure(const char* file, int line, const std::string& expression)
        : std::runtime_error(std::string(file) + ":" + std::to_string(line) +
                             ": check failed: " + expression) {}
};

#define CHECK(condition)                                                                          \
    do {                                                                                         \
        if (!(condition)) {                                                                      \
            throw CodaTestFailure(__FILE__, __LINE__, #condition);                               \
        }                                                                                        \
    } while (false)

#define CHECK_EQ(actual, expected) CHECK((actual) == (expected))

std::vector<std::uint8_t> toBytes(const std::string& value) {
    std::vector<std::uint8_t> result;
    result.reserve(value.size());
    for (char byte : value) {
        result.push_back(static_cast<std::uint8_t>(byte));
    }
    return result;
}

std::string fromBytes(const std::vector<std::uint8_t>& value) {
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

struct TempDirectory {
    fs::path path;

    explicit TempDirectory(const std::string& label) {
        fs::path base;
        if (const char* environment = std::getenv("TMPDIR"); environment != nullptr &&
                                                              environment[0] != '\0') {
            base = fs::path(environment);
        } else {
            base = fs::current_path() / "coda-test-tmp";
        }
        fs::create_directories(base);
        static std::atomic<std::uint64_t> counter{0};
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = base / ("coda-" + label + "-" + std::to_string(now) + "-" +
                       std::to_string(counter.fetch_add(1U)));
        fs::create_directories(path);
    }

    ~TempDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }

    fs::path file(const std::string& name) const {
        return path / name;
    }
};

CmlRecord makeRecord(OpType op, Fid fid, std::string name = {}) {
    CmlRecord record;
    record.op = op;
    record.object_fid = fid;
    record.name = std::move(name);
    record.client_id = "client-a";
    return record;
}

void seedBaseline(ReplicaFileSystem& fs) {
    fs.seedFile(50U, kRootFid, "existing.txt", toBytes("baseline-existing"), kDefaultFileMode,
                VersionVector{{"server", 1U}});
    fs.seedFile(51U, kRootFid, "target.txt", toBytes("old-target"), kDefaultFileMode,
                VersionVector{{"server", 1U}});
}

void checkRecordEqual(const CmlRecord& expected, const CmlRecord& actual) {
    CHECK(actual.op == expected.op);
    CHECK_EQ(actual.object_fid, expected.object_fid);
    CHECK_EQ(actual.parent_fid, expected.parent_fid);
    CHECK_EQ(actual.target_object_fid, expected.target_object_fid);
    CHECK_EQ(actual.target_parent_fid, expected.target_parent_fid);
    CHECK_EQ(actual.name, expected.name);
    CHECK_EQ(actual.target_name, expected.target_name);
    CHECK_EQ(actual.mode, expected.mode);
    CHECK_EQ(actual.size, expected.size);
    CHECK_EQ(actual.data, expected.data);
    CHECK(actual.precondition_vv == expected.precondition_vv);
    CHECK(actual.target_precondition_vv == expected.target_precondition_vv);
    CHECK(actual.mutation_vv == expected.mutation_vv);
    CHECK_EQ(actual.client_id, expected.client_id);
    CHECK_EQ(actual.lamport_timestamp, expected.lamport_timestamp);
}

void assertFilesystemsEquivalent(const ReplicaFileSystem& expected,
                                 const ReplicaFileSystem& actual) {
    const auto& expectedNodes = expected.nodes();
    const auto& actualNodes = actual.nodes();
    CHECK_EQ(actualNodes.size(), expectedNodes.size());
    for (const auto& entry : expectedNodes) {
        const Fid fid = entry.first;
        const Inode& expectedNode = entry.second;
        const auto actualIt = actualNodes.find(fid);
        CHECK(actualIt != actualNodes.end());
        const Inode& actualNode = actualIt->second;
        CHECK_EQ(actualNode.parent_fid, expectedNode.parent_fid);
        CHECK_EQ(actualNode.name, expectedNode.name);
        CHECK(static_cast<int>(actualNode.kind) == static_cast<int>(expectedNode.kind));
        CHECK_EQ(actualNode.mode, expectedNode.mode);
        CHECK_EQ(actualNode.data, expectedNode.data);
        CHECK_EQ(actualNode.conflict, expectedNode.conflict);
        CHECK_EQ(actualNode.read_only, expectedNode.read_only);
    }
}

void testJournalRoundTrip() {
    TempDirectory temp("journal-roundtrip");
    const fs::path journalPath = temp.file("cml.log");
    std::vector<CmlRecord> expected;

    {
        CmlJournal journal(journalPath);

        CmlRecord create = makeRecord(OpType::Create, 100U, "dir");
        create.parent_fid = kRootFid;
        create.mode = kDefaultDirectoryMode;
        create.lamport_timestamp = 1U;
        CmlRecord storedCreate = create;
        journal.append(storedCreate);
        expected.push_back(storedCreate);

        CmlRecord store = makeRecord(OpType::Store, 101U, "binary.dat");
        store.parent_fid = kRootFid;
        store.data.reserve(256U);
        for (int value = 0; value < 256; ++value) {
            store.data.push_back(static_cast<std::uint8_t>(value));
        }
        store.precondition_vv = VersionVector{{"server", 3U}};
        store.mutation_vv = VersionVector{{"server", 3U}, {"client-a", 7U}};
        store.lamport_timestamp = 2U;
        CmlRecord storedStore = store;
        journal.append(storedStore);
        expected.push_back(storedStore);

        CmlRecord unlink = makeRecord(OpType::Unlink, 101U, "binary.dat");
        unlink.parent_fid = kRootFid;
        unlink.lamport_timestamp = 3U;
        CmlRecord storedUnlink = unlink;
        journal.append(storedUnlink);
        expected.push_back(storedUnlink);

        CmlRecord mkdir = makeRecord(OpType::Mkdir, 102U, "folder");
        mkdir.parent_fid = kRootFid;
        mkdir.mode = 0700U;
        mkdir.lamport_timestamp = 4U;
        CmlRecord storedMkdir = mkdir;
        journal.append(storedMkdir);
        expected.push_back(storedMkdir);

        CmlRecord rmdir = makeRecord(OpType::Rmdir, 102U, "folder");
        rmdir.parent_fid = kRootFid;
        rmdir.lamport_timestamp = 5U;
        CmlRecord storedRmdir = rmdir;
        journal.append(storedRmdir);
        expected.push_back(storedRmdir);

        CmlRecord rename = makeRecord(OpType::Rename, 100U, "dir");
        rename.parent_fid = kRootFid;
        rename.target_parent_fid = kRootFid;
        rename.target_name = "renamed-dir";
        rename.target_object_fid = 103U;
        rename.target_precondition_vv = VersionVector{{"server", 9U}};
        rename.lamport_timestamp = 6U;
        CmlRecord storedRename = rename;
        journal.append(storedRename);
        expected.push_back(storedRename);

        CmlRecord chmod = makeRecord(OpType::Chmod, 100U, "renamed-dir");
        chmod.mode = 0751U;
        chmod.lamport_timestamp = 7U;
        CmlRecord storedChmod = chmod;
        journal.append(storedChmod);
        expected.push_back(storedChmod);

        CmlRecord truncate = makeRecord(OpType::Truncate, 104U, "large.bin");
        truncate.size = 4096U;
        truncate.lamport_timestamp = 8U;
        CmlRecord storedTruncate = truncate;
        journal.append(storedTruncate);
        expected.push_back(storedTruncate);

        journal.close();
    }

    const std::vector<CmlRecord> recovered = CmlJournal::recover(journalPath);
    CHECK_EQ(recovered.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CHECK_EQ(recovered[i].sequence, static_cast<std::uint64_t>(i + 1U));
        checkRecordEqual(expected[i], recovered[i]);
    }

    {
        CmlJournal reopened(journalPath);
        CmlRecord extra = makeRecord(OpType::Chmod, 100U, "renamed-dir");
        extra.mode = 0700U;
        CmlRecord storedExtra = extra;
        reopened.append(storedExtra);
        CHECK_EQ(reopened.recordCount(), expected.size() + 1U);
        reopened.close();
    }

    const std::vector<CmlRecord> afterReopen = CmlJournal::recover(journalPath);
    CHECK_EQ(afterReopen.size(), expected.size() + 1U);
    CHECK_EQ(afterReopen.back().sequence, expected.size() + 1U);
}

void testTornTailRecovery() {
    TempDirectory temp("torn-recovery");
    const fs::path journalPath = temp.file("torn.log");

    {
        CmlJournal journal(journalPath);
        CmlRecord record = makeRecord(OpType::Store, 200U, "complete.txt");
        record.data = toBytes("durable");
        CmlRecord stored = record;
        journal.append(stored);
        journal.close();
    }

    codec::ByteWriter tornHeader;
    tornHeader.writeU32(128U);
    tornHeader.writeU8(0x01U);
    tornHeader.writeU8(0x02U);
    std::ofstream tail(journalPath, std::ios::binary | std::ios::app);
    CHECK(static_cast<bool>(tail));
    tail.write(reinterpret_cast<const char*>(tornHeader.buffer().data()),
               static_cast<std::streamsize>(tornHeader.buffer().size()));
    tail.flush();
    tail.close();

    const std::vector<CmlRecord> recovered = CmlJournal::recover(journalPath);
    CHECK_EQ(recovered.size(), 1U);
    CHECK(recovered[0].op == OpType::Store);
    CHECK_EQ(fromBytes(recovered[0].data), "durable");
}

void testCancellationRules() {
    {
        std::vector<CmlRecord> records;
        CmlRecord oldStore = makeRecord(OpType::Store, 1U, "a.txt");
        oldStore.data = toBytes("old");
        CmlRecord newStore = makeRecord(OpType::Store, 1U, "a.txt");
        newStore.data = toBytes("new");
        records.push_back(oldStore);
        records.push_back(newStore);

        OptimizationResult result = optimizeCml(records);
        CHECK_EQ(result.records.size(), 1U);
        CHECK(result.records[0].op == OpType::Store);
        CHECK_EQ(fromBytes(result.records[0].data), "new");
        CHECK_EQ(result.report.canceledCount(), 1U);
    }

    {
        std::vector<CmlRecord> records;
        records.push_back(makeRecord(OpType::Create, 2U, "ephemeral.txt"));
        CmlRecord store = makeRecord(OpType::Store, 2U, "ephemeral.txt");
        store.data = toBytes("middle-state");
        records.push_back(store);
        records.push_back(makeRecord(OpType::Unlink, 2U, "ephemeral.txt"));

        OptimizationResult result = optimizeCml(records);
        CHECK(result.records.empty());
        CHECK_EQ(result.report.canceledCount(), 3U);
        CHECK(result.report.compressionRatio() > 0.99);
    }

    {
        std::vector<CmlRecord> records;
        records.push_back(makeRecord(OpType::Mkdir, 3U, "empty-dir"));
        records.push_back(makeRecord(OpType::Rmdir, 3U, "empty-dir"));

        OptimizationResult result = optimizeCml(records);
        CHECK(result.records.empty());
        CHECK_EQ(result.report.canceledCount(), 2U);
    }

    {
        std::vector<CmlRecord> records;
        CmlRecord chmod = makeRecord(OpType::Chmod, 4U, "existing.txt");
        chmod.mode = 0600U;
        CmlRecord store = makeRecord(OpType::Store, 4U, "existing.txt");
        store.data = toBytes("new-data");
        CmlRecord unlink = makeRecord(OpType::Unlink, 4U, "existing.txt");
        unlink.parent_fid = kRootFid;
        records.push_back(chmod);
        records.push_back(store);
        records.push_back(unlink);

        OptimizationResult result = optimizeCml(records);
        CHECK_EQ(result.records.size(), 1U);
        CHECK(result.records[0].op == OpType::Unlink);
        CHECK_EQ(result.report.canceledCount(), 2U);
    }

    {
        std::vector<CmlRecord> records;
        records.push_back(makeRecord(OpType::Create, 5U, "rename-me"));
        CmlRecord store = makeRecord(OpType::Store, 5U, "rename-me");
        store.data = toBytes("payload");
        records.push_back(store);
        CmlRecord rename = makeRecord(OpType::Rename, 5U, "rename-me");
        rename.parent_fid = kRootFid;
        rename.target_parent_fid = kRootFid;
        rename.target_name = "renamed";
        records.push_back(rename);
        CmlRecord unlink = makeRecord(OpType::Unlink, 5U, "renamed");
        unlink.parent_fid = kRootFid;
        records.push_back(unlink);

        OptimizationResult result = optimizeCml(records);
        CHECK_EQ(result.records.size(), 3U);
        CHECK(result.records[0].op == OpType::Create);
        CHECK(result.records[1].op == OpType::Rename);
        CHECK(result.records[2].op == OpType::Unlink);
        CHECK_EQ(result.report.canceledCount(), 1U);
        const bool hasRenameBarrier =
            std::find(result.report.barrier_indices.begin(), result.report.barrier_indices.end(),
                      2U) != result.report.barrier_indices.end();
        CHECK(hasRenameBarrier);

        ReplicaFileSystem rawFs;
        ReplicaFileSystem optimizedFs;
        for (const CmlRecord& record : records) {
            rawFs.applyRecord(record);
        }
        for (const CmlRecord& record : result.records) {
            optimizedFs.applyRecord(record);
        }
        assertFilesystemsEquivalent(rawFs, optimizedFs);
    }

    {
        std::vector<CmlRecord> records;
        records.push_back(makeRecord(OpType::Create, 6U, "trunc.txt"));
        CmlRecord store = makeRecord(OpType::Store, 6U, "trunc.txt");
        store.data = toBytes("abcdefghijklmnopqrstuvwxyz");
        records.push_back(store);
        CmlRecord firstTruncate = makeRecord(OpType::Truncate, 6U, "trunc.txt");
        firstTruncate.size = 11U;
        CmlRecord secondTruncate = makeRecord(OpType::Truncate, 6U, "trunc.txt");
        secondTruncate.size = 20U;
        records.push_back(firstTruncate);
        records.push_back(secondTruncate);

        OptimizationResult result = optimizeCml(records);
        CHECK_EQ(result.records.size(), 4U);
        CHECK_EQ(result.report.canceledCount(), 0U);

        ReplicaFileSystem rawFs;
        ReplicaFileSystem optimizedFs;
        for (const CmlRecord& record : records) {
            rawFs.applyRecord(record);
        }
        for (const CmlRecord& record : result.records) {
            optimizedFs.applyRecord(record);
        }
        assertFilesystemsEquivalent(rawFs, optimizedFs);
        const Inode* truncated = rawFs.find(6U);
        CHECK(truncated != nullptr);
        CHECK_EQ(truncated->data.size(), 20U);
        for (std::size_t i = 0; i < 11U; ++i) {
            CHECK_EQ(truncated->data[i], static_cast<std::uint8_t>('a' + i));
        }
        for (std::size_t i = 11U; i < 20U; ++i) {
            CHECK_EQ(truncated->data[i], 0U);
        }
    }

    {
        std::vector<CmlRecord> records;
        records.push_back(makeRecord(OpType::Create, 7U, "store-after-truncate.txt"));
        CmlRecord truncate = makeRecord(OpType::Truncate, 7U, "store-after-truncate.txt");
        truncate.size = 3U;
        records.push_back(truncate);
        CmlRecord store = makeRecord(OpType::Store, 7U, "store-after-truncate.txt");
        store.data = toBytes("complete replacement");
        records.push_back(store);

        OptimizationResult result = optimizeCml(records);
        CHECK_EQ(result.records.size(), 2U);
        CHECK(result.records[0].op == OpType::Create);
        CHECK(result.records[1].op == OpType::Store);

        ReplicaFileSystem rawFs;
        ReplicaFileSystem optimizedFs;
        for (const CmlRecord& record : records) {
            rawFs.applyRecord(record);
        }
        for (const CmlRecord& record : result.records) {
            optimizedFs.applyRecord(record);
        }
        assertFilesystemsEquivalent(rawFs, optimizedFs);
        CHECK_EQ(fromBytes(rawFs.find(7U)->data), "complete replacement");
    }
}

std::vector<CmlRecord> buildComplexSequence() {
    std::vector<CmlRecord> records;

    CmlRecord createDraft = makeRecord(OpType::Create, 100U, "draft.txt");
    createDraft.parent_fid = kRootFid;
    createDraft.mode = kDefaultFileMode;
    records.push_back(createDraft);

    CmlRecord chmodDraft1 = makeRecord(OpType::Chmod, 100U, "draft.txt");
    chmodDraft1.mode = 0600U;
    records.push_back(chmodDraft1);

    CmlRecord storeV1 = makeRecord(OpType::Store, 100U, "draft.txt");
    storeV1.data = toBytes("draft-v1");
    records.push_back(storeV1);

    CmlRecord truncate = makeRecord(OpType::Truncate, 100U, "draft.txt");
    truncate.size = 3U;
    records.push_back(truncate);

    CmlRecord storeDraftFinal = makeRecord(OpType::Store, 100U, "draft.txt");
    storeDraftFinal.data = toBytes("draft-final");
    records.push_back(storeDraftFinal);

    CmlRecord mkdirArchive = makeRecord(OpType::Mkdir, 200U, "archive");
    mkdirArchive.parent_fid = kRootFid;
    mkdirArchive.mode = kDefaultDirectoryMode;
    records.push_back(mkdirArchive);

    CmlRecord mkdirEmpty = makeRecord(OpType::Mkdir, 201U, "empty-dir");
    mkdirEmpty.parent_fid = kRootFid;
    mkdirEmpty.mode = kDefaultDirectoryMode;
    records.push_back(mkdirEmpty);

    CmlRecord rmdirEmpty = makeRecord(OpType::Rmdir, 201U, "empty-dir");
    rmdirEmpty.parent_fid = kRootFid;
    records.push_back(rmdirEmpty);

    CmlRecord createTemp = makeRecord(OpType::Create, 101U, "temp.log");
    createTemp.parent_fid = kRootFid;
    createTemp.mode = kDefaultFileMode;
    records.push_back(createTemp);

    CmlRecord storeTemp = makeRecord(OpType::Store, 101U, "temp.log");
    storeTemp.data = toBytes("temporary");
    records.push_back(storeTemp);

    CmlRecord unlinkTemp = makeRecord(OpType::Unlink, 101U, "temp.log");
    unlinkTemp.parent_fid = kRootFid;
    records.push_back(unlinkTemp);

    CmlRecord renameIntoArchive = makeRecord(OpType::Rename, 100U, "draft.txt");
    renameIntoArchive.parent_fid = kRootFid;
    renameIntoArchive.target_parent_fid = 200U;
    renameIntoArchive.target_name = "draft.txt";
    records.push_back(renameIntoArchive);

    CmlRecord chmodDraft2 = makeRecord(OpType::Chmod, 100U, "draft.txt");
    chmodDraft2.mode = kDefaultFileMode;
    records.push_back(chmodDraft2);

    CmlRecord storeRenamed = makeRecord(OpType::Store, 100U, "draft.txt");
    storeRenamed.data = toBytes("renamed-content");
    records.push_back(storeRenamed);

    CmlRecord renameArchive = makeRecord(OpType::Rename, 200U, "archive");
    renameArchive.parent_fid = kRootFid;
    renameArchive.target_parent_fid = kRootFid;
    renameArchive.target_name = "old-archive";
    records.push_back(renameArchive);

    CmlRecord renameInside = makeRecord(OpType::Rename, 100U, "draft.txt");
    renameInside.parent_fid = 200U;
    renameInside.target_parent_fid = 200U;
    renameInside.target_name = "final.txt";
    records.push_back(renameInside);

    CmlRecord storeFinal = makeRecord(OpType::Store, 100U, "final.txt");
    storeFinal.data = toBytes("final-content");
    records.push_back(storeFinal);

    CmlRecord chmodFinal = makeRecord(OpType::Chmod, 100U, "final.txt");
    chmodFinal.mode = 0600U;
    records.push_back(chmodFinal);

    CmlRecord renamePublished = makeRecord(OpType::Rename, 100U, "final.txt");
    renamePublished.parent_fid = 200U;
    renamePublished.target_parent_fid = kRootFid;
    renamePublished.target_name = "published.txt";
    records.push_back(renamePublished);

    CmlRecord unlinkPublished = makeRecord(OpType::Unlink, 100U, "published.txt");
    unlinkPublished.parent_fid = kRootFid;
    records.push_back(unlinkPublished);

    CmlRecord createOverwrite = makeRecord(OpType::Create, 102U, "overwrite.tmp");
    createOverwrite.parent_fid = kRootFid;
    createOverwrite.mode = kDefaultFileMode;
    records.push_back(createOverwrite);

    CmlRecord storeOverwrite = makeRecord(OpType::Store, 102U, "overwrite.tmp");
    storeOverwrite.data = toBytes("replacement");
    records.push_back(storeOverwrite);

    CmlRecord renameOverTarget = makeRecord(OpType::Rename, 102U, "overwrite.tmp");
    renameOverTarget.parent_fid = kRootFid;
    renameOverTarget.target_parent_fid = kRootFid;
    renameOverTarget.target_name = "target.txt";
    renameOverTarget.target_object_fid = 51U;
    renameOverTarget.target_precondition_vv = VersionVector{{"server", 1U}};
    records.push_back(renameOverTarget);

    CmlRecord unlinkTarget = makeRecord(OpType::Unlink, 102U, "target.txt");
    unlinkTarget.parent_fid = kRootFid;
    records.push_back(unlinkTarget);

    return records;
}

void testComplexSequenceEquivalenceAndCompression() {
    const std::vector<CmlRecord> records = buildComplexSequence();
    OptimizationResult optimized = optimizeCml(records);

    CHECK_EQ(records.size(), 24U);
    CHECK_EQ(optimized.records.size(), 10U);
    CHECK_EQ(optimized.report.canceledCount(), 14U);
    CHECK(optimized.records.size() * 2U < records.size());
    CHECK(optimized.report.compressionRatio() > 0.5);

    const std::vector<OpType> expectedOps = {
        OpType::Create, OpType::Mkdir, OpType::Rename, OpType::Rename,
        OpType::Rename, OpType::Rename, OpType::Unlink, OpType::Create,
        OpType::Rename, OpType::Unlink};
    CHECK_EQ(optimized.records.size(), expectedOps.size());
    for (std::size_t i = 0; i < expectedOps.size(); ++i) {
        CHECK(optimized.records[i].op == expectedOps[i]);
    }

    ReplicaFileSystem rawFs;
    ReplicaFileSystem optimizedFs;
    seedBaseline(rawFs);
    seedBaseline(optimizedFs);

    for (const CmlRecord& record : records) {
        rawFs.applyRecord(record);
    }
    for (const CmlRecord& record : optimized.records) {
        optimizedFs.applyRecord(record);
    }

    assertFilesystemsEquivalent(rawFs, optimizedFs);
    CHECK(rawFs.find(50U) != nullptr);
    CHECK(rawFs.find(200U) != nullptr);
    CHECK_EQ(rawFs.path(200U), "/old-archive");
    CHECK(rawFs.find(51U) == nullptr);
    CHECK(rawFs.find(100U) == nullptr);
    CHECK(rawFs.find(101U) == nullptr);
    CHECK(rawFs.find(201U) == nullptr);

    LiveCmlOptimizer liveOptimizer;
    for (const CmlRecord& record : records) {
        liveOptimizer.append(record);
    }
    CHECK_EQ(liveOptimizer.optimizedRecords().size(), optimized.records.size());
    for (std::size_t i = 0; i < optimized.records.size(); ++i) {
        CHECK(liveOptimizer.optimizedRecords()[i].op == optimized.records[i].op);
        CHECK_EQ(liveOptimizer.optimizedRecords()[i].object_fid,
                 optimized.records[i].object_fid);
    }

    TempDirectory pipelineTemp("complex-pipeline");
    const fs::path pipelinePath = pipelineTemp.file("complex.cml");
    {
        CmlJournal journal(pipelinePath);
        for (const CmlRecord& record : records) {
            CmlRecord stored = record;
            journal.append(stored);
        }
        journal.close();
    }
    const std::vector<CmlRecord> recovered = CmlJournal::recover(pipelinePath);
    CHECK_EQ(recovered.size(), records.size());
    OptimizationResult recoveredOptimized = optimizeCml(recovered);
    CHECK_EQ(recoveredOptimized.records.size(), optimized.records.size());

    ReplicaFileSystem pipelineFs;
    seedBaseline(pipelineFs);
    for (const CmlRecord& record : recoveredOptimized.records) {
        pipelineFs.applyRecord(record);
    }
    assertFilesystemsEquivalent(rawFs, pipelineFs);
}

std::vector<CmlRecord> buildCheckpointSequence() {
    std::vector<CmlRecord> records;

    CmlRecord store = makeRecord(OpType::Store, 400U, "doc.txt");
    store.precondition_vv = VersionVector{{"server", 1U}};
    store.mutation_vv = VersionVector{{"server", 1U}, {"client-a", 1U}};
    store.data = toBytes("one");
    records.push_back(store);

    CmlRecord chmod = makeRecord(OpType::Chmod, 400U, "doc.txt");
    chmod.mode = 0600U;
    chmod.precondition_vv = VersionVector{{"server", 1U}, {"client-a", 1U}};
    chmod.mutation_vv = VersionVector{{"server", 1U}, {"client-a", 2U}};
    records.push_back(chmod);

    CmlRecord truncate = makeRecord(OpType::Truncate, 400U, "doc.txt");
    truncate.size = 2U;
    truncate.precondition_vv = VersionVector{{"server", 1U}, {"client-a", 2U}};
    truncate.mutation_vv = VersionVector{{"server", 1U}, {"client-a", 3U}};
    records.push_back(truncate);

    CmlRecord create = makeRecord(OpType::Create, 402U, "new.txt");
    create.parent_fid = 401U;
    create.mode = kDefaultFileMode;
    create.mutation_vv = VersionVector{{"client-a", 4U}};
    records.push_back(create);

    CmlRecord childStore = makeRecord(OpType::Store, 402U, "new.txt");
    childStore.precondition_vv = VersionVector{{"client-a", 4U}};
    childStore.mutation_vv = VersionVector{{"client-a", 5U}};
    childStore.data = toBytes("child");
    records.push_back(childStore);

    return records;
}

void testCheckpointResume() {
    TempDirectory temp("checkpoint");
    const fs::path checkpointPath = temp.file("reintegration.checkpoint");
    ReplicaFileSystem fs;
    fs.seedFile(400U, kRootFid, "doc.txt", toBytes("base"), kDefaultFileMode,
                VersionVector{{"server", 1U}});
    fs.seedDirectory(401U, kRootFid, "dir", kDefaultDirectoryMode,
                    VersionVector{{"server", 1U}});

    const std::vector<CmlRecord> records = buildCheckpointSequence();
    ReintegrationMachine machine(fs, records);
    ReintegrationReport first = machine.runSteps(2U);
    CHECK(first.state == ReintegrationState::Checkpointed);
    CHECK_EQ(first.applied_records, 2U);
    CHECK_EQ(first.next_index, 2U);
    CHECK(fs.find(400U) != nullptr);
    CHECK_EQ(fromBytes(fs.find(400U)->data), "one");
    CHECK_EQ(fs.find(400U)->mode, 0600U);
    CHECK(fs.find(402U) == nullptr);

    const ReintegrationCheckpoint checkpoint = machine.checkpoint();
    CHECK_EQ(checkpoint.next_index, 2U);
    machine.saveCheckpoint(checkpointPath);
    CHECK(fs::exists(checkpointPath));

    const ReintegrationCheckpoint loaded = ReintegrationMachine::loadCheckpoint(checkpointPath);
    CHECK_EQ(loaded.next_index, 2U);

    ReintegrationMachine resumed(fs, records);
    ReintegrationReport second = resumed.resume(loaded);
    CHECK(second.state == ReintegrationState::Completed);
    CHECK_EQ(second.applied_records, 5U);
    CHECK_EQ(second.next_index, 5U);
    CHECK_EQ(fromBytes(fs.find(400U)->data), "on");
    CHECK(fs.find(402U) != nullptr);
    CHECK_EQ(fromBytes(fs.find(402U)->data), "child");
    CHECK_EQ(fs.path(402U), "/dir/new.txt");

    ReplicaFileSystem atomicFs;
    atomicFs.seedFile(400U, kRootFid, "doc.txt", toBytes("base"), kDefaultFileMode,
                      VersionVector{{"server", 1U}});
    atomicFs.seedDirectory(401U, kRootFid, "dir", kDefaultDirectoryMode,
                           VersionVector{{"server", 1U}});
    ReintegrationReport atomicReport = reintegrateAtomically(atomicFs, records);
    CHECK(atomicReport.state == ReintegrationState::Completed);
    CHECK_EQ(atomicReport.applied_records, 5U);
    CHECK_EQ(fromBytes(atomicFs.find(400U)->data), "on");
    CHECK_EQ(fromBytes(atomicFs.find(402U)->data), "child");
}

void testAtomicConflictRollback() {
    ReplicaFileSystem fs;
    fs.seedFile(500U, kRootFid, "a.txt", toBytes("base-a"), kDefaultFileMode,
                VersionVector{{"server", 1U}});
    fs.seedFile(501U, kRootFid, "b.txt", toBytes("base-b"), kDefaultFileMode,
                VersionVector{{"server", 1U}});

    std::vector<CmlRecord> records;
    CmlRecord first = makeRecord(OpType::Store, 500U, "a.txt");
    first.precondition_vv = VersionVector{{"server", 1U}};
    first.data = toBytes("client-a");
    records.push_back(first);

    CmlRecord conflicting = makeRecord(OpType::Store, 501U, "b.txt");
    conflicting.precondition_vv = VersionVector{{"server", 1U}};
    conflicting.data = toBytes("client-b");
    records.push_back(conflicting);

    fs.applyRemoteStore(501U, toBytes("server-b"), "server");

    ReintegrationReport report = reintegrateAtomically(fs, records);
    CHECK(report.state == ReintegrationState::Conflict);
    CHECK_EQ(report.conflicts.size(), 1U);
    CHECK(report.conflicts[0].kind == ConflictKind::WriteWrite);
    CHECK_EQ(report.conflicts[0].fid, 501U);

    CHECK_EQ(fromBytes(fs.find(500U)->data), "base-a");
    CHECK_EQ(fromBytes(fs.find(501U)->data), "server-b");
    CHECK(fs.find(501U)->conflict);
    CHECK(fs.find(501U)->read_only);
    CHECK_EQ(fs.find(501U)->mode, 0444U);
}

void testWriteWriteConflictIsolation() {
    ReplicaFileSystem fs;
    fs.seedFile(700U, kRootFid, "ww.txt", toBytes("base"), kDefaultFileMode,
                VersionVector{{"server", 1U}});

    std::vector<CmlRecord> records;
    CmlRecord clientWrite = makeRecord(OpType::Store, 700U, "ww.txt");
    clientWrite.precondition_vv = VersionVector{{"server", 1U}};
    clientWrite.mutation_vv = VersionVector{{"server", 1U}, {"client-a", 1U}};
    clientWrite.data = toBytes("client-write");
    records.push_back(clientWrite);

    fs.applyRemoteStore(700U, toBytes("server-write"), "server");
    const VersionVector expectedServerTwo{{"server", 2U}};
    CHECK(fs.find(700U)->vv == expectedServerTwo);

    ReintegrationMachine machine(fs, records);
    ReintegrationReport report = machine.runAll();
    CHECK(report.state == ReintegrationState::Conflict);
    CHECK_EQ(report.conflicts.size(), 1U);
    const ConflictInfo& conflict = report.conflicts[0];
    CHECK(conflict.kind == ConflictKind::WriteWrite);
    CHECK_EQ(conflict.fid, 700U);
    CHECK_EQ(conflict.path, "/ww.txt");
    const VersionVector expectedBaseOne{{"server", 1U}};
    CHECK(conflict.expected_vv == expectedBaseOne);
    CHECK(conflict.actual_vv == expectedServerTwo);
    CHECK_EQ(conflict.client_data, toBytes("client-write"));

    const Inode* node = fs.find(700U);
    CHECK(node != nullptr);
    CHECK(node->conflict);
    CHECK(node->read_only);
    CHECK_EQ(fromBytes(node->data), "server-write");
    CHECK_EQ(node->mode, 0444U);
}

void testDeleteModifyConflictIsolation() {
    {
        ReplicaFileSystem fs;
        fs.seedFile(701U, kRootFid, "dm.txt", toBytes("base"), kDefaultFileMode,
                    VersionVector{{"server", 1U}});

        std::vector<CmlRecord> records;
        CmlRecord clientDelete = makeRecord(OpType::Unlink, 701U, "dm.txt");
        clientDelete.parent_fid = kRootFid;
        clientDelete.precondition_vv = VersionVector{{"server", 1U}};
        records.push_back(clientDelete);

        fs.applyRemoteStore(701U, toBytes("server-modified"), "server");
        ReintegrationMachine machine(fs, records);
        ReintegrationReport report = machine.runAll();

        CHECK(report.state == ReintegrationState::Conflict);
        CHECK_EQ(report.conflicts.size(), 1U);
        CHECK(report.conflicts[0].kind == ConflictKind::DeleteModify);
        CHECK_EQ(report.conflicts[0].fid, 701U);
        const Inode* node = fs.find(701U);
        CHECK(node != nullptr);
        CHECK(node->conflict);
        CHECK(node->read_only);
        CHECK_EQ(fromBytes(node->data), "server-modified");
    }

    {
        ReplicaFileSystem fs;
        fs.seedFile(702U, kRootFid, "md.txt", toBytes("base"), kDefaultFileMode,
                    VersionVector{{"server", 1U}});

        std::vector<CmlRecord> records;
        CmlRecord clientWrite = makeRecord(OpType::Store, 702U, "md.txt");
        clientWrite.parent_fid = kRootFid;
        clientWrite.precondition_vv = VersionVector{{"server", 1U}};
        clientWrite.data = toBytes("client-modified");
        records.push_back(clientWrite);

        fs.applyRemoteUnlink(702U);
        ReintegrationMachine machine(fs, records);
        ReintegrationReport report = machine.runAll();

        CHECK(report.state == ReintegrationState::Conflict);
        CHECK_EQ(report.conflicts.size(), 1U);
        CHECK(report.conflicts[0].kind == ConflictKind::ModifyDelete);
        CHECK_EQ(report.conflicts[0].fid, 702U);

        const Inode* conflictNode = fs.find(702U);
        CHECK(conflictNode != nullptr);
        CHECK(conflictNode->conflict);
        CHECK(conflictNode->read_only);
        CHECK_EQ(fromBytes(conflictNode->data), "client-modified");
        CHECK_EQ(conflictNode->name, "md.txt.conflict-client-a-0");
        CHECK_EQ(fs.path(702U), "/md.txt.conflict-client-a-0");
    }
}

void testVersionVectorCausality() {
    VersionVector common{{"server", 1U}};
    VersionVector client{{"server", 1U}, {"client-a", 1U}};
    VersionVector serverConcurrent{{"server", 2U}};

    CHECK(client.dominates(common));
    CHECK(serverConcurrent.concurrentWith(client));
    CHECK(remoteVectorDiverges(common, serverConcurrent, "client-a"));
    CHECK(!remoteVectorDiverges(client, VersionVector{{"server", 1U}, {"client-a", 2U}},
                               "client-a"));

    VersionVector merged = client.mergedWith(serverConcurrent);
    CHECK_EQ(merged.get("server"), 2U);
    CHECK_EQ(merged.get("client-a"), 1U);

    LamportClock lamport;
    CHECK_EQ(lamport.localEvent(), 1U);
    CHECK_EQ(lamport.observe(5U), 6U);
    CHECK_EQ(lamport.localEvent(), 7U);
    CHECK_EQ(lamport.observe(3U), 8U);
}

struct TestCase {
    const char* name;
    void (*function)();
};

} // namespace

int main() {
    const std::vector<TestCase> tests = {
        {"journal-round-trip-all-operations", testJournalRoundTrip},
        {"torn-tail-power-loss-recovery", testTornTailRecovery},
        {"cancellation-dependency-rules", testCancellationRules},
        {"complex-equivalence-and-compression", testComplexSequenceEquivalenceAndCompression},
        {"checkpoint-breakpoint-resume", testCheckpointResume},
        {"atomic-batch-rollback", testAtomicConflictRollback},
        {"write-write-conflict-isolation", testWriteWriteConflictIsolation},
        {"delete-modify-conflict-isolation", testDeleteModifyConflictIsolation},
        {"version-vector-causality", testVersionVectorCausality},
    };

    int failures = 0;
    for (const TestCase& test : tests) {
        try {
            test.function();
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": " << error.what() << '\n';
        }
    }

    std::cout << "Coda CML tests: " << (tests.size() - static_cast<std::size_t>(failures))
              << '/' << tests.size() << " passed\n";
    return failures == 0 ? 0 : 1;
}
