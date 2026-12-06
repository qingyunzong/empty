#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "smq/policy.hpp"

namespace smq {

class SmqEngine;

struct EngineConfig {
    SmqConfig policy;
    uint64_t device_blocks = 4096;
    uint32_t block_size = 4096;
};

struct EngineSnapshot {
    std::vector<uint8_t> host_image;
    std::vector<uint8_t> cache_image;
    std::vector<uint8_t> metadata;
};

enum class IoPhase : uint8_t {
    BeforePromotionLoad,
    AfterPromotionLoad,
    BeforeWriteback,
    AfterWriteback,
    BeforeHostWrite,
    AfterHostWrite
};

using IoHook = std::function<void(IoPhase, BlockId, SmqEngine &)>;

class SmqEngine {
public:
    struct BlockRuntime {
        std::mutex mutex;
        std::condition_variable cv;
    };

    explicit SmqEngine(EngineConfig config);

    std::vector<uint8_t> read_block(BlockId block);
    void write_block(BlockId block, const std::vector<uint8_t> &data);

    bool flush_block(BlockId block);
    std::size_t flush_dirty(uint32_t max_blocks);
    std::size_t flush_all_dirty();
    std::size_t flush_to_low_watermark();
    void tick();

    PolicyStats stats() const;
    double dirty_ratio() const;
    bool is_cached(BlockId block) const;
    BlockState block_state(BlockId block) const;
    MetadataImage metadata_image() const;
    EngineSnapshot snapshot() const;
    static std::unique_ptr<SmqEngine> recover(const EngineConfig &config, const EngineSnapshot &snapshot);
    void recover_after_crash();

    void set_io_hook(IoHook hook) { io_hook_ = std::move(hook); }

    std::vector<uint8_t> read_host_block(BlockId block) const;
    std::vector<uint8_t> read_cache_slot(uint32_t slot) const;
    std::vector<uint8_t> export_host_image() const;
    std::vector<uint8_t> export_cache_image() const;
    std::size_t dirty_metadata_count() const;

private:
    std::shared_ptr<BlockRuntime> runtime_for(BlockId block);
    void validate_block(BlockId block) const;
    void validate_data(const std::vector<uint8_t> &data) const;
    void notify_block(BlockId block);
    void notify_all_state();

    std::vector<uint8_t> read_host_locked(BlockId block) const;
    void write_host_locked(BlockId block, const std::vector<uint8_t> &data);
    std::vector<uint8_t> read_cache_locked(uint32_t slot) const;
    void write_cache_locked(uint32_t slot, const std::vector<uint8_t> &data);
    void copy_host_to_cache_locked(BlockId block, uint32_t slot);
    void copy_cache_to_host_locked(uint32_t slot, BlockId block);

    void call_hook(IoPhase phase, BlockId block);
    void wait_for_slot_if_busy();
    std::vector<uint8_t> execute_read_plan(BlockId block, const AccessPlan &plan);
    void execute_write_plan(BlockId block, const std::vector<uint8_t> &data, const AccessPlan &plan);
    void finish_demotion(BlockId victim);
    void perform_replace_writeback(BlockId victim);
    AccessPlan start_promotion_after_replacement(BlockId block, IoType type);
    std::vector<uint8_t> finish_read_promotion(const AccessPlan &plan);
    void finish_write_promotion(const AccessPlan &plan, const std::vector<uint8_t> &data);

    EngineConfig config_;
    std::unique_ptr<SmqPolicy> policy_;
    mutable std::mutex policy_mutex_;
    mutable std::mutex storage_mutex_;
    std::mutex runtime_map_mutex_;
    std::condition_variable state_cv_;
    std::unordered_map<BlockId, std::shared_ptr<BlockRuntime>> runtimes_;

    std::vector<uint8_t> host_image_;
    std::vector<uint8_t> cache_image_;
    uint64_t metadata_sequence_ = 1;
    IoHook io_hook_;
};

} // namespace smq
