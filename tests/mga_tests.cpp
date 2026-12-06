#include "mga/mga.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace mga;

int failures = 0;

#define CHECK(condition)                                                         \
    do {                                                                         \
        if (!(condition)) {                                                      \
            std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: "        \
                      << #condition << '\n';                                     \
            ++failures;                                                          \
        }                                                                        \
    } while (false)

std::vector<std::uint8_t> makePayload(std::size_t size, std::uint8_t seed) {
    std::vector<std::uint8_t> payload(size, 0U);
    for (std::size_t index = 0; index < size; ++index) {
        payload[index] = static_cast<std::uint8_t>(
            (seed + static_cast<std::uint8_t>(index * 17U)) & 0xFFU);
    }
    return payload;
}

void testTIPPagePackingAndWatermarks() {
    TIPManager tips(5);
    std::vector<TransactionId> ids;
    for (int index = 0; index < 5; ++index) {
        ids.push_back(tips.beginTransaction());
    }
    CHECK(ids.size() == 5U);
    CHECK(ids[0] == 1U);
    CHECK(ids[4] == 5U);

    tips.commitTransaction(ids[0]);
    tips.prepareTransaction(ids[1]);
    tips.markTransactionDead(ids[2]);
    tips.commitTransaction(ids[4]);

    CHECK(tips.status(ids[0]) == TransactionStatus::Committed);
    CHECK(tips.status(ids[1]) == TransactionStatus::Limbo);
    CHECK(tips.status(ids[2]) == TransactionStatus::Dead);
    CHECK(tips.status(ids[3]) == TransactionStatus::Active);
    CHECK(tips.status(ids[4]) == TransactionStatus::Committed);
    CHECK(tips.status(ids[4]) == TransactionStatus::Committed);

    const std::vector<std::uint8_t> bitmap = tips.tipPageBitmap(0);
    CHECK(bitmap.size() == 2U);
    CHECK(bitmap[0] == 0x27U);
    CHECK(bitmap[1] == 0x03U);

    Watermarks marks = tips.watermarks();
    CHECK(marks.oldestActive == 4U);
    CHECK(marks.oldestInteresting == 2U);
    CHECK(marks.oldestSnapshot == 6U);

    CHECK(tips.deadTransactions().size() == 1U);
    CHECK(tips.deadTransactions()[0] == ids[2]);

    std::shared_ptr<Snapshot> snapshot = tips.acquireSnapshot(ids[3]);
    marks = tips.watermarks();
    CHECK(marks.oldestSnapshot == 4U);
    CHECK(snapshot->ownerTransaction() == 4U);
    CHECK(snapshot->horizon() == 6U);
    CHECK(snapshot->canSee(1U));
    CHECK(!snapshot->canSee(2U));
    CHECK(snapshot->canSee(4U));

    tips.markDeadCleaned(ids[2]);
    CHECK(tips.isDeadCleaned(ids[2]));
    CHECK(tips.deadTransactions().empty());
    marks = tips.watermarks();
    CHECK(marks.oldestInteresting == 2U);

    snapshot.reset();
    marks = tips.watermarks();
    CHECK(marks.oldestSnapshot == 6U);

    tips.commitTransaction(ids[1]);
    marks = tips.watermarks();
    CHECK(marks.oldestInteresting == 4U);
    tips.commitTransaction(ids[3]);
    marks = tips.watermarks();
    CHECK(marks.oldestActive == 6U);
    CHECK(marks.oldestInteresting == 6U);
    CHECK(marks.nextTransaction == 6U);

    TIPManager paged(4);
    std::vector<TransactionId> pagedIds;
    for (int index = 0; index < 9; ++index) {
        pagedIds.push_back(paged.beginTransaction());
    }
    CHECK(paged.pageCount() == 3U);
    CHECK(paged.tipPageBitmap(0).size() == 1U);
    CHECK(paged.tipPageBitmap(1).size() == 1U);
    CHECK(paged.tipPageBitmap(2).size() == 1U);
    paged.commitTransaction(pagedIds[4]);
    paged.markTransactionDead(pagedIds[8]);
    CHECK(paged.status(pagedIds[3]) == TransactionStatus::Active);
    CHECK(paged.status(pagedIds[4]) == TransactionStatus::Committed);
    CHECK(paged.status(pagedIds[7]) == TransactionStatus::Active);
    CHECK(paged.status(pagedIds[8]) == TransactionStatus::Dead);
    marks = paged.watermarks();
    CHECK(marks.oldestActive == 1U);
    CHECK(marks.oldestInteresting == 1U);
}

void testDeltaCodec() {
    const std::vector<std::uint8_t> older = makePayload(128U, 1U);
    std::vector<std::uint8_t> newer = older;
    newer[7] = 0xFAU;
    newer[119] = 0xCEU;

    const std::vector<std::uint8_t> encoded = DeltaCodec::create(older, newer);
    const DeltaInfo info = DeltaCodec::inspect(encoded);
    CHECK(info.oldSize == older.size());
    CHECK(info.literalBytes == 2U);
    CHECK(info.encodedSize == encoded.size());
    CHECK(DeltaCodec::apply(encoded, newer) == older);

    const std::vector<std::uint8_t> inserted = makePayload(141U, 3U);
    const std::vector<std::uint8_t> insertDelta = DeltaCodec::create(older, inserted);
    CHECK(DeltaCodec::apply(insertDelta, inserted) == older);

    const std::vector<std::uint8_t> shorter = makePayload(73U, 5U);
    const std::vector<std::uint8_t> shrinkDelta = DeltaCodec::create(older, shorter);
    CHECK(DeltaCodec::apply(shrinkDelta, shorter) == older);

    const std::vector<std::uint8_t> empty;
    const std::vector<std::uint8_t> emptyDelta = DeltaCodec::create(older, empty);
    CHECK(DeltaCodec::apply(emptyDelta, empty) == older);
    const std::vector<std::uint8_t> grownDelta = DeltaCodec::create(empty, older);
    CHECK(DeltaCodec::apply(grownDelta, older).empty());

    const DeltaPatch patch = DeltaPatch::create(older, newer);
    CHECK(patch.size() == encoded.size());
    CHECK(patch.apply(newer) == older);
    CHECK(patch.info().literalBytes == 2U);

    std::vector<std::uint8_t> truncated = encoded;
    truncated.pop_back();
    bool threw = false;
    try {
        (void)DeltaCodec::apply(truncated, newer);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

void testTwoPhaseCommitAndDeadVersions() {
    EngineOptions options;
    options.cooperativeGarbageCollectionOnRead = false;
    Engine database(options);

    const TransactionId creator = database.beginTransaction();
    const std::vector<std::uint8_t> base = makePayload(96U, 11U);
    const RecordId record = database.createRecord(creator, base);
    database.commitTransaction(creator);

    const TransactionId prepared = database.beginTransaction();
    std::vector<std::uint8_t> preparedImage = base;
    preparedImage[13] = 0xA5U;
    const UpdateInfo preparedUpdate =
        database.updateRecord(record, prepared, preparedImage);
    CHECK(preparedUpdate.literalBytes == 1U);

    database.prepareTransaction(prepared);
    CHECK(database.tipManager().status(prepared) == TransactionStatus::Limbo);
    CHECK(database.recordVersionCount(record) == 2U);

    Watermarks marks = database.watermarks();
    CHECK(marks.oldestInteresting == prepared);

    const TransactionId duringLimbo = database.beginTransaction();
    const auto beforeResolution = database.readRecord(record, duringLimbo);
    CHECK(beforeResolution.has_value());
    CHECK(beforeResolution.value() == base);
    marks = database.watermarks();
    CHECK(marks.oldestSnapshot == duringLimbo);

    database.commitTransaction(prepared);
    CHECK(database.tipManager().status(prepared) == TransactionStatus::Committed);
    const auto stillOld = database.readRecord(record, duringLimbo);
    CHECK(stillOld.has_value());
    CHECK(stillOld.value() == base);

    const TransactionId afterCommit = database.beginTransaction();
    const auto afterLimboCommit = database.readRecord(record, afterCommit);
    CHECK(afterLimboCommit.has_value());
    CHECK(afterLimboCommit.value() == preparedImage);
    database.commitTransaction(afterCommit);
    database.commitTransaction(duringLimbo);

    const std::size_t versionsBeforeDead = database.recordVersionCount(record);
    CHECK(versionsBeforeDead >= 2U);

    const TransactionId rolledBack = database.beginTransaction(IsolationLevel::ReadCommitted);
    std::vector<std::uint8_t> dirtyImage = preparedImage;
    dirtyImage[42] = 0x5AU;
    (void)database.updateRecord(record, rolledBack, dirtyImage);
    const GarbageCollectionStats rollbackStats = database.rollbackTransaction(rolledBack);
    CHECK(database.tipManager().status(rolledBack) == TransactionStatus::Dead);
    CHECK(database.tipManager().isDeadCleaned(rolledBack));
    CHECK(rollbackStats.deadVersionsReclaimed >= 1U);
    CHECK(rollbackStats.deadTransactionsSwept >= 1U);
    CHECK(rollbackStats.oitAdvanced);
    CHECK(database.tipManager().deadTransactions().empty());
    CHECK(database.recordVersionCount(record) == 1U);

    const TransactionId crashVictim = database.beginTransaction(IsolationLevel::ReadCommitted);
    std::vector<std::uint8_t> crashImage = preparedImage;
    crashImage[0] = 0x77U;
    (void)database.updateRecord(record, crashVictim, crashImage);
    database.markTransactionDead(crashVictim);
    CHECK(database.tipManager().status(crashVictim) == TransactionStatus::Dead);
    CHECK(database.tipManager().deadTransactions().size() == 1U);
    const GarbageCollectionStats recoveryStats = database.recoverCrashedTransactions();
    CHECK(recoveryStats.deadVersionsReclaimed >= 1U);
    CHECK(recoveryStats.deadTransactionsSwept >= 1U);
    CHECK(database.recordVersionCount(record) == 1U);

    const TransactionId finalReader = database.beginTransaction();
    const auto finalImage = database.readRecord(record, finalReader);
    CHECK(finalImage.has_value());
    CHECK(finalImage.value() == preparedImage);
    database.commitTransaction(finalReader);

    const TransactionId recordCreator = database.beginTransaction(IsolationLevel::ReadCommitted);
    (void)database.createRecord(recordCreator, makePayload(8U, 1U));
    const GarbageCollectionStats creationRollback = database.rollbackTransaction(recordCreator);
    CHECK(creationRollback.recordsRemoved >= 1U);
}

void testFiftyUpdatesWithConcurrentSnapshots() {
    Engine database;
    const TransactionId creator = database.beginTransaction();
    std::vector<std::uint8_t> current = makePayload(256U, 0U);
    const RecordId record = database.createRecord(creator, current);
    database.commitTransaction(creator);

    constexpr int updateCount = 50;
    std::vector<TransactionId> snapshots;
    std::vector<std::vector<std::uint8_t>> expected;
    snapshots.reserve(static_cast<std::size_t>(updateCount));
    expected.reserve(static_cast<std::size_t>(updateCount));

    for (int update = 0; update < updateCount; ++update) {
        const TransactionId snapshot = database.beginTransaction();
        const auto visible = database.readRecord(record, snapshot);
        CHECK(visible.has_value());
        if (!visible.has_value()) {
            return;
        }
        CHECK(visible.value() == current);
        expected.push_back(visible.value());
        snapshots.push_back(snapshot);

        const TransactionId writer =
            database.beginTransaction(IsolationLevel::ReadCommitted);
        const std::size_t offset = static_cast<std::size_t>(update % 8) * 4U;
        current[offset] = static_cast<std::uint8_t>(update + 1);
        const UpdateInfo info = database.updateRecord(record, writer, current);
        CHECK(info.literalBytes == 1U);
        database.commitTransaction(writer);
    }

    CHECK(database.recordVersionCount(record) ==
          static_cast<std::size_t>(updateCount + 1));
    const Watermarks pinned = database.watermarks();
    CHECK(pinned.oldestSnapshot == snapshots.front());
    CHECK(pinned.oldestActive == snapshots.front());

    std::atomic<bool> concurrentFailure{false};
    std::vector<std::thread> readers;
    for (int worker = 0; worker < 4; ++worker) {
        readers.emplace_back([&database, &record, &snapshots, &expected, &concurrentFailure,
                              worker]() {
            for (std::size_t index = static_cast<std::size_t>(worker);
                 index < snapshots.size();
                 index += 4U) {
                const auto visible = database.readRecord(record, snapshots[index]);
                if (!visible.has_value() || visible.value() != expected[index]) {
                    concurrentFailure.store(true);
                }
            }
        });
    }
    for (auto& reader : readers) {
        reader.join();
    }
    CHECK(!concurrentFailure.load());
    CHECK(database.recordVersionCount(record) ==
          static_cast<std::size_t>(updateCount + 1));

    for (TransactionId snapshot : snapshots) {
        database.commitTransaction(snapshot);
    }

    const GarbageCollectionStats stats = database.collectGarbage();
    CHECK(stats.versionsReclaimed >= static_cast<std::size_t>(updateCount));
    CHECK(database.recordVersionCount(record) == 1U);
    const TransactionId finalReader =
        database.beginTransaction(IsolationLevel::ReadCommitted);
    const auto newest = database.readRecord(record, finalReader);
    CHECK(newest.has_value());
    CHECK(newest.value() == current);
    database.commitTransaction(finalReader);
}

void testDeadVersionInsideChainIsSplicedOut() {
    EngineOptions options;
    options.cooperativeGarbageCollectionOnRead = false;
    Engine database(options);

    const TransactionId creator = database.beginTransaction();
    const std::vector<std::uint8_t> base = makePayload(80U, 13U);
    const RecordId record = database.createRecord(creator, base);
    database.commitTransaction(creator);

    const TransactionId longReader = database.beginTransaction();
    const auto frozen = database.readRecord(record, longReader);
    CHECK(frozen.has_value());
    CHECK(frozen.value() == base);

    const TransactionId deadWriter =
        database.beginTransaction(IsolationLevel::ReadCommitted);
    std::vector<std::uint8_t> dirty = base;
    dirty[17] = 0xD1U;
    (void)database.updateRecord(record, deadWriter, dirty);
    database.markTransactionDead(deadWriter);
    CHECK(database.recordVersionCount(record) == 2U);

    const TransactionId cleanWriter =
        database.beginTransaction(IsolationLevel::ReadCommitted);
    std::vector<std::uint8_t> clean = base;
    clean[61] = 0x42U;
    const UpdateInfo cleanUpdate = database.updateRecord(record, cleanWriter, clean);
    CHECK(cleanUpdate.versionCount == 3U);
    database.commitTransaction(cleanWriter);

    const auto stillFrozen = database.readRecord(record, longReader);
    CHECK(stillFrozen.has_value());
    CHECK(stillFrozen.value() == base);

    const GarbageCollectionStats stats = database.collectGarbage();
    CHECK(stats.deadVersionsReclaimed == 1U);
    CHECK(database.recordVersionCount(record) == 2U);
    const auto afterSplice = database.readRecord(record, longReader);
    CHECK(afterSplice.has_value());
    CHECK(afterSplice.value() == base);

    database.commitTransaction(longReader);
    (void)database.collectGarbage();
    CHECK(database.recordVersionCount(record) == 1U);
    const TransactionId finalReader =
        database.beginTransaction(IsolationLevel::ReadCommitted);
    const auto newest = database.readRecord(record, finalReader);
    CHECK(newest.has_value());
    CHECK(newest.value() == clean);
    database.commitTransaction(finalReader);
}

void testLongSnapshotPinsOldVersions() {
    Engine database;
    const TransactionId creator = database.beginTransaction();
    std::vector<std::uint8_t> current = makePayload(192U, 7U);
    const RecordId record = database.createRecord(creator, current);
    database.commitTransaction(creator);

    const TransactionId longTransaction = database.beginTransaction();
    const auto frozen = database.readRecord(record, longTransaction);
    CHECK(frozen.has_value());
    const std::vector<std::uint8_t> initial = frozen.value();

    constexpr int updateCount = 30;
    for (int update = 0; update < updateCount; ++update) {
        const TransactionId writer =
            database.beginTransaction(IsolationLevel::ReadCommitted);
        const std::size_t offset =
            static_cast<std::size_t>(update % 12) * 5U;
        current[offset] = static_cast<std::uint8_t>(update + 31);
        const UpdateInfo updateInfo = database.updateRecord(record, writer, current);
        CHECK(updateInfo.literalBytes == 1U);
        database.commitTransaction(writer);
    }

    CHECK(database.recordVersionCount(record) ==
          static_cast<std::size_t>(updateCount + 1));
    Watermarks marks = database.watermarks();
    CHECK(marks.oldestSnapshot == longTransaction);
    CHECK(marks.oldestActive == longTransaction);

    const auto longRead = database.readRecord(record, longTransaction);
    CHECK(longRead.has_value());
    CHECK(longRead.value() == initial);
    CHECK(database.recordVersionCount(record) ==
          static_cast<std::size_t>(updateCount + 1));

    const GarbageCollectionStats pinnedStats = database.collectGarbage();
    CHECK(pinnedStats.versionsReclaimed == 0U);
    CHECK(database.recordVersionCount(record) ==
          static_cast<std::size_t>(updateCount + 1));

    database.commitTransaction(longTransaction);
    marks = database.watermarks();
    CHECK(marks.oldestSnapshot == marks.nextTransaction);
    const GarbageCollectionStats releasedStats = database.collectGarbage();
    CHECK(releasedStats.versionsReclaimed >= static_cast<std::size_t>(updateCount));
    CHECK(database.recordVersionCount(record) == 1U);
    CHECK(database.watermarks().oldestActive == database.watermarks().nextTransaction);
    CHECK(database.watermarks().oldestInteresting ==
          database.watermarks().nextTransaction);
}

void testBackgroundCollector() {
    EngineOptions options;
    options.cooperativeGarbageCollectionOnRead = false;
    Engine database(options);
    const TransactionId creator = database.beginTransaction();
    const RecordId record = database.createRecord(creator, makePayload(64U, 2U));
    database.commitTransaction(creator);

    database.startBackgroundCollection(std::chrono::milliseconds(5));
    CHECK(database.backgroundCollectionRunning());
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    database.stopBackgroundCollection();
    CHECK(!database.backgroundCollectionRunning());
    CHECK(database.recordExists(record));
}

}

int main() {
    testTIPPagePackingAndWatermarks();
    testDeltaCodec();
    testTwoPhaseCommitAndDeadVersions();
    testFiftyUpdatesWithConcurrentSnapshots();
    testDeadVersionInsideChainIsSplicedOut();
    testLongSnapshotPinsOldVersions();
    testBackgroundCollector();

    if (failures != 0) {
        std::cerr << failures << " test check(s) failed\n";
        return 1;
    }
    std::cout << "all MGA tests passed\n";
    return 0;
}
