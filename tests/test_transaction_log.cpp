#include "test_framework.hpp"

#include <memory>
#include <vector>

#include "drbdal/storage.hpp"
#include "drbdal/transaction_log.hpp"
#include "drbdal/types.hpp"
#include "drbdal/uuid.hpp"

namespace {

std::shared_ptr<drbdal::MemoryAlStorage> makeStorage(uint32_t ring_slots) {
    return std::make_shared<drbdal::MemoryAlStorage>(
        drbdal::alStorageSize(ring_slots));
}

}  // namespace

TEST_CASE(transaction_log_empty_recovery) {
    auto storage = makeStorage(4u);
    drbdal::AlTransactionLog log(storage, 4u);
    log.initialize();
    drbdal::RecoveryResult result = log.recover();
    CHECK_EQ(result.valid_transactions, 0u);
    CHECK_TRUE(result.active_extents.empty());
    CHECK_EQ(result.max_sequence, 0u);
}

TEST_CASE(transaction_log_swap_and_recover) {
    auto storage = makeStorage(4u);
    drbdal::AlTransactionLog log(storage, 4u);
    log.initialize();
    log.append(0u, 100u, drbdal::kInvalidExtent);
    log.append(1u, 200u, drbdal::kInvalidExtent);
    log.append(2u, 300u, drbdal::kInvalidExtent);

    drbdal::AlTransactionLog reopened(storage, 4u);
    reopened.open();
    CHECK_EQ(reopened.nextSequence(), 4u);
    drbdal::RecoveryResult result = reopened.recover();
    CHECK_EQ(result.max_sequence, 3u);
    CHECK_EQ(result.valid_transactions, 3u);
    CHECK_EQ(result.active_extents.size(), 3u);
    CHECK_EQ(result.active_extents[0], 100u);
    CHECK_EQ(result.active_extents[1], 200u);
    CHECK_EQ(result.active_extents[2], 300u);
}

TEST_CASE(transaction_log_ring_wrap_rebuilds_latest_mapping) {
    auto storage = makeStorage(3u);
    drbdal::AlTransactionLog log(storage, 3u);
    log.initialize();
    log.append(0u, 10u, drbdal::kInvalidExtent);
    log.append(1u, 20u, drbdal::kInvalidExtent);
    log.append(2u, 30u, drbdal::kInvalidExtent);
    log.append(0u, 40u, 10u);
    log.append(1u, 50u, 20u);

    drbdal::AlTransactionLog reopened(storage, 3u);
    reopened.open();
    drbdal::RecoveryResult result = reopened.recover();
    CHECK_EQ(result.max_sequence, 5u);
    CHECK_EQ(result.valid_transactions, 3u);
    CHECK_EQ(result.active_extents.size(), 3u);
    CHECK_FALSE(drbdal::containsUuid(result.active_extents, 10u));
    CHECK_FALSE(drbdal::containsUuid(result.active_extents, 20u));
    CHECK_TRUE(drbdal::containsUuid(result.active_extents, 30u));
    CHECK_TRUE(drbdal::containsUuid(result.active_extents, 40u));
    CHECK_TRUE(drbdal::containsUuid(result.active_extents, 50u));

    const drbdal::SlotExtent expected[3] = {{0u, 40u}, {1u, 50u}, {2u, 30u}};
    CHECK_EQ(result.slot_mappings.size(), 3u);
    for (uint32_t i = 0; i < 3u; ++i) {
        CHECK_EQ(result.slot_mappings[i].slot, expected[i].slot);
        CHECK_EQ(result.slot_mappings[i].extent, expected[i].extent);
    }
}

TEST_CASE(transaction_log_bad_crc_record_ignored) {
    auto storage = makeStorage(4u);
    drbdal::AlTransactionLog log(storage, 4u);
    log.initialize();
    log.append(0u, 100u, drbdal::kInvalidExtent);
    log.append(1u, 200u, drbdal::kInvalidExtent);

    const uint64_t offset =
        drbdal::AlTransactionLog::recordOffset(1u) + 20u;
    uint8_t byte = 0;
    storage->read(offset, &byte, 1u);
    byte = static_cast<uint8_t>(byte ^ 0xFFu);
    storage->write(offset, &byte, 1u);

    drbdal::AlTransactionLog reopened(storage, 4u);
    reopened.open();
    drbdal::RecoveryResult result = reopened.recover();
    CHECK_EQ(result.valid_transactions, 1u);
    CHECK_EQ(result.active_extents.size(), 1u);
    CHECK_EQ(result.active_extents[0], 100u);
}

TEST_CASE(transaction_log_torn_last_record_detects_gap) {
    auto storage = makeStorage(3u);
    drbdal::AlTransactionLog log(storage, 3u);
    log.initialize();
    log.append(0u, 10u, drbdal::kInvalidExtent);
    log.append(1u, 20u, drbdal::kInvalidExtent);
    log.append(2u, 30u, drbdal::kInvalidExtent);
    log.append(0u, 40u, 10u);

    const uint64_t record_offset =
        drbdal::AlTransactionLog::recordOffset(0u);
    const std::vector<uint8_t> zeroes(drbdal::kAlRecordSize, 0u);
    storage->write(record_offset, zeroes.data(), zeroes.size());

    drbdal::AlTransactionLog reopened(storage, 3u);
    reopened.open();
    CHECK_THROWS(reopened.recover(), drbdal::AlError);
}

TEST_CASE(transaction_log_bad_header_magic_rejected) {
    auto storage = makeStorage(4u);
    drbdal::AlTransactionLog log(storage, 4u);
    log.initialize();
    const uint8_t bad = 0x5A;
    storage->write(0u, &bad, 1u);
    drbdal::AlTransactionLog reopened(storage, 4u);
    CHECK_THROWS(reopened.open(), drbdal::AlError);
}
