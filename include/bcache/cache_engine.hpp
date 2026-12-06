#pragma once

#include "bcache/bplus_tree.hpp"
#include "bcache/block_device.hpp"
#include "bcache/dirty_scanner.hpp"
#include "bcache/pi_controller.hpp"
#include "bcache/priority_allocator.hpp"
#include "bcache/types.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace bcache {

class WritebackCacheEngine {
public:
    using Generation = uint16_t;
    using IndexRecord = IntervalIndexRecord<Generation>;

    struct DebugLocation {
        BucketId bucket;
        Generation generation;
        uint32_t bucket_offset;
    };

    WritebackCacheEngine(EngineConfig config, std::unique_ptr<BlockBackingDevice> backing)
        : config_(config),
          backing_(std::move(backing)),
          allocator_(config.bucket_count, static_cast<Generation>(config.generation_wrap_margin)),
          index_(16, 16),
          scanner_(config.lba_size_bytes),
          controller_(make_pi_config(config)) {
        if (config_.bucket_count == 0 || config_.bucket_size_bytes == 0 ||
            config_.lba_size_bytes == 0) {
            throw BcacheError("bucket count and sizes must be positive");
        }
        if (config_.lba_size_bytes > config_.bucket_size_bytes ||
            config_.bucket_size_bytes % config_.lba_size_bytes != 0) {
            throw BcacheError("bucket size must be a multiple of LBA size");
        }
        if (!backing_) {
            throw BcacheError("backing device is required");
        }
        bucket_storage_.assign(
            static_cast<size_t>(config_.bucket_count) *
                static_cast<size_t>(config_.bucket_size_bytes),
            0);
    }

    const EngineConfig& config() const noexcept {
        return config_;
    }

    BlockBackingDevice& backing_device() noexcept {
        return *backing_;
    }

    WritebackPiController& writeback_controller() noexcept {
        return controller_;
    }

    void write_block(Lba lba, const std::vector<uint8_t>& payload) {
        write_range(lba, payload.data(), payload.size());
    }

    void write_range(Lba start_lba, const uint8_t* data, size_t size) {
        if (data == nullptr && size != 0) {
            throw BcacheError("null write buffer");
        }
        if (size == 0) {
            throw BcacheError("write size must be positive");
        }
        if (size % static_cast<size_t>(config_.lba_size_bytes) != 0) {
            throw BcacheError("write size must be LBA-size aligned");
        }

        const uint64_t block_count = static_cast<uint64_t>(size) / config_.lba_size_bytes;
        if (start_lba > std::numeric_limits<Lba>::max() - block_count) {
            throw BcacheError("LBA range overflow");
        }

        std::lock_guard<std::mutex> lock(mutex_);
        for (uint64_t block_index = 0; block_index < block_count; ++block_index) {
            const size_t byte_offset = static_cast<size_t>(block_index * config_.lba_size_bytes);
            write_one_block_locked(start_lba + block_index, data + byte_offset);
        }
        scanner_.mark_dirty(start_lba, block_count);
    }

    std::vector<uint8_t> read_block(Lba lba) {
        std::lock_guard<std::mutex> lock(mutex_);
        return read_one_block_locked(lba);
    }

    std::vector<uint8_t> read_range(Lba start_lba, size_t size) {
        if (size == 0 || size % static_cast<size_t>(config_.lba_size_bytes) != 0) {
            throw BcacheError("read size must be positive and LBA-size aligned");
        }
        const uint64_t block_count = static_cast<uint64_t>(size) / config_.lba_size_bytes;
        if (start_lba > std::numeric_limits<Lba>::max() - block_count) {
            throw BcacheError("LBA range overflow");
        }

        std::vector<uint8_t> result(size);
        std::lock_guard<std::mutex> lock(mutex_);
        for (uint64_t block_index = 0; block_index < block_count; ++block_index) {
            const std::vector<uint8_t> block = read_one_block_locked(start_lba + block_index);
            const size_t destination = static_cast<size_t>(block_index * config_.lba_size_bytes);
            std::memcpy(result.data() + destination, block.data(), block.size());
        }
        return result;
    }

    FlushResult flush_cycle(uint64_t budget_bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        return flush_cycle_locked(budget_bytes);
    }

    FlushResult flush_all() {
        std::lock_guard<std::mutex> lock(mutex_);
        return flush_cycle_locked(std::numeric_limits<uint64_t>::max());
    }

    FlushResult run_pi_writeback_cycle(double elapsed_seconds = 0.1) {
        std::lock_guard<std::mutex> lock(mutex_);
        controller_.update(scanner_.dirty_bytes(), elapsed_seconds);
        return flush_cycle_locked(controller_.cycle_budget_bytes());
    }

    uint64_t dirty_bytes() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return scanner_.dirty_bytes();
    }

    size_t index_size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return index_.size();
    }

    size_t gc_stale_keys() {
        std::lock_guard<std::mutex> lock(mutex_);
        return index_.gc(allocator_.table());
    }

    void decay_bucket_priorities(uint16_t step) {
        std::lock_guard<std::mutex> lock(mutex_);
        allocator_.decay_priorities(step);
    }

    std::optional<DebugLocation> debug_find_lba(Lba lba) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const IndexRecord* record = index_.find_valid_containing(lba, allocator_.table());
        if (record == nullptr) {
            return std::nullopt;
        }
        const BucketState<Generation>& state = allocator_.table()[record->bucket];
        const CacheRegion* region = find_region_const(state, lba);
        return DebugLocation{
            record->bucket,
            record->generation,
            region != nullptr ? region->bucket_offset : 0
        };
    }

    Generation debug_generation(BucketId bucket) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return allocator_.table()[bucket].generation;
    }

    void debug_force_generation(BucketId bucket, Generation generation) {
        std::lock_guard<std::mutex> lock(mutex_);
        allocator_.table().set_generation_for_test(bucket, generation);
    }

    std::vector<IndexRecord> debug_records() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return index_.collect();
    }

private:
    struct BlockFlushLocation {
        BucketId bucket;
        Lba lba;
        uint32_t bucket_offset;
    };

    mutable std::mutex mutex_;
    EngineConfig config_;
    std::unique_ptr<BlockBackingDevice> backing_;
    PriorityBucketAllocator<Generation> allocator_;
    IntervalBPlusTree<Generation> index_;
    DirtyKeyScanner scanner_;
    WritebackPiController controller_;
    std::vector<uint8_t> bucket_storage_;

    static PiWritebackConfig make_pi_config(const EngineConfig& config) {
        PiWritebackConfig pi_config;
        pi_config.target_percent = config.writeback_percent;
        pi_config.capacity_bytes =
            static_cast<double>(static_cast<uint64_t>(config.bucket_count) * config.bucket_size_bytes);
        return pi_config;
    }

    static CacheRegion* find_region(BucketState<Generation>& state, Lba lba) {
        for (CacheRegion& region : state.regions) {
            if (region.lba == lba) {
                return &region;
            }
        }
        return nullptr;
    }

    static const CacheRegion* find_region_const(const BucketState<Generation>& state, Lba lba) {
        for (const CacheRegion& region : state.regions) {
            if (region.lba == lba) {
                return &region;
            }
        }
        return nullptr;
    }

    static CacheRegion* find_region_by_offset(BucketState<Generation>& state, uint32_t offset) {
        for (CacheRegion& region : state.regions) {
            if (region.bucket_offset == offset) {
                return &region;
            }
        }
        return nullptr;
    }

    size_t bucket_data_offset(BucketId bucket, uint32_t offset) const {
        return static_cast<size_t>(bucket) * static_cast<size_t>(config_.bucket_size_bytes) +
               static_cast<size_t>(offset);
    }

    void maybe_wrap_gc_before_evict_locked(BucketId victim) {
        BucketTable<Generation>& table = allocator_.table();
        (void)victim;
        bool wrap_gc_required = false;
        for (BucketId id = 0; id < table.count(); ++id) {
            const BucketState<Generation>& state = table[id];
            if (table.wrap_gc_due(state.generation) && !table.wrap_gc_done(id)) {
                wrap_gc_required = true;
                break;
            }
        }
        if (wrap_gc_required) {
            index_.gc(table);
            for (BucketId id = 0; id < table.count(); ++id) {
                const BucketState<Generation>& state = table[id];
                if (table.wrap_gc_due(state.generation)) {
                    table.set_wrap_gc_done(id, true);
                }
            }
        }
    }

    BucketId find_fitting_bucket_locked(uint64_t block_bytes) const {
        BucketId best = kInvalidBucket;
        uint64_t best_free = std::numeric_limits<uint64_t>::max();
        for (BucketId id = 0; id < allocator_.table().count(); ++id) {
            const BucketState<Generation>& state = allocator_.table()[id];
            if (!state.allocated) {
                continue;
            }
            const uint64_t bucket_capacity = static_cast<uint64_t>(config_.bucket_size_bytes);
            const uint64_t free_bytes = bucket_capacity - state.used_bytes;
            if (free_bytes >= block_bytes && free_bytes < best_free) {
                best = id;
                best_free = free_bytes;
            }
        }
        return best;
    }

    BucketId allocate_bucket_locked(uint64_t block_bytes) {
        (void)block_bytes;
        EvictionHook hook = [this](BucketId victim) {
            this->maybe_wrap_gc_before_evict_locked(victim);
        };

        BucketId id = allocator_.acquire(hook);
        if (id == kInvalidBucket) {
            flush_cycle_locked(std::numeric_limits<uint64_t>::max());
            id = allocator_.acquire(hook);
        }
        if (id == kInvalidBucket) {
            throw BcacheError("no cache bucket is available without evicting dirty data");
        }
        return id;
    }

    void write_one_block_locked(Lba lba, const uint8_t* data) {
        const uint64_t block_bytes = config_.lba_size_bytes;
        const IndexRecord* existing = index_.find_valid_containing(lba, allocator_.table());

        if (existing != nullptr) {
            BucketState<Generation>& state = allocator_.table()[existing->bucket];
            CacheRegion* region = find_region(state, lba);
            if (region == nullptr) {
                throw BcacheError("valid index record has no physical cache region");
            }
            std::memcpy(bucket_storage_.data() + bucket_data_offset(existing->bucket, region->bucket_offset),
                        data,
                        static_cast<size_t>(block_bytes));
            if (!region->dirty) {
                region->dirty = true;
                state.dirty_bytes += block_bytes;
            }
            allocator_.mark_dirty(existing->bucket, state.dirty_bytes);
            allocator_.touch(existing->bucket);
            return;
        }

        BucketId bucket = find_fitting_bucket_locked(block_bytes);
        if (bucket == kInvalidBucket) {
            bucket = allocate_bucket_locked(block_bytes);
        }

        BucketState<Generation>& state = allocator_.table()[bucket];
        const uint32_t offset = static_cast<uint32_t>(state.used_bytes);
        CacheRegion region;
        region.lba = lba;
        region.length_bytes = block_bytes;
        region.bucket_offset = offset;
        region.dirty = true;
        state.regions.push_back(region);
        state.used_bytes += block_bytes;
        state.dirty_bytes += block_bytes;
        std::memcpy(bucket_storage_.data() + bucket_data_offset(bucket, offset),
                    data,
                    static_cast<size_t>(block_bytes));

        index_.insert(IndexRecord{
            lba,
            lba + 1,
            bucket,
            state.generation
        });
        allocator_.mark_dirty(bucket, state.dirty_bytes);
    }

    std::vector<uint8_t> read_one_block_locked(Lba lba) const {
        const uint64_t block_bytes = config_.lba_size_bytes;
        std::vector<uint8_t> result(static_cast<size_t>(block_bytes), 0);

        const IndexRecord* record = index_.find_valid_containing(lba, allocator_.table());
        if (record != nullptr) {
            const BucketState<Generation>& state = allocator_.table()[record->bucket];
            const CacheRegion* region = find_region_const(state, lba);
            if (region != nullptr) {
                std::memcpy(result.data(),
                            bucket_storage_.data() + bucket_data_offset(record->bucket, region->bucket_offset),
                            static_cast<size_t>(block_bytes));
                return result;
            }
        }

        const uint64_t backing_offset = lba * block_bytes;
        backing_->read_bytes(backing_offset, result.data(), result.size());
        return result;
    }

    FlushResult flush_cycle_locked(uint64_t budget_bytes) {
        FlushResult result;
        result.requested_bytes = budget_bytes;

        std::vector<LbaRange> batch = scanner_.take_batch(budget_bytes);
        for (const LbaRange& range : batch) {
            const uint64_t range_bytes = range.byte_size(config_.lba_size_bytes);
            std::vector<uint8_t> contiguous(static_cast<size_t>(range_bytes), 0);
            std::vector<BlockFlushLocation> locations;
            locations.reserve(static_cast<size_t>(range.count));

            for (uint64_t index = 0; index < range.count; ++index) {
                const Lba lba = range.start + index;
                const IndexRecord* record =
                    index_.find_valid_containing(lba, allocator_.table());
                if (record == nullptr) {
                    throw BcacheError("dirty LBA has no valid generation-checked cache entry");
                }

                BucketState<Generation>& state = allocator_.table()[record->bucket];
                CacheRegion* region = find_region(state, lba);
                if (region == nullptr) {
                    throw BcacheError("dirty LBA has no physical cache region");
                }

                const size_t source = bucket_data_offset(record->bucket, region->bucket_offset);
                const size_t destination =
                    static_cast<size_t>(index * config_.lba_size_bytes);
                std::memcpy(contiguous.data() + destination,
                            bucket_storage_.data() + source,
                            static_cast<size_t>(config_.lba_size_bytes));
                locations.push_back(BlockFlushLocation{
                    record->bucket,
                    lba,
                    region->bucket_offset
                });
            }

            const uint64_t backing_offset = range.start * config_.lba_size_bytes;
            backing_->write_bytes(backing_offset, contiguous.data(), contiguous.size());
            scanner_.clear_range(range.start, range.count);

            result.written_bytes += range_bytes;
            result.ranges += 1;
            result.blocks += range.count;

            for (const BlockFlushLocation& location : locations) {
                BucketState<Generation>& state = allocator_.table()[location.bucket];
                CacheRegion* region = find_region_by_offset(state, location.bucket_offset);
                if (region != nullptr) {
                    region->dirty = false;
                }
                if (state.dirty_bytes >= config_.lba_size_bytes) {
                    state.dirty_bytes -= config_.lba_size_bytes;
                } else {
                    state.dirty_bytes = 0;
                }
                if (state.dirty_bytes == 0) {
                    allocator_.mark_clean(location.bucket);
                }
            }
        }
        return result;
    }
};

} // namespace bcache
