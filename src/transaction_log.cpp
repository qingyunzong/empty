#include "drbdal/transaction_log.hpp"

#include "drbdal/crc32c.hpp"
#include "drbdal/types.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <set>

namespace drbdal {
namespace {

void putLe32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value & 0xFFu);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

void putLe64(uint8_t* p, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((value >> (8 * i)) & 0xFFu);
    }
}

uint32_t getLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t getLe64(const uint8_t* p) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(p[i]) << (8 * i);
    }
    return value;
}

}  // namespace

AlTransactionLog::AlTransactionLog(std::shared_ptr<IAlStorage> storage,
                                   uint32_t ring_slots)
    : storage_(std::move(storage)),
      ring_slots_(ring_slots),
      next_sequence_(1u) {
    if (ring_slots_ == 0u) {
        throw AlError(AlStatus::InvalidArgument, "ring must have >= 1 slot");
    }
}

uint32_t AlTransactionLog::ringSlots() const noexcept {
    return ring_slots_;
}

uint64_t AlTransactionLog::nextSequence() const noexcept {
    return next_sequence_;
}

uint64_t AlTransactionLog::recordOffset(uint32_t ring_index) {
    return static_cast<uint64_t>(kAlHeaderSize) +
           static_cast<uint64_t>(ring_index) *
               static_cast<uint64_t>(kAlRecordSize);
}

void AlTransactionLog::writeHeader(uint64_t last_sequence) {
    std::array<uint8_t, kAlHeaderSize> header{};
    putLe32(header.data() + 0, kAlHeaderMagic);
    putLe32(header.data() + 4, kAlFormatVersion);
    putLe32(header.data() + 8, ring_slots_);
    putLe32(header.data() + 12, 0u);
    putLe64(header.data() + 16, last_sequence);
    const uint32_t crc =
        crc32c(header.data(), 24u);  // crc field (bytes 24..27) left zero
    putLe32(header.data() + 24, crc);
    storage_->write(0u, header.data(), header.size());
}

void AlTransactionLog::readHeader() {
    std::array<uint8_t, kAlHeaderSize> header{};
    storage_->read(0u, header.data(), header.size());
    if (getLe32(header.data() + 0) != kAlHeaderMagic) {
        throw AlError(AlStatus::CorruptLog, "bad AL header magic");
    }
    if (getLe32(header.data() + 4) != kAlFormatVersion) {
        throw AlError(AlStatus::CorruptLog, "unsupported AL format version");
    }
    if (getLe32(header.data() + 8) != ring_slots_) {
        throw AlError(AlStatus::CorruptLog, "AL ring size mismatch");
    }
    const uint32_t stored_crc = getLe32(header.data() + 24);
    putLe32(header.data() + 24, 0u);
    const uint32_t actual_crc = crc32c(header.data(), 24u);
    if (stored_crc != actual_crc) {
        throw AlError(AlStatus::CorruptLog, "AL header CRC mismatch");
    }
    next_sequence_ = getLe64(header.data() + 16) + 1u;
}

void AlTransactionLog::initialize() {
    if (storage_->capacity() < alStorageSize(ring_slots_)) {
        throw AlError(AlStatus::InvalidArgument, "AL storage too small");
    }
    writeHeader(0u);
    const std::vector<uint8_t> zeroes(kAlRecordSize, 0u);
    for (uint32_t i = 0; i < ring_slots_; ++i) {
        storage_->write(recordOffset(i), zeroes.data(), zeroes.size());
    }
    storage_->flush();
    next_sequence_ = 1u;
}

void AlTransactionLog::open() {
    if (storage_->capacity() < alStorageSize(ring_slots_)) {
        throw AlError(AlStatus::InvalidArgument, "AL storage too small");
    }
    readHeader();
}

bool AlTransactionLog::decodeRecord(const uint8_t* in, StoredRecord& record) {
    if (getLe32(in + 0) != kAlRecordMagic) {
        return false;
    }
    if (getLe32(in + 4) != kAlFormatVersion) {
        return false;
    }
    const uint32_t stored_crc = getLe32(in + 28);
    std::array<uint8_t, kAlRecordSize> raw{};
    std::memcpy(raw.data(), in, kAlRecordSize);
    putLe32(raw.data() + 28, 0u);
    if (crc32c(raw.data(), kAlRecordSize) != stored_crc) {
        return false;
    }
    record.sequence = getLe64(in + 8);
    record.slot = getLe32(in + 16);
    record.incoming = getLe64(in + 20);
    record.outgoing = getLe64(in + 32);
    return true;
}

uint64_t AlTransactionLog::append(uint32_t slot, ExtentId incoming,
                                  ExtentId outgoing) {
    if (slot >= ring_slots_) {
        throw AlError(AlStatus::InvalidArgument, "AL slot index out of range");
    }
    const uint64_t sequence = next_sequence_;

    std::array<uint8_t, kAlRecordSize> raw{};
    putLe32(raw.data() + 0, kAlRecordMagic);
    putLe32(raw.data() + 4, kAlFormatVersion);
    putLe64(raw.data() + 8, sequence);
    putLe32(raw.data() + 16, slot);
    putLe64(raw.data() + 20, incoming);
    putLe64(raw.data() + 32, outgoing);
    // CRC over the whole record with the crc field (bytes 28..31) zeroed.
    const uint32_t crc = crc32c(raw.data(), kAlRecordSize);
    putLe32(raw.data() + 28, crc);

    const uint32_t ring_index =
        static_cast<uint32_t>((sequence - 1u) %
                              static_cast<uint64_t>(ring_slots_));
    // Header first (commit point), then the ring record, then durability.
    writeHeader(sequence);
    storage_->write(recordOffset(ring_index), raw.data(), raw.size());
    storage_->flush();

    next_sequence_ = sequence + 1u;
    return sequence;
}

RecoveryResult AlTransactionLog::recover() {
    struct RawWithIndex {
        StoredRecord record;
        uint32_t ring_index;
    };
    std::vector<RawWithIndex> valid;
    valid.reserve(ring_slots_);

    std::array<uint8_t, kAlRecordSize> raw{};
    for (uint32_t i = 0; i < ring_slots_; ++i) {
        storage_->read(recordOffset(i), raw.data(), raw.size());
        StoredRecord record{};
        if (decodeRecord(raw.data(), record)) {
            if (record.slot >= ring_slots_) {
                throw AlError(AlStatus::CorruptLog,
                              "replayed AL slot out of range");
            }
            if (record.sequence == 0u) {
                throw AlError(AlStatus::CorruptLog,
                              "replayed AL sequence must be positive");
            }
            valid.push_back(RawWithIndex{record, i});
        }
    }

    RecoveryResult result;
    if (valid.empty()) {
        result.max_sequence = 0u;
        return result;
    }

    std::sort(valid.begin(), valid.end(),
              [](const RawWithIndex& a, const RawWithIndex& b) {
                  return a.record.sequence < b.record.sequence;
              });

    const uint64_t max_sequence = valid.back().record.sequence;
    const uint64_t window =
        max_sequence >= static_cast<uint64_t>(ring_slots_)
            ? max_sequence - static_cast<uint64_t>(ring_slots_) + 1u
            : 1u;
    std::set<uint64_t> seen_sequences;
    for (const RawWithIndex& item : valid) {
        const StoredRecord& record = item.record;
        if (record.sequence < window) {
            throw AlError(AlStatus::CorruptLog,
                          "stale AL record outside ring window");
        }
        if (!seen_sequences.insert(record.sequence).second) {
            throw AlError(AlStatus::CorruptLog,
                          "duplicate AL transaction sequence");
        }
        const uint32_t expected_index =
            static_cast<uint32_t>((record.sequence - 1u) %
                                  static_cast<uint64_t>(ring_slots_));
        if (expected_index != item.ring_index) {
            throw AlError(AlStatus::CorruptLog,
                          "AL record found at wrong ring position");
        }
    }

    // Replay in sequence order: each transaction overwrites one slot mapping.
    std::map<uint32_t, ExtentId> slot_map;
    std::set<ExtentId> active;
    uint64_t expected = window;
    for (const RawWithIndex& item : valid) {
        const StoredRecord& record = item.record;
        if (record.sequence != expected) {
            throw AlError(AlStatus::CorruptLog,
                          "gap detected in AL transaction sequence");
        }
        ++expected;
        slot_map[record.slot] = record.incoming;
        active.insert(record.incoming);
        if (record.outgoing != kInvalidExtent) {
            active.erase(record.outgoing);
        }
    }

    result.max_sequence = max_sequence;
    result.valid_transactions = static_cast<uint64_t>(valid.size());
    result.slot_mappings.reserve(slot_map.size());
    for (const auto& entry : slot_map) {
        result.slot_mappings.push_back(SlotExtent{entry.first, entry.second});
    }
    result.active_extents.assign(active.begin(), active.end());
    return result;
}

}  // namespace drbdal
