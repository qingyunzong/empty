#include "dm_snapshot/snapshot.hpp"

#include <cstring>
#include <stdexcept>

namespace dmsnap {

OriginVolume::OriginVolume(ByteDevice& device, std::uint32_t chunk_size)
    : device_(device), chunk_size_(chunk_size) {
    if (chunk_size == 0) {
        throw DmsnapError("origin chunk_size must be non-zero");
    }
}

void OriginVolume::readChunk(std::uint64_t chunk_id, std::uint8_t* out) const {
    const std::size_t offset =
        static_cast<std::size_t>(chunk_id) * chunk_size_;
    device_.readBytes(offset, out, chunk_size_);
}

void OriginVolume::writeChunk(std::uint64_t chunk_id,
                              const std::uint8_t* data) {
    const std::size_t offset =
        static_cast<std::size_t>(chunk_id) * chunk_size_;
    device_.writeBytes(offset, data, chunk_size_);
    device_.flush();
}

Snapshot::Snapshot(ByteDevice& cow_device, OriginVolume& origin,
                   std::unique_ptr<ExceptionStore> store)
    : cow_device_(cow_device),
      origin_(origin),
      store_(std::move(store)) {}

std::unique_ptr<Snapshot> Snapshot::create(ByteDevice& cow_device,
                                              OriginVolume& origin,
                                              std::uint32_t m) {
    auto store = ExceptionStore::format(cow_device, origin.chunkSize(), m);
    return std::unique_ptr<Snapshot>(
        new Snapshot(cow_device, origin, std::move(store)));
}

std::unique_ptr<Snapshot> Snapshot::reopen(ByteDevice& cow_device,
                                           OriginVolume& origin,
                                           RecoveryReport* report) {
    OpenOptions options;
    options.origin_chunk_count = origin.chunkCount();
    auto store = ExceptionStore::open(cow_device, options, report);
    return std::unique_ptr<Snapshot>(
        new Snapshot(cow_device, origin, std::move(store)));
}

bool Snapshot::readChunk(std::uint64_t chunk_id, std::uint8_t* out) const {
    ExceptionEntry entry;
    if (store_->lookup(chunk_id, entry)) {
        const std::size_t offset =
            static_cast<std::size_t>(entry.new_chunk) * store_->chunkSize();
        cow_device_.readBytes(offset, out, store_->chunkSize());
        return true;
    }
    origin_.readChunk(chunk_id, out);
    return false;
}

void Snapshot::protectChunk(std::uint64_t chunk_id) {
    ExceptionEntry existing;
    if (store_->lookup(chunk_id, existing)) {
        // This snapshot already preserved the pre-overwrite block.
        return;
    }

    const std::uint32_t chunk_size = store_->chunkSize();
    std::vector<std::uint8_t> old_block(chunk_size);
    origin_.readChunk(chunk_id, old_block.data());

    const SlotLocation slot = store_->allocateSlot();

    // Step 1: persist the old origin block into the paired data chunk.
    const std::size_t data_offset =
        static_cast<std::size_t>(slot.data_chunk) * chunk_size;
    cow_device_.writeBytes(data_offset, old_block.data(), chunk_size);
    cow_device_.flush();

    // Step 2: commit the (old, new) exception record.
    store_->appendRecord(slot, chunk_id);
}

void Snapshot::writeOriginChunk(std::uint64_t chunk_id,
                                 const std::uint8_t* data) {
    protectChunk(chunk_id);
    origin_.writeChunk(chunk_id, data);
}

std::size_t Snapshot::merge() {
    // Copy the ordered table so zeroRecord() can mutate the live table while
    // we walk the snapshot in reverse append order.
    const std::vector<LiveEntry> plan = store_->orderedEntries();
    const std::uint32_t chunk_size = store_->chunkSize();
    std::size_t merged = 0;

    for (auto it = plan.rbegin(); it != plan.rend(); ++it) {
        const LiveEntry& live = *it;

        // Write the preserved old block back to the origin first.
        std::vector<std::uint8_t> restored(chunk_size);
        const std::size_t data_offset =
            static_cast<std::size_t>(live.slot.data_chunk) * chunk_size;
        cow_device_.readBytes(data_offset, restored.data(), chunk_size);
        origin_.writeChunk(live.entry.old_chunk, restored.data());

        // Atomic commit marker: zero the exception record. A crash before
        // this point leaves the record live and the writeback is retried
        // (same bytes, idempotent); a crash after it skips the block on resume.
        store_->zeroRecord(live.slot);
        ++merged;
    }
    return merged;
}

SnapshotFleet::SnapshotFleet(OriginVolume& origin) : origin_(origin) {}

Snapshot& SnapshotFleet::addSnapshot(ByteDevice& cow_device,
                                     std::uint32_t m) {
    auto snapshot = Snapshot::create(cow_device, origin_, m);
    snapshots_.push_back(std::move(snapshot));
    return *snapshots_.back();
}

Snapshot& SnapshotFleet::reopenSnapshot(ByteDevice& cow_device,
                                         RecoveryReport* report) {
    auto snapshot = Snapshot::reopen(cow_device, origin_, report);
    snapshots_.push_back(std::move(snapshot));
    return *snapshots_.back();
}

std::vector<Snapshot*> SnapshotFleet::snapshots() const {
    std::vector<Snapshot*> result;
    result.reserve(snapshots_.size());
    for (const auto& snapshot : snapshots_) {
        result.push_back(snapshot.get());
    }
    return result;
}

void SnapshotFleet::writeOriginChunk(std::uint64_t chunk_id,
                                      const std::uint8_t* data) {
    std::lock_guard<std::mutex> lock(mutex_);
    // COW-protect every independent snapshot against the still-old origin.
    for (auto& snapshot : snapshots_) {
        snapshot->protectChunk(chunk_id);
    }
    // Apply the overwrite to the shared origin exactly once.
    origin_.writeChunk(chunk_id, data);
}

}  // namespace dmsnap
