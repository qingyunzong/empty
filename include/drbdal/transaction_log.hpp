#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include "drbdal/storage.hpp"
#include "drbdal/types.hpp"

namespace drbdal {

struct SlotExtent {
    uint32_t slot = 0;
    ExtentId extent = 0;
};

struct RecoveryResult {
    // Final slot -> extent mapping reconstructed from the AL ring.
    std::vector<SlotExtent> slot_mappings;
    // Deduplicated set of active extents at crash time.
    std::vector<ExtentId> active_extents;
    // Highest valid transaction sequence observed.
    uint64_t max_sequence = 0;
    // Number of valid transactions replayed.
    uint64_t valid_transactions = 0;
};

// Fixed-size ring of AL transactions backed by an IAlStorage.
class AlTransactionLog {
public:
    AlTransactionLog(std::shared_ptr<IAlStorage> storage, uint32_t ring_slots);

    // Formats an empty storage (header + zeroed record area).
    void initialize();

    // Validates the header and loads the last committed sequence.
    void open();

    uint32_t ringSlots() const noexcept;
    uint64_t nextSequence() const noexcept;

    // Appends a swap transaction into the next ring position and persists it.
    // outgoing == kInvalidExtent means the slot was previously free.
    uint64_t append(uint32_t slot, ExtentId incoming, ExtentId outgoing);

    // Scans the ring, validates magic/CRC32C and replays transactions in
    // sequence order to reconstruct the pre-crash active extent set.
    RecoveryResult recover();

    static uint64_t recordOffset(uint32_t ring_index);

private:
    struct StoredRecord {
        uint64_t sequence;
        uint32_t slot;
        ExtentId incoming;
        ExtentId outgoing;
    };

    void writeHeader(uint64_t last_sequence);
    void readHeader();
    static bool decodeRecord(const uint8_t* in, StoredRecord& record);

    std::shared_ptr<IAlStorage> storage_;
    uint32_t ring_slots_;
    uint64_t next_sequence_;
};

}  // namespace drbdal
