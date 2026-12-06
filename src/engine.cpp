#include "smq/engine.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace smq {

SmqEngine::SmqEngine(EngineConfig config)
    : config_(std::move(config)), policy_(std::make_unique<SmqPolicy>(config_.policy)) {
    if (config_.block_size == 0) {
        throw std::invalid_argument("block_size must be nonzero");
    }
    if (config_.device_blocks == 0) {
        throw std::invalid_argument("device_blocks must be nonzero");
    }
    const uint64_t host_bytes = config_.device_blocks * static_cast<uint64_t>(config_.block_size);
    const uint64_t cache_bytes =
        static_cast<uint64_t>(config_.policy.cache_blocks) * static_cast<uint64_t>(config_.block_size);
    if (host_bytes > static_cast<uint64_t>(std::numeric_limits<std::size_t>::max()) ||
        cache_bytes > static_cast<uint64_t>(std::numeric_limits<std::size_t>::max())) {
        throw std::invalid_argument("device image is too large");
    }

    host_image_.resize(static_cast<std::size_t>(host_bytes));
    cache_image_.resize(static_cast<std::size_t>(cache_bytes), 0);

    for (BlockId block = 0; block < config_.device_blocks; ++block) {
        const std::size_t base = static_cast<std::size_t>(block) * config_.block_size;
        for (uint32_t offset = 0; offset < config_.block_size; ++offset) {
            const uint64_t pattern = block * 37ULL + static_cast<uint64_t>(offset) * 11ULL + 0xa5ULL;
            host_image_[base + offset] = static_cast<uint8_t>(pattern & 0xffULL);
        }
    }
}

std::shared_ptr<SmqEngine::BlockRuntime> SmqEngine::runtime_for(BlockId block) {
    std::lock_guard<std::mutex> map_lock(runtime_map_mutex_);
    auto it = runtimes_.find(block);
    if (it != runtimes_.end()) {
        return it->second;
    }
    auto runtime = std::make_shared<BlockRuntime>();
    runtimes_.emplace(block, runtime);
    return runtime;
}

void SmqEngine::validate_block(BlockId block) const {
    if (block >= config_.device_blocks) {
        throw std::out_of_range("block id is outside the simulated device");
    }
}

void SmqEngine::validate_data(const std::vector<uint8_t> &data) const {
    if (data.size() != config_.block_size) {
        throw std::invalid_argument("block payload size does not match configured block size");
    }
}

void SmqEngine::notify_block(BlockId block) {
    runtime_for(block)->cv.notify_all();
}

void SmqEngine::notify_all_state() {
    state_cv_.notify_all();
}

std::vector<uint8_t> SmqEngine::read_host_locked(BlockId block) const {
    validate_block(block);
    const std::size_t base = static_cast<std::size_t>(block) * config_.block_size;
    return std::vector<uint8_t>(host_image_.begin() + static_cast<std::ptrdiff_t>(base),
                                 host_image_.begin() +
                                     static_cast<std::ptrdiff_t>(base + config_.block_size));
}

void SmqEngine::write_host_locked(BlockId block, const std::vector<uint8_t> &data) {
    validate_block(block);
    validate_data(data);
    const std::size_t base = static_cast<std::size_t>(block) * config_.block_size;
    std::copy(data.begin(), data.end(), host_image_.begin() + static_cast<std::ptrdiff_t>(base));
}

std::vector<uint8_t> SmqEngine::read_cache_locked(uint32_t slot) const {
    if (slot >= config_.policy.cache_blocks) {
        throw std::out_of_range("cache slot is outside the SSD image");
    }
    const std::size_t base = static_cast<std::size_t>(slot) * config_.block_size;
    return std::vector<uint8_t>(cache_image_.begin() + static_cast<std::ptrdiff_t>(base),
                                 cache_image_.begin() +
                                     static_cast<std::ptrdiff_t>(base + config_.block_size));
}

void SmqEngine::write_cache_locked(uint32_t slot, const std::vector<uint8_t> &data) {
    if (slot >= config_.policy.cache_blocks) {
        throw std::out_of_range("cache slot is outside the SSD image");
    }
    validate_data(data);
    const std::size_t base = static_cast<std::size_t>(slot) * config_.block_size;
    std::copy(data.begin(), data.end(), cache_image_.begin() + static_cast<std::ptrdiff_t>(base));
}

void SmqEngine::copy_host_to_cache_locked(BlockId block, uint32_t slot) {
    const std::vector<uint8_t> source = read_host_locked(block);
    write_cache_locked(slot, source);
}

void SmqEngine::copy_cache_to_host_locked(uint32_t slot, BlockId block) {
    const std::vector<uint8_t> source = read_cache_locked(slot);
    write_host_locked(block, source);
}

void SmqEngine::call_hook(IoPhase phase, BlockId block) {
    if (io_hook_) {
        io_hook_(phase, block, *this);
    }
}

void SmqEngine::wait_for_slot_if_busy() {
    std::unique_lock<std::mutex> policy_lock(policy_mutex_);
    while (policy_->free_slot_count() == 0 && policy_->migrating_count() > 0) {
        state_cv_.wait(policy_lock);
    }
}

std::vector<uint8_t> SmqEngine::finish_read_promotion(const AccessPlan &plan) {
    auto block_runtime = runtime_for(plan.block);
    std::lock_guard<std::mutex> block_lock(block_runtime->mutex);
    call_hook(IoPhase::BeforePromotionLoad, plan.block);
    {
        std::lock_guard<std::mutex> storage_lock(storage_mutex_);
        copy_host_to_cache_locked(plan.block, plan.slot);
    }
    call_hook(IoPhase::AfterPromotionLoad, plan.block);

    {
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        policy_->complete_promotion(plan.block, false);
        ++metadata_sequence_;
    }
    notify_block(plan.block);
    notify_all_state();

    std::lock_guard<std::mutex> storage_lock(storage_mutex_);
    return read_cache_locked(plan.slot);
}

void SmqEngine::finish_write_promotion(const AccessPlan &plan, const std::vector<uint8_t> &data) {
    auto block_runtime = runtime_for(plan.block);
    std::lock_guard<std::mutex> block_lock(block_runtime->mutex);
    call_hook(IoPhase::BeforePromotionLoad, plan.block);
    {
        std::lock_guard<std::mutex> storage_lock(storage_mutex_);
        copy_host_to_cache_locked(plan.block, plan.slot);
    }
    call_hook(IoPhase::AfterPromotionLoad, plan.block);

    {
        std::lock_guard<std::mutex> storage_lock(storage_mutex_);
        write_cache_locked(plan.slot, data);
    }

    const bool dirty = config_.policy.cache_mode == CacheMode::WriteBack;
    if (!dirty) {
        call_hook(IoPhase::BeforeHostWrite, plan.block);
        {
            std::lock_guard<std::mutex> storage_lock(storage_mutex_);
            write_host_locked(plan.block, data);
        }
        call_hook(IoPhase::AfterHostWrite, plan.block);
    }

    {
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        policy_->complete_promotion(plan.block, dirty);
        ++metadata_sequence_;
    }
    notify_block(plan.block);
    notify_all_state();
}

void SmqEngine::finish_demotion(BlockId victim) {
    auto victim_runtime = runtime_for(victim);
    std::lock_guard<std::mutex> victim_lock(victim_runtime->mutex);
    {
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        policy_->complete_eviction(victim);
        ++metadata_sequence_;
    }
    victim_runtime->cv.notify_all();
    notify_all_state();
}

void SmqEngine::perform_replace_writeback(BlockId victim) {
    uint32_t slot = kInvalidSlot;
    {
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        BlockState state = BlockState::Clean;
        if (!policy_->find_state(victim, state, slot)) {
            throw std::runtime_error("replacement writeback victim disappeared");
        }
    }

    auto victim_runtime = runtime_for(victim);
    std::lock_guard<std::mutex> victim_lock(victim_runtime->mutex);
    call_hook(IoPhase::BeforeWriteback, victim);
    {
        std::lock_guard<std::mutex> storage_lock(storage_mutex_);
        copy_cache_to_host_locked(slot, victim);
    }
    call_hook(IoPhase::AfterWriteback, victim);

    {
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        policy_->complete_writeback_evict(victim);
        ++metadata_sequence_;
    }
    victim_runtime->cv.notify_all();
    notify_all_state();
}

AccessPlan SmqEngine::start_promotion_after_replacement(BlockId block, IoType type) {
    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
    return policy_->begin_promotion(block, type);
}

std::vector<uint8_t> SmqEngine::execute_read_plan(BlockId block, const AccessPlan &plan) {
    AccessPlan current = plan;
    while (current.type == DecisionType::Wait) {
        wait_for_slot_if_busy();
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        current = policy_->plan_access(block, IoType::Read);
    }

    switch (current.type) {
    case DecisionType::Hit: {
        auto block_runtime = runtime_for(current.block);
        std::lock_guard<std::mutex> block_lock(block_runtime->mutex);
        std::lock_guard<std::mutex> storage_lock(storage_mutex_);
        return read_cache_locked(current.slot);
    }
    case DecisionType::Passthrough: {
        std::lock_guard<std::mutex> storage_lock(storage_mutex_);
        return read_host_locked(block);
    }
    case DecisionType::Promote:
        return finish_read_promotion(current);
    case DecisionType::Demote:
        finish_demotion(current.victim);
        return finish_read_promotion(start_promotion_after_replacement(block, IoType::Read));
    case DecisionType::Writeback:
        perform_replace_writeback(current.victim);
        return finish_read_promotion(start_promotion_after_replacement(block, IoType::Read));
    case DecisionType::Wait:
    default:
        throw std::runtime_error("unhandled SMQ read plan");
    }
}

void SmqEngine::execute_write_plan(BlockId block, const std::vector<uint8_t> &data,
                                   const AccessPlan &plan) {
    AccessPlan current = plan;
    while (current.type == DecisionType::Wait) {
        wait_for_slot_if_busy();
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        current = policy_->plan_access(block, IoType::Write);
    }

    switch (current.type) {
    case DecisionType::Hit: {
        auto block_runtime = runtime_for(block);
        std::lock_guard<std::mutex> block_lock(block_runtime->mutex);
        if (config_.policy.cache_mode == CacheMode::WriteBack) {
            {
                std::lock_guard<std::mutex> storage_lock(storage_mutex_);
                write_cache_locked(current.slot, data);
            }
            std::lock_guard<std::mutex> policy_lock(policy_mutex_);
            const AccessPlan touched = policy_->plan_access(block, IoType::Write);
            if (touched.type != DecisionType::Hit) {
                throw std::logic_error("cached write plan changed unexpectedly");
            }
            ++metadata_sequence_;
        } else {
            call_hook(IoPhase::BeforeHostWrite, block);
            {
                std::lock_guard<std::mutex> storage_lock(storage_mutex_);
                write_host_locked(block, data);
            }
            call_hook(IoPhase::AfterHostWrite, block);
            std::lock_guard<std::mutex> policy_lock(policy_mutex_);
            const AccessPlan touched = policy_->plan_access(block, IoType::Write);
            if (touched.type != DecisionType::Hit) {
                throw std::logic_error("cached write plan changed unexpectedly");
            }
            ++metadata_sequence_;
        }
        block_runtime->cv.notify_all();
        notify_all_state();
        return;
    }
    case DecisionType::Passthrough:
        call_hook(IoPhase::BeforeHostWrite, block);
        {
            std::lock_guard<std::mutex> storage_lock(storage_mutex_);
            write_host_locked(block, data);
        }
        call_hook(IoPhase::AfterHostWrite, block);
        return;
    case DecisionType::Promote:
        finish_write_promotion(current, data);
        return;
    case DecisionType::Demote:
        finish_demotion(current.victim);
        finish_write_promotion(start_promotion_after_replacement(block, IoType::Write), data);
        return;
    case DecisionType::Writeback:
        perform_replace_writeback(current.victim);
        finish_write_promotion(start_promotion_after_replacement(block, IoType::Write), data);
        return;
    case DecisionType::Wait:
    default:
        throw std::runtime_error("unhandled SMQ write plan");
    }
}

std::vector<uint8_t> SmqEngine::read_block(BlockId block) {
    validate_block(block);
    auto runtime = runtime_for(block);
    std::unique_lock<std::mutex> block_lock(runtime->mutex);

    for (;;) {
        BlockState state = BlockState::Clean;
        uint32_t slot = kInvalidSlot;
        bool cached = false;
        {
            std::lock_guard<std::mutex> policy_lock(policy_mutex_);
            cached = policy_->find_state(block, state, slot);
            if (cached && state == BlockState::Migrating) {
                runtime->cv.wait(block_lock);
                continue;
            }
            if (cached) {
                const AccessPlan plan = policy_->plan_access(block, IoType::Read);
                if (plan.type != DecisionType::Hit) {
                    throw std::logic_error("expected cache hit plan");
                }
                slot = plan.slot;
            }
        }

        if (cached) {
            std::lock_guard<std::mutex> storage_lock(storage_mutex_);
            return read_cache_locked(slot);
        }

        block_lock.unlock();
        AccessPlan plan;
        {
            std::lock_guard<std::mutex> policy_lock(policy_mutex_);
            plan = policy_->plan_access(block, IoType::Read);
        }
        if (plan.type == DecisionType::Wait) {
            block_lock.lock();
            while (true) {
                BlockState wait_state = BlockState::Clean;
                uint32_t wait_slot = kInvalidSlot;
                bool exists = false;
                {
                    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
                    exists = policy_->find_state(block, wait_state, wait_slot);
                }
                if (!exists || wait_state != BlockState::Migrating) {
                    break;
                }
                runtime->cv.wait(block_lock);
            }
            continue;
        }
        return execute_read_plan(block, plan);
    }
}

void SmqEngine::write_block(BlockId block, const std::vector<uint8_t> &data) {
    validate_block(block);
    validate_data(data);
    auto runtime = runtime_for(block);
    std::unique_lock<std::mutex> block_lock(runtime->mutex);

    for (;;) {
        BlockState state = BlockState::Clean;
        uint32_t slot = kInvalidSlot;
        bool cached = false;
        {
            std::lock_guard<std::mutex> policy_lock(policy_mutex_);
            cached = policy_->find_state(block, state, slot);
            if (cached && state == BlockState::Migrating) {
                runtime->cv.wait(block_lock);
                continue;
            }
        }

        if (cached) {
            if (config_.policy.cache_mode == CacheMode::WriteBack) {
                {
                    std::lock_guard<std::mutex> storage_lock(storage_mutex_);
                    write_cache_locked(slot, data);
                }
                std::lock_guard<std::mutex> policy_lock(policy_mutex_);
                const AccessPlan plan = policy_->plan_access(block, IoType::Write);
                if (plan.type != DecisionType::Hit) {
                    throw std::logic_error("expected cached write hit");
                }
                ++metadata_sequence_;
            } else {
                call_hook(IoPhase::BeforeHostWrite, block);
                {
                    std::lock_guard<std::mutex> storage_lock(storage_mutex_);
                    write_host_locked(block, data);
                }
                call_hook(IoPhase::AfterHostWrite, block);
                std::lock_guard<std::mutex> policy_lock(policy_mutex_);
                const AccessPlan plan = policy_->plan_access(block, IoType::Write);
                if (plan.type != DecisionType::Hit) {
                    throw std::logic_error("expected writethrough write hit");
                }
                ++metadata_sequence_;
            }
            runtime->cv.notify_all();
            notify_all_state();
            return;
        }

        block_lock.unlock();
        AccessPlan plan;
        {
            std::lock_guard<std::mutex> policy_lock(policy_mutex_);
            plan = policy_->plan_access(block, IoType::Write);
        }
        if (plan.type == DecisionType::Wait) {
            block_lock.lock();
            while (true) {
                BlockState wait_state = BlockState::Clean;
                uint32_t wait_slot = kInvalidSlot;
                bool exists = false;
                {
                    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
                    exists = policy_->find_state(block, wait_state, wait_slot);
                }
                if (!exists || wait_state != BlockState::Migrating) {
                    break;
                }
                runtime->cv.wait(block_lock);
            }
            continue;
        }
        execute_write_plan(block, data, plan);
        return;
    }
}

bool SmqEngine::flush_block(BlockId block) {
    validate_block(block);
    auto runtime = runtime_for(block);
    std::unique_lock<std::mutex> block_lock(runtime->mutex);

    uint32_t slot = kInvalidSlot;
    {
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        BlockState state = BlockState::Clean;
        const bool exists = policy_->find_state(block, state, slot);
        if (!exists || state != BlockState::Dirty) {
            return false;
        }
        if (!policy_->begin_writeback(block)) {
            return false;
        }
        ++metadata_sequence_;
    }

    call_hook(IoPhase::BeforeWriteback, block);
    {
        std::lock_guard<std::mutex> storage_lock(storage_mutex_);
        copy_cache_to_host_locked(slot, block);
    }
    call_hook(IoPhase::AfterWriteback, block);

    {
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        policy_->complete_writeback_retain(block);
        ++metadata_sequence_;
    }
    runtime->cv.notify_all();
    notify_all_state();
    return true;
}

std::size_t SmqEngine::flush_dirty(uint32_t max_blocks) {
    if (max_blocks == 0) {
        return 0;
    }
    std::vector<BlockId> candidates;
    {
        std::lock_guard<std::mutex> policy_lock(policy_mutex_);
        candidates = policy_->select_writeback_candidates(max_blocks);
    }

    std::size_t completed = 0;
    for (BlockId block : candidates) {
        if (flush_block(block)) {
            ++completed;
        }
    }
    return completed;
}

std::size_t SmqEngine::flush_all_dirty() {
    std::size_t completed = 0;
    for (;;) {
        std::vector<BlockId> candidates;
        {
            std::lock_guard<std::mutex> policy_lock(policy_mutex_);
            candidates = policy_->select_writeback_candidates(config_.policy.writeback_batch);
        }
        if (candidates.empty()) {
            break;
        }
        const std::size_t before = completed;
        for (BlockId block : candidates) {
            if (flush_block(block)) {
                ++completed;
            }
        }
        if (completed == before) {
            break;
        }
    }
    return completed;
}

std::size_t SmqEngine::flush_to_low_watermark() {
    std::size_t completed = 0;
    for (;;) {
        double ratio = 0.0;
        {
            std::lock_guard<std::mutex> policy_lock(policy_mutex_);
            ratio = policy_->dirty_ratio();
        }
        if (ratio <= config_.policy.dirty_low_watermark) {
            break;
        }
        const std::size_t done = flush_dirty(config_.policy.writeback_batch);
        completed += done;
        if (done == 0) {
            break;
        }
    }
    return completed;
}

void SmqEngine::tick() {
    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
    policy_->age();
    ++metadata_sequence_;
}

PolicyStats SmqEngine::stats() const {
    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
    return policy_->stats();
}

double SmqEngine::dirty_ratio() const {
    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
    return policy_->dirty_ratio();
}

bool SmqEngine::is_cached(BlockId block) const {
    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
    return policy_->is_cached(block);
}

BlockState SmqEngine::block_state(BlockId block) const {
    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
    return policy_->state(block);
}

MetadataImage SmqEngine::metadata_image() const {
    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
    return policy_->export_metadata(metadata_sequence_, config_.block_size, config_.device_blocks);
}

EngineSnapshot SmqEngine::snapshot() const {
    std::lock_guard<std::mutex> policy_lock(policy_mutex_);
    std::lock_guard<std::mutex> storage_lock(storage_mutex_);
    EngineSnapshot result;
    result.host_image = host_image_;
    result.cache_image = cache_image_;
    result.metadata = policy_
                          ->export_metadata(metadata_sequence_, config_.block_size,
                                             config_.device_blocks)
                          .encode();
    return result;
}

std::unique_ptr<SmqEngine> SmqEngine::recover(const EngineConfig &config,
                                               const EngineSnapshot &snapshot) {
    const MetadataImage image = MetadataImage::decode(snapshot.metadata);
    if (image.block_size != config.block_size || image.cache_blocks != config.policy.cache_blocks ||
        image.device_blocks != config.device_blocks) {
        throw MetadataError("snapshot geometry does not match recovery configuration");
    }
    const std::size_t expected_host_size =
        static_cast<std::size_t>(config.device_blocks) * config.block_size;
    const std::size_t expected_cache_size =
        static_cast<std::size_t>(config.policy.cache_blocks) * config.block_size;
    if (snapshot.host_image.size() != expected_host_size ||
        snapshot.cache_image.size() != expected_cache_size) {
        throw MetadataError("snapshot image size does not match configuration");
    }

    auto engine = std::make_unique<SmqEngine>(config);
    {
        std::lock_guard<std::mutex> storage_lock(engine->storage_mutex_);
        engine->host_image_ = snapshot.host_image;
        engine->cache_image_ = snapshot.cache_image;
    }
    {
        std::lock_guard<std::mutex> policy_lock(engine->policy_mutex_);
        engine->policy_->restore_metadata(image);
        engine->metadata_sequence_ = image.sequence + 1U;
    }
    return engine;
}

void SmqEngine::recover_after_crash() {
    flush_all_dirty();
}

std::vector<uint8_t> SmqEngine::read_host_block(BlockId block) const {
    validate_block(block);
    std::lock_guard<std::mutex> storage_lock(storage_mutex_);
    return read_host_locked(block);
}

std::vector<uint8_t> SmqEngine::read_cache_slot(uint32_t slot) const {
    std::lock_guard<std::mutex> storage_lock(storage_mutex_);
    return read_cache_locked(slot);
}

std::vector<uint8_t> SmqEngine::export_host_image() const {
    std::lock_guard<std::mutex> storage_lock(storage_mutex_);
    return host_image_;
}

std::vector<uint8_t> SmqEngine::export_cache_image() const {
    std::lock_guard<std::mutex> storage_lock(storage_mutex_);
    return cache_image_;
}

std::size_t SmqEngine::dirty_metadata_count() const {
    return stats().dirty_entries;
}

} // namespace smq
