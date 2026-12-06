#include "csalloc/caching_allocator.h"

#include <algorithm>
#include <cassert>
#include <functional>
#include <iomanip>
#include <map>
#include <mutex>
#include <new>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace csalloc {
namespace {

// Round up to the next power of two; returns 0 on overflow.
std::size_t round_pow2(std::size_t value) {
    if (value <= 1U) {
        return 1U;
    }
    std::size_t rounded = 1U;
    while (rounded < value) {
        if (rounded > (static_cast<std::size_t>(-1) >> 1U)) {
            return 0U;
        }
        rounded <<= 1U;
    }
    return rounded;
}

}  // namespace

struct CachingAllocator::Impl {
    enum class BlockState : unsigned char { Free, Allocated, Limbo };

    struct Segment;

    struct Block {
        char* ptr = nullptr;
        std::size_t size = 0;
        BlockState state = BlockState::Free;
        Stream owner;

        // Intrusive doubly linked list inside one segment. Neighbours are
        // only merged when they share both segment and owning stream.
        Block* prev = nullptr;
        Block* next = nullptr;
        Segment* segment = nullptr;

        // External streams that also consume this allocation. An event is
        // recorded for each of them when the block is freed.
        std::vector<Stream> extra_streams;
    };

    struct Segment {
        char* ptr = nullptr;
        std::size_t size = 0;
        bool is_large = false;
        Block* head = nullptr;
        std::size_t allocated_blocks = 0;
        std::size_t limbo_blocks = 0;

        // Owning container of every block node carved inside this segment.
        std::unordered_map<char*, std::unique_ptr<Block>> block_nodes;
    };

    // Best-fit ordering: ascending size, then address for deterministic ties.
    struct BlockSizeCompare {
        using is_transparent = void;

        bool operator()(const Block* lhs, const Block* rhs) const {
            if (lhs->size != rhs->size) {
                return lhs->size < rhs->size;
            }
            return std::less<const char*>{}(lhs->ptr, rhs->ptr);
        }
    };

    using FreeSet = std::set<Block*, BlockSizeCompare>;

    struct Pool {
        std::vector<std::unique_ptr<Segment>> segments;

        // Size-ordered free blocks per owning stream. Free blocks from
        // different streams never mix, which structurally forbids merging
        // blocks that belong to different streams.
        std::map<int64_t, FreeSet> free_by_stream;

        std::size_t total_bytes = 0;
    };

    struct LimboEntry {
        Block* block = nullptr;
        std::vector<std::shared_ptr<DeviceEvent>> events;
    };

    DeviceBackend& backend;
    AllocatorConfig config;
    std::ostream* logger;

    mutable std::mutex mutex;
    Pool small_pool;
    Pool large_pool;
    std::unordered_map<void*, Block*> ptr_to_block;
    std::vector<LimboEntry> limbo;

    std::size_t active_bytes = 0;

    Impl(DeviceBackend& backend_ref, AllocatorConfig cfg, std::ostream* log)
        : backend(backend_ref), config(cfg), logger(log) {
        if (config.alignment == 0U ||
            (config.alignment & (config.alignment - 1U)) != 0U) {
            throw std::invalid_argument("alignment must be a non-zero power of two");
        }
        if (config.small_size == 0U || config.min_segment == 0U) {
            throw std::invalid_argument("small_size and min_segment must be non-zero");
        }
    }

    Pool& pool_for(bool is_large) {
        return is_large ? large_pool : small_pool;
    }

    std::size_t align_up(std::size_t value) const {
        return (value + config.alignment - 1U) & ~(config.alignment - 1U);
    }

    FreeSet& free_set(Pool& pool, Stream stream) {
        return pool.free_by_stream[stream.id];
    }

    void insert_free(Pool& pool, Block* block) {
        assert(block->state == BlockState::Free);
        free_set(pool, block->owner).insert(block);
    }

    void erase_free(Pool& pool, Block* block) {
        auto stream_it = pool.free_by_stream.find(block->owner.id);
        assert(stream_it != pool.free_by_stream.end());
        std::size_t removed = stream_it->second.erase(block);
        assert(removed == 1U);
        (void)removed;
    }

    std::size_t next_small_segment_size_locked() const {
        std::size_t grown = round_pow2(config.min_segment);
        if (grown == 0U) {
            grown = config.min_segment;
        }
        std::size_t candidate = grown;
        for (const auto& segment : small_pool.segments) {
            if (candidate >= config.max_grown_segment) {
                break;
            }
            std::size_t doubled = candidate << 1U;
            if (doubled <= candidate) {
                break;  // overflow: stop growing
            }
            candidate = std::min(doubled, config.max_grown_segment);
            (void)segment;
        }
        return candidate;
    }

    // Creates one backend-backed segment exposed as a single free block
    // owned by `owner`.
    Block* create_segment_locked(std::size_t requested, Stream owner) {
        bool is_large = requested >= config.small_size;
        Pool& pool = pool_for(is_large);

        std::size_t segment_size = 0;
        if (is_large) {
            segment_size = std::max(align_up(requested), config.min_segment);
        } else {
            segment_size = std::max(next_small_segment_size_locked(),
                                    align_up(requested));
        }

        auto segment = std::make_unique<Segment>();
        segment->is_large = is_large;
        segment->size = segment_size;
        segment->ptr = static_cast<char*>(backend.device_malloc(segment_size));

        auto block = std::make_unique<Block>();
        block->ptr = segment->ptr;
        block->size = segment_size;
        block->state = BlockState::Free;
        block->owner = owner;
        block->segment = segment.get();

        Block* raw_block = block.get();
        segment->head = raw_block;
        segment->block_nodes.emplace(raw_block->ptr, std::move(block));

        pool.total_bytes += segment_size;
        pool.segments.push_back(std::move(segment));
        insert_free(pool, raw_block);
        return raw_block;
    }

    // Best-fit lookup. In strict mode a candidate is rejected when carving it
    // would leave a remainder larger than max_split_size (fragmentation guard).
    Block* find_free_block_locked(Pool& pool, std::size_t size, Stream stream,
                                  bool strict) {
        auto stream_it = pool.free_by_stream.find(stream.id);
        if (stream_it == pool.free_by_stream.end()) {
            return nullptr;
        }
        Block probe;
        probe.size = size;
        probe.ptr = nullptr;

        auto it = stream_it->second.lower_bound(&probe);
        for (; it != stream_it->second.end(); ++it) {
            Block* candidate = *it;
            if (candidate->size < size) {
                continue;
            }
            if (strict && config.max_split_size != 0U &&
                (candidate->size - size) > config.max_split_size) {
                continue;
            }
            return candidate;
        }
        return nullptr;
    }

    // Splits `block` so a prefix of `size` bytes is allocated and the
    // remainder stays a free block of the same owning stream.
    Block* carve_block_locked(Pool& pool, Block* block, std::size_t size) {
        assert(block->state == BlockState::Free);
        assert(block->size >= size);
        erase_free(pool, block);

        std::size_t remainder = block->size - size;
        if (remainder >= config.alignment) {
            auto tail = std::make_unique<Block>();
            tail->ptr = block->ptr + size;
            tail->size = remainder;
            tail->state = BlockState::Free;
            tail->owner = block->owner;
            tail->prev = block;
            tail->next = block->next;
            tail->segment = block->segment;

            if (block->next != nullptr) {
                block->next->prev = tail.get();
            }
            block->next = tail.get();

            Block* raw_tail = tail.get();
            block->segment->block_nodes.emplace(raw_tail->ptr, std::move(tail));
            insert_free(pool, raw_tail);
        }

        block->size = size;
        block->state = BlockState::Allocated;
        block->segment->allocated_blocks++;
        return block;
    }

    Block* merge_blocks_locked(Pool& pool, Block* first, Block* second) {
        assert(first->next == second);
        assert(second->prev == first);
        assert(first->segment == second->segment);
        assert(first->owner == second->owner);

        erase_free(pool, first);
        erase_free(pool, second);

        first->size += second->size;
        first->next = second->next;
        if (second->next != nullptr) {
            second->next->prev = first;
        }

        first->segment->block_nodes.erase(second->ptr);
        insert_free(pool, first);
        return first;
    }

    // Bidirectional coalescing. The explicit segment/stream guards make the
    // safety requirements self-documenting even though the per-stream free
    // sets already prevent cross-stream candidates.
    void try_merge_neighbors_locked(Pool& pool, Block* block) {
        assert(block->state == BlockState::Free);

        Block* previous = block->prev;
        if (previous != nullptr && previous->state == BlockState::Free &&
            previous->segment == block->segment &&
            previous->owner == block->owner) {
            block = merge_blocks_locked(pool, previous, block);
        }

        Block* following = block->next;
        if (following != nullptr && following->state == BlockState::Free &&
            following->segment == block->segment &&
            following->owner == block->owner) {
            block = merge_blocks_locked(pool, block, following);
        }
        (void)block;
    }

    // Moves a block (returned from user or drained from limbo) back into the
    // free ordered set and coalesces it with eligible neighbours.
    void release_block_locked(Block* block) {
        Pool& pool = pool_for(block->segment->is_large);
        block->state = BlockState::Free;
        block->extra_streams.clear();
        insert_free(pool, block);
        try_merge_neighbors_locked(pool, block);
    }

    std::size_t process_events_locked() {
        std::size_t reclaimed = 0;
        for (auto it = limbo.begin(); it != limbo.end();) {
            bool all_done = true;
            for (const auto& event : it->events) {
                if (!event->query()) {
                    all_done = false;
                    break;
                }
            }
            if (!all_done) {
                ++it;
                continue;
            }

            Block* block = it->block;
            std::size_t block_size = block->size;
            block->segment->limbo_blocks--;
            it = limbo.erase(it);
            release_block_locked(block);
            // `block` may have been merged (and freed) by release_block_locked,
            // so only the cached size is safe to read.
            reclaimed += block_size;
        }
        return reclaimed;
    }

    // Returns whole segments containing neither allocated nor limbo blocks to
    // the backend; this is the fragmentation defragmentation / emptyCache path.
    std::size_t empty_cache_locked() {
        std::size_t released = 0;
        for (bool is_large : {false, true}) {
            Pool& pool = pool_for(is_large);
            auto segment_it = pool.segments.begin();
            while (segment_it != pool.segments.end()) {
                Segment* segment = segment_it->get();
                if (segment->allocated_blocks != 0U ||
                    segment->limbo_blocks != 0U) {
                    ++segment_it;
                    continue;
                }

                Block* current = segment->head;
                while (current != nullptr) {
                    Block* next = current->next;
                    assert(current->state == BlockState::Free);
                    erase_free(pool, current);
                    current = next;
                }

                released += segment->size;
                pool.total_bytes -= segment->size;
                backend.device_free(segment->ptr);
                segment_it = pool.segments.erase(segment_it);
            }
        }

        for (bool is_large : {false, true}) {
            Pool& pool = pool_for(is_large);
            for (auto it = pool.free_by_stream.begin();
                 it != pool.free_by_stream.end();) {
                if (it->second.empty()) {
                    it = pool.free_by_stream.erase(it);
                } else {
                    ++it;
                }
            }
        }
        return released;
    }

    void* allocate_locked(std::size_t bytes, Stream stream) {
        std::size_t size = align_up(bytes);
        bool is_large = size >= config.small_size;
        Pool& pool = pool_for(is_large);

        // Pass 1: best-fit while honouring the max_split_size fragmentation
        // guard. A rejected oversized block does not satisfy this request.
        Block* block = find_free_block_locked(pool, size, stream, true);
        if (block != nullptr) {
            block = carve_block_locked(pool, block, size);
            ptr_to_block.emplace(block->ptr, block);
            active_bytes += block->size;
            return block->ptr;
        }

        // Guarded lookup failed. Run the in-band OOM self-rescue chain before
        // relaxing the guard: first drain completed cross-stream events so
        // limbo blocks rejoin the free ordered set and coalesce...
        process_events_locked();
        block = find_free_block_locked(pool, size, stream, true);
        if (block != nullptr) {
            block = carve_block_locked(pool, block, size);
            ptr_to_block.emplace(block->ptr, block);
            active_bytes += block->size;
            return block->ptr;
        }

        // ...then release fully idle segments so their backend memory can be
        // recycled by the runtime instead of being fragmented in the cache.
        empty_cache_locked();
        block = find_free_block_locked(pool, size, stream, true);
        if (block != nullptr) {
            block = carve_block_locked(pool, block, size);
            ptr_to_block.emplace(block->ptr, block);
            active_bytes += block->size;
            return block->ptr;
        }

        // Pass 2: relax max_split_size and accept any fitting free block.
        block = find_free_block_locked(pool, size, stream, false);
        if (block != nullptr) {
            block = carve_block_locked(pool, block, size);
            ptr_to_block.emplace(block->ptr, block);
            active_bytes += block->size;
            return block->ptr;
        }

        // No reusable block at all: obtain a fresh segment from the backend.
        Block* fresh = create_segment_locked(size, stream);
        block = carve_block_locked(pool, fresh, size);
        ptr_to_block.emplace(block->ptr, block);
        active_bytes += block->size;
        return block->ptr;
    }

    void log_stats_locked(const std::string& stage) {
        if (logger == nullptr) {
            return;
        }
        AllocatorStats snapshot = stats_locked();
        *logger << "[csalloc] " << stage
                << " active=" << snapshot.active_bytes
                << " reserved=" << snapshot.reserved_bytes
                << " limbo=" << snapshot.limbo_bytes
                << " fragmentation=" << std::fixed << std::setprecision(4)
                << snapshot.fragmentation_ratio() << '\n';
    }

    AllocatorStats stats_locked() const {
        AllocatorStats snapshot;
        snapshot.active_bytes = active_bytes;
        snapshot.reserved_bytes =
            small_pool.total_bytes + large_pool.total_bytes;
        snapshot.limbo_block_count = limbo.size();
        snapshot.segment_count =
            small_pool.segments.size() + large_pool.segments.size();
        for (const LimboEntry& entry : limbo) {
            snapshot.limbo_bytes += entry.block->size;
        }
        return snapshot;
    }
};

CachingAllocator::CachingAllocator(DeviceBackend& backend, AllocatorConfig config,
                                   std::ostream* logger)
    : impl_(std::make_unique<Impl>(backend, config, logger)) {}

CachingAllocator::~CachingAllocator() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (bool is_large : {false, true}) {
        Impl::Pool& pool = is_large ? impl_->large_pool : impl_->small_pool;
        for (auto& segment : pool.segments) {
            impl_->backend.device_free(segment->ptr);
        }
    }
}

void* CachingAllocator::allocate(std::size_t bytes, Stream stream) {
    if (bytes == 0U) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    try {
        return impl_->allocate_locked(bytes, stream);
    } catch (const std::bad_alloc&) {
        // OOM self-rescue, exactly in the required order.
        impl_->log_stats_locked("OOM: draining completed cross-stream events");
        impl_->process_events_locked();
        try {
            return impl_->allocate_locked(bytes, stream);
        } catch (const std::bad_alloc&) {
            impl_->log_stats_locked("OOM: emptyCache releasing idle segments");
            impl_->empty_cache_locked();
            try {
                return impl_->allocate_locked(bytes, stream);
            } catch (const std::bad_alloc&) {
                AllocatorStats snapshot = impl_->stats_locked();
                std::ostringstream message;
                message << "csalloc: out of device memory for " << bytes
                        << " bytes after event drain and emptyCache (reserved="
                        << snapshot.reserved_bytes
                        << ", active=" << snapshot.active_bytes << ")";
                throw OutOfMemoryError(message.str());
            }
        }
    }
}

void CachingAllocator::deallocate(void* ptr) {
    if (ptr == nullptr) {
        return;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->ptr_to_block.find(ptr);
    if (it == impl_->ptr_to_block.end()) {
        throw std::invalid_argument(
            "csalloc::deallocate: pointer was not allocated by this allocator");
    }

    Impl::Block* block = it->second;
    assert(block->state == Impl::BlockState::Allocated);
    impl_->ptr_to_block.erase(it);
    impl_->active_bytes -= block->size;
    block->segment->allocated_blocks--;

    if (block->extra_streams.empty()) {
        impl_->release_block_locked(block);
        return;
    }

    // Cross-stream hand-off: park the block in limbo and record one
    // completion event per external stream. The memory cannot be reused
    // until every event reports completion.
    Impl::LimboEntry entry;
    entry.block = block;
    entry.events.reserve(block->extra_streams.size());
    for (Stream external : block->extra_streams) {
        entry.events.push_back(impl_->backend.record_event(external));
    }
    block->state = Impl::BlockState::Limbo;
    block->segment->limbo_blocks++;
    impl_->limbo.push_back(std::move(entry));
}

void CachingAllocator::record_stream(void* ptr, Stream stream) {
    if (ptr == nullptr) {
        return;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->ptr_to_block.find(ptr);
    if (it == impl_->ptr_to_block.end()) {
        throw std::invalid_argument(
            "csalloc::record_stream: pointer was not allocated by this allocator");
    }

    Impl::Block* block = it->second;
    if (block->owner == stream) {
        return;  // Recording the owning stream is a no-op.
    }
    auto duplicate = std::find(block->extra_streams.begin(),
                               block->extra_streams.end(), stream);
    if (duplicate == block->extra_streams.end()) {
        block->extra_streams.push_back(stream);
    }
}

std::size_t CachingAllocator::process_events() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->process_events_locked();
}

std::size_t CachingAllocator::empty_cache() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->empty_cache_locked();
}

AllocatorStats CachingAllocator::stats() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->stats_locked();
}

std::string CachingAllocator::stats_string() const {
    AllocatorStats snapshot = stats();
    std::ostringstream out;
    out << "active=" << snapshot.active_bytes
        << " reserved=" << snapshot.reserved_bytes
        << " limbo=" << snapshot.limbo_bytes
        << " segments=" << snapshot.segment_count
        << " limbo_blocks=" << snapshot.limbo_block_count
        << " fragmentation=" << std::fixed << std::setprecision(4)
        << snapshot.fragmentation_ratio();
    return out.str();
}

}  // namespace csalloc
