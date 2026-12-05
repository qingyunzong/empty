#include "lto_archive/archive.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lto_archive;

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

#define CHECK(condition)                                                          \
    do {                                                                          \
        if (!(condition)) {                                                      \
            std::cerr << "CHECK failed at " << __FILE__ << ':' << __LINE__        \
                      << ": " << #condition << '\n';                              \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

#define CHECK_EQ(actual, expected)                                                \
    do {                                                                          \
        auto check_actual = (actual);                                             \
        auto check_expected = (expected);                                         \
        if (!(check_actual == check_expected)) {                                  \
            std::cerr << "CHECK_EQ failed at " << __FILE__ << ':' << __LINE__     \
                      << ": " << #actual << " == " << #expected << '\n';          \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

template <class Exception, class Callable>
bool throwsException(Callable&& callable) {
    try {
        callable();
    } catch (const Exception&) {
        return true;
    } catch (const std::exception& error) {
        std::cerr << "wrong exception type: " << error.what() << '\n';
        return false;
    }
    return false;
}

Bytes makePattern(std::size_t size, std::uint8_t seed) {
    Bytes result(size);
    for (std::size_t i = 0; i < size; ++i) {
        result[i] = static_cast<std::uint8_t>(
            (static_cast<std::uint64_t>(i) * 31u +
             static_cast<std::uint64_t>(seed) * 131u + (i >> 3)) &
            0xFFu);
    }
    return result;
}

Bytes asBytes(const std::string& value) {
    Bytes result;
    result.reserve(value.size());
    const auto* begin = reinterpret_cast<const std::uint8_t*>(value.data());
    result.insert(result.end(), begin, begin + value.size());
    return result;
}

Bytes concatenate(const Bytes& left, const Bytes& right) {
    Bytes result = left;
    result.insert(result.end(), right.begin(), right.end());
    return result;
}

fs::path testRoot(const std::string& name) {
    const char* temporaryDirectory = std::getenv("TMPDIR");
    const fs::path base =
        (temporaryDirectory != nullptr && temporaryDirectory[0] != '\0')
            ? fs::path(temporaryDirectory)
            : fs::path(".");
    const fs::path root = base / "lto_archive_tests" / name;
    std::error_code error;
    fs::remove_all(root, error);
    fs::create_directories(root, error);
    if (error) {
        throw std::runtime_error("cannot create test directory: " + root.string());
    }
    return root;
}

class SimulatedPowerLoss : public std::runtime_error {
public:
    explicit SimulatedPowerLoss(const std::string& message)
        : std::runtime_error(message) {}
};

class CrashIndexStore final : public IMutableBlockStore {
public:
    explicit CrashIndexStore(std::unique_ptr<FileBlockStore> inner)
        : inner_(std::move(inner)) {}

    void armCrash() {
        armed_ = true;
    }

    std::uint32_t blockSize() const override {
        return inner_->blockSize();
    }

    std::uint64_t blockCount() const override {
        return inner_->blockCount();
    }

    void appendBlock(const Bytes& block) override {
        inner_->appendBlock(block);
    }

    Bytes readBlock(std::uint64_t block) const override {
        return inner_->readBlock(block);
    }

    void truncateToBlocks(std::uint64_t blockCount) override {
        inner_->truncateToBlocks(blockCount);
    }

    void sync() override {
        inner_->sync();
    }

    void overwriteBlock(std::uint64_t block, const Bytes& blockData) override {
        if (armed_) {
            throw SimulatedPowerLoss(
                "simulated power loss after data index commit, before index partition overwrite");
        }
        inner_->overwriteBlock(block, blockData);
    }

private:
    std::unique_ptr<FileBlockStore> inner_;
    bool armed_ = false;
};

void testBlockLayerAndIllegalOverwrite() {
    constexpr std::uint32_t blockSize = 128;
    MemoryBlockStore store(blockSize);
    TapePartition tape(store, PartitionId::Data);

    const Bytes payload = makePattern(300, 0x11);
    const std::uint64_t startBlock = tape.appendAlignedPayload(payload);
    CHECK_EQ(startBlock, 0ULL);
    CHECK_EQ(tape.blockCount(), 3ULL);
    CHECK(tape.readContiguous(0, 0, payload.size()) == payload);
    const Bytes offsetSlice = tape.readContiguous(0, 10, 20);
    CHECK(offsetSlice == Bytes(payload.begin() + 10, payload.begin() + 30));

    const TapeLocation located = tape.locate(1, 37);
    CHECK(located.partition == PartitionId::Data);
    CHECK_EQ(located.block, 1ULL);
    CHECK_EQ(located.byte_offset, 37U);

    tape.appendFilemark();
    CHECK_EQ(tape.blockCount(), 4ULL);
    CHECK(tape.isFilemarkBlock(3));
    const std::vector<std::uint64_t> marks = tape.filemarkPositions();
    CHECK_EQ(marks.size(), 1ULL);
    CHECK_EQ(marks.front(), 3ULL);

    const Bytes block(blockSize, 0);
    CHECK(throwsException<IllegalWriteError>(
        [&] { tape.writeBlockAt(0, block); }));
    CHECK(throwsException<IllegalWriteError>(
        [&] { tape.writeBlockAt(2, block); }));

    tape.writeBlockAt(4, block);
    CHECK_EQ(tape.blockCount(), 5ULL);

    TapeMedia media = TapeMedia::inMemory(blockSize);
    media.data.appendAlignedPayload(makePattern(200, 0x12));
    media.index.writeAlignedPayload(Bytes(100, 0));
    const TapeLocation dataLocation = media.locate(PartitionId::Data, 0, 0);
    const TapeLocation indexLocation = media.locate(PartitionId::Index, 0, 0);
    CHECK(dataLocation.partition == PartitionId::Data);
    CHECK(indexLocation.partition == PartitionId::Index);
    CHECK(throwsException<TapeError>(
        [&] { media.locate(PartitionId::Data, 999, 0); }));
}

void testLargeFileAcrossDiscontinuousExtents() {
    const fs::path root = testRoot("large-discontinuous");
    constexpr std::uint32_t blockSize = 256;
    ArchiveConfig config;
    config.block_size = blockSize;

    TapeMedia media = TapeMedia::openFiles(root, blockSize);
    ArchiveEngine engine(media, config);

    const std::vector<std::size_t> chunkSizes = {1000, 1, 2048, 777, 4096};
    Bytes expected;
    std::vector<Bytes> chunks;
    chunks.reserve(chunkSizes.size());
    for (std::size_t i = 0; i < chunkSizes.size(); ++i) {
        Bytes chunk = makePattern(chunkSizes[i], static_cast<std::uint8_t>(0x20 + i));
        expected.insert(expected.end(), chunk.begin(), chunk.end());
        chunks.push_back(std::move(chunk));
    }

    for (const Bytes& chunk : chunks) {
        engine.appendFile("large.bin", chunk);
    }

    CHECK(engine.readFile("large.bin") == expected);
    const std::uint64_t originalGeneration = engine.currentGeneration();
    CHECK_EQ(originalGeneration, 6ULL);

    auto latest = engine.openGeneration(originalGeneration);
    const FileEntry* largeFile = nullptr;
    for (const FileEntry& file : latest->index().files) {
        if (file.name == "large.bin") {
            largeFile = &file;
        }
    }
    CHECK(largeFile != nullptr);
    CHECK_EQ(largeFile->extents.size(), 5ULL);

    std::vector<std::uint64_t> starts;
    std::vector<std::uint64_t> counts;
    for (const Extent& extent : largeFile->extents) {
        CHECK_EQ(extent.byte_offset, 0U);
        starts.push_back(extent.start_block);
        counts.push_back(extent.byte_count);
    }
    for (std::size_t i = 1; i < starts.size(); ++i) {
        const std::uint64_t previousBlocks =
            (counts[i - 1] + blockSize - 1) / blockSize;
        CHECK(starts[i] >= starts[i - 1] + previousBlocks + 3);
    }

    const Bytes patch = makePattern(500, 0x77);
    constexpr std::uint64_t patchOffset = 1234;
    engine.writeAt("large.bin", patchOffset, patch);

    Bytes patchedExpected = expected;
    std::memcpy(patchedExpected.data() + static_cast<std::size_t>(patchOffset),
                patch.data(), patch.size());
    CHECK(engine.readFile("large.bin") == patchedExpected);
    CHECK(engine.openGeneration(originalGeneration)->readFile("large.bin") == expected);

    const ReclaimReport overwriteReport = engine.reclaimReport();
    CHECK_EQ(overwriteReport.total_data_bytes,
             static_cast<std::uint64_t>(expected.size()) + patch.size());
    CHECK_EQ(overwriteReport.dead_data_bytes, 500ULL);
    CHECK(std::abs(overwriteReport.dead_ratio() - 500.0 / 8422.0) < 1.0e-12);

    engine.deleteFile("large.bin");
    const ReclaimReport deleteReport = engine.reclaimReport();
    CHECK_EQ(deleteReport.total_data_bytes, 8422ULL);
    CHECK_EQ(deleteReport.dead_data_bytes, 8422ULL);
    CHECK_EQ(deleteReport.live_data_bytes, 0ULL);
    CHECK(deleteReport.dead_ratio() == 1.0);
    CHECK(!engine.hasFile("large.bin"));

    auto reopened = ArchiveEngine::openOrCreate(root, config);
    CHECK_EQ(reopened->currentGeneration(), 8ULL);
    CHECK(!reopened->hasFile("large.bin"));
    CHECK(!reopened->mountReport().index_recovered);
    CHECK_EQ(reopened->mountReport().latest_generation, 8ULL);
}

void testStaleIndexPartitionCrashRecovery() {
    const fs::path root = testRoot("crash-stale-index");
    constexpr std::uint32_t blockSize = 512;
    ArchiveConfig config;
    config.block_size = blockSize;

    {
        auto dataStore = std::make_unique<FileBlockStore>(root / "data.part", blockSize);
        auto indexFile = std::make_unique<FileBlockStore>(root / "index.part", blockSize);
        auto crashIndex = std::make_unique<CrashIndexStore>(std::move(indexFile));
        CrashIndexStore* crashPointer = crashIndex.get();

        TapeMedia media(std::move(dataStore), std::move(crashIndex), blockSize);
        ArchiveEngine engine(media, config);

        engine.writeFile("alpha", makePattern(100, 1));
        engine.appendFile("alpha", makePattern(200, 2));
        CHECK_EQ(engine.currentGeneration(), 3ULL);

        crashPointer->armCrash();
        bool crashed = false;
        try {
            engine.writeFile("beta", makePattern(300, 3));
        } catch (const SimulatedPowerLoss&) {
            crashed = true;
        } catch (const std::exception& error) {
            std::cerr << "unexpected crash-path exception: " << error.what() << '\n';
        }
        CHECK(crashed);
    }

    auto recovered = ArchiveEngine::openOrCreate(root, config);
    const MountReport& report = recovered->mountReport();
    CHECK_EQ(report.latest_generation, 4ULL);
    CHECK_EQ(report.index_generation, 3ULL);
    CHECK(report.index_recovered);
    CHECK(!report.orphan_truncated);
    CHECK_EQ(recovered->currentGeneration(), 4ULL);

    Bytes alphaExpected = makePattern(100, 1);
    const Bytes alphaTail = makePattern(200, 2);
    alphaExpected.insert(alphaExpected.end(), alphaTail.begin(), alphaTail.end());
    CHECK(recovered->readFile("alpha") == alphaExpected);
    CHECK(recovered->readFile("beta") == makePattern(300, 3));

    auto secondMount = ArchiveEngine::openOrCreate(root, config);
    CHECK(!secondMount->mountReport().index_recovered);
    CHECK_EQ(secondMount->mountReport().latest_generation, 4ULL);
    CHECK(secondMount->readFile("alpha") == alphaExpected);
    CHECK(secondMount->readFile("beta") == makePattern(300, 3));
}

void testOrphanDataTailTruncation() {
    const fs::path root = testRoot("orphan-tail");
    constexpr std::uint32_t blockSize = 256;
    ArchiveConfig config;
    config.block_size = blockSize;

    {
        TapeMedia media = TapeMedia::openFiles(root, blockSize);
        ArchiveEngine engine(media, config);
        engine.writeFile("committed", makePattern(1000, 0x33));

        const std::uint64_t blocksBeforeOrphan = media.data.blockCount();
        const Bytes orphan = makePattern(5000, 0x44);
        media.data.appendAlignedPayload(orphan);
        media.data.appendFilemark();
        media.data.sync();

        CHECK_EQ(media.data.blockCount() - blocksBeforeOrphan, 21ULL);
    }

    auto engine = ArchiveEngine::openOrCreate(root, config);
    const MountReport& report = engine->mountReport();
    CHECK(report.orphan_truncated);
    CHECK_EQ(report.truncated_blocks, 21ULL);
    CHECK_EQ(report.latest_generation, 2ULL);
    CHECK(engine->hasFile("committed"));
    CHECK(engine->readFile("committed") == makePattern(1000, 0x33));

    TapeMedia verified = TapeMedia::openFiles(root, blockSize);
    CHECK_EQ(verified.data.blockCount(), 10ULL);
    const std::vector<std::uint64_t> marks = verified.data.filemarkPositions();
    CHECK_EQ(marks.size(), 4ULL);
    CHECK_EQ(marks.back(), 9ULL);
}

void testHistoricalGenerationRollbackAndReclaim() {
    TapeMedia media = TapeMedia::inMemory(512);
    ArchiveEngine engine(media, ArchiveConfig{});

    CHECK_EQ(engine.currentGeneration(), 1ULL);
    CHECK(engine.listFiles().empty());

    const Bytes versionOne = makePattern(1200, 0x10);
    engine.writeFile("doc.txt", versionOne);
    const std::uint64_t generationTwo = engine.currentGeneration();
    CHECK_EQ(generationTwo, 2ULL);

    const Bytes versionTwoAppend = makePattern(333, 0x20);
    engine.appendFile("doc.txt", versionTwoAppend);
    const std::uint64_t generationThree = engine.currentGeneration();
    CHECK_EQ(generationThree, 3ULL);

    const Bytes patch = asBytes("PATCH_AT_50!");
    engine.writeAt("doc.txt", 50, patch);
    const std::uint64_t generationFour = engine.currentGeneration();
    CHECK_EQ(generationFour, 4ULL);

    engine.writeFile("other.bin", makePattern(77, 0x90));
    const std::uint64_t generationFive = engine.currentGeneration();
    CHECK_EQ(generationFive, 5ULL);

    engine.deleteFile("doc.txt");
    const std::uint64_t generationSix = engine.currentGeneration();
    CHECK_EQ(generationSix, 6ULL);

    auto generationOneView = engine.openGeneration(1);
    CHECK(generationOneView->listFiles().empty());

    auto generationTwoView = engine.openGeneration(generationTwo);
    CHECK(generationTwoView->hasFile("doc.txt"));
    CHECK(!generationTwoView->hasFile("other.bin"));
    CHECK(generationTwoView->readFile("doc.txt") == versionOne);

    const Bytes versionThreeExpected = concatenate(versionOne, versionTwoAppend);
    auto generationThreeView = engine.openGeneration(generationThree);
    CHECK(generationThreeView->readFile("doc.txt") == versionThreeExpected);

    Bytes versionFourExpected = versionThreeExpected;
    std::memcpy(versionFourExpected.data() + 50, patch.data(), patch.size());
    auto generationFourView = engine.openGeneration(generationFour);
    CHECK(generationFourView->readFile("doc.txt") == versionFourExpected);
    CHECK_EQ(generationFourView->fileInfo("doc.txt").extent_count, 3ULL);

    auto generationFiveView = engine.openGeneration(generationFive);
    CHECK(generationFiveView->hasFile("doc.txt"));
    CHECK(generationFiveView->hasFile("other.bin"));
    CHECK(generationFiveView->readFile("doc.txt") == versionFourExpected);
    CHECK(generationFiveView->readFile("other.bin") == makePattern(77, 0x90));

    auto generationSixView = engine.openGeneration(generationSix);
    CHECK(!generationSixView->hasFile("doc.txt"));
    CHECK(generationSixView->hasFile("other.bin"));
    CHECK(generationSixView->readFile("other.bin") == makePattern(77, 0x90));

    const std::vector<std::uint64_t> chain = engine.generationChain();
    CHECK_EQ(chain.size(), 6ULL);
    for (std::size_t i = 0; i < chain.size(); ++i) {
        CHECK_EQ(chain[i], static_cast<std::uint64_t>(i + 1));
    }

    CHECK(throwsException<GenerationError>([&] { engine.openGeneration(0); }));
    CHECK(throwsException<GenerationError>([&] { engine.openGeneration(99); }));

    const ReclaimReport historicalOverwriteReport = generationFourView->reclaimReport();
    CHECK_EQ(historicalOverwriteReport.generation, 4ULL);
    CHECK_EQ(historicalOverwriteReport.total_data_bytes, 1545ULL);
    CHECK_EQ(historicalOverwriteReport.dead_data_bytes, 12ULL);
    CHECK_EQ(historicalOverwriteReport.live_data_bytes, 1533ULL);

    const ReclaimReport deletionReport = generationSixView->reclaimReport();
    CHECK_EQ(deletionReport.generation, 6ULL);
    CHECK_EQ(deletionReport.total_data_bytes, 1622ULL);
    CHECK_EQ(deletionReport.dead_data_bytes, 1545ULL);
    CHECK_EQ(deletionReport.live_data_bytes, 77ULL);
    CHECK(std::abs(deletionReport.dead_ratio() - 1545.0 / 1622.0) < 1.0e-12);

    engine.writeFile("greeting.txt", std::string("hello-tape"));
    CHECK_EQ(engine.currentGeneration(), 7ULL);
    CHECK(engine.readFileString("greeting.txt") == "hello-tape");
    engine.appendFile("greeting.txt", std::string(" world"));
    CHECK_EQ(engine.currentGeneration(), 8ULL);
    CHECK(engine.readFileString("greeting.txt") == "hello-tape world");
}

void runTest(const char* name, void (*test)()) {
    std::cout << "[RUN] " << name << '\n';
    try {
        test();
    } catch (const std::exception& error) {
        std::cerr << "[FATAL] " << name << " threw: " << error.what() << '\n';
        ++g_failures;
    }
}

} // namespace

int main() {
    runTest("block-layer-and-illegal-overwrite", testBlockLayerAndIllegalOverwrite);
    runTest("large-file-discontinuous-extents", testLargeFileAcrossDiscontinuousExtents);
    runTest("stale-index-partition-crash-recovery", testStaleIndexPartitionCrashRecovery);
    runTest("orphan-data-tail-truncation", testOrphanDataTailTruncation);
    runTest("historical-generation-rollback-reclaim",
            testHistoricalGenerationRollbackAndReclaim);

    if (g_failures == 0) {
        std::cout << "All lto_archive tests passed.\n";
        return 0;
    }
    std::cerr << g_failures << " check(s) failed.\n";
    return 1;
}
