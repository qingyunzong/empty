#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "lora_sgmv/adapter_pool.hpp"
#include "lora_sgmv/disk_store.hpp"
#include "lora_sgmv/scheduler.hpp"
#include "lora_sgmv/sgmv.hpp"

#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace {

constexpr int kIn = 6;
constexpr int kOut = 5;
constexpr int kRank = 4;

std::uint64_t request_id_seed(int rows) {
    return static_cast<std::uint64_t>(rows) *
               static_cast<std::uint64_t>(131) +
           static_cast<std::uint64_t>(5);
}

}  // namespace

// End-to-end: scheduler splits an oversized tenant queue into feasible
// sub-batches, the pool pins each sub-batch's adapters (churning under
// pressure), and the SGMV kernel computes every scheduled row.
TEST_CASE(integration_schedule_pin_and_compute_under_churn) {
    lora_sgmv::DiskStore disk;
    constexpr lora_sgmv::AdapterId kTenants = 6;
    for (int tenant = 1; tenant <= static_cast<int>(kTenants); ++tenant) {
        const auto id = static_cast<lora_sgmv::AdapterId>(tenant);
        disk.store(lora_sgmv_test::makeAdapter(id, kIn, kOut, kRank, 8.0f));
    }

    lora_sgmv::PoolConfig pool_config;
    pool_config.device_slots_per_rank = {{kRank, 2}};  // only 2 resident
    pool_config.host_cache_bytes = 1 << 16;
    lora_sgmv::AdapterPool pool(disk, pool_config);

    lora_sgmv::SchedulerConfig sched_config;
    sched_config.slots_per_rank = {{kRank, 2}};
    sched_config.max_batch_size = 16;
    sched_config.max_sub_batches_per_round = 0;
    lora_sgmv::BatchScheduler scheduler(sched_config);
    for (int tenant = 1; tenant <= static_cast<int>(kTenants); ++tenant) {
        scheduler.registerAdapter(
            static_cast<lora_sgmv::AdapterId>(tenant), kRank);
    }

    std::vector<lora_sgmv::SchedulerRequest> queue;
    std::uint64_t rid = 0;
    for (int tenant = 1; tenant <= static_cast<int>(kTenants); ++tenant) {
        for (int k = 0; k < 3; ++k) {
            queue.push_back(
                {rid++, static_cast<lora_sgmv::AdapterId>(tenant), 0});
        }
    }
    // Plus LoRA-disabled traffic.
    for (int k = 0; k < 4; ++k) {
        queue.push_back({rid++, lora_sgmv::kNoAdapter, 0});
    }
    const std::size_t total_requests = queue.size();

    std::vector<lora_sgmv::SubBatch> batches =
        scheduler.schedule(queue, /*now=*/1);
    CHECK(queue.empty());
    CHECK(batches.size() >= 3u);  // six tenants over two residency slots

    std::uint64_t computed_rows = 0;
    for (const lora_sgmv::SubBatch& batch : batches) {
        std::vector<lora_sgmv::PinGuard> guards;
        if (batch.unique_adapters.empty()) {
            // Passthrough-only sub-batch: no adapter residency required.
            CHECK(guards.empty());
        } else {
            CHECK(pool.tryPinBatch(batch.unique_adapters, guards));
        }
        CHECK_EQ(guards.size(), batch.unique_adapters.size());

        const int rows = static_cast<int>(batch.request_ids.size());
        std::vector<lora_sgmv::LoRASample> samples;
        samples.reserve(static_cast<std::size_t>(rows));
        for (const std::uint64_t request_id : batch.request_ids) {
            // Recover the tenant from the request id layout: ids 0..17 map
            // to tenants 1..6 (3 each), 18..21 are passthrough.
            if (request_id >= 18) {
                samples.push_back({lora_sgmv::kNoAdapter, 0, 1.0f});
            } else {
                const lora_sgmv::AdapterId tenant =
                    static_cast<lora_sgmv::AdapterId>(
                        request_id / 3 + 1);
                samples.push_back({tenant, kRank,
                                   8.0f / static_cast<float>(kRank)});
            }
        }

        const std::vector<float> x =
            lora_sgmv_test::makeMatrix(
                static_cast<std::size_t>(rows) * kIn,
                /*seed=*/request_id_seed(rows));
        const std::vector<float> y_base =
            lora_sgmv_test::makeMatrix(
                static_cast<std::size_t>(rows) * kOut,
                /*seed=*/request_id_seed(rows) + 7);
        std::vector<float> y_seg(y_base.size(), 0.0f);
        std::vector<float> y_ref(y_base.size(), 0.0f);

        lora_sgmv::sgmvSegmented(pool, samples, x.data(), y_base.data(),
                                 y_seg.data(), kIn, kOut);
        lora_sgmv::sgmvPerSampleReference(pool, samples, x.data(),
                                          y_base.data(), y_ref.data(),
                                          kIn, kOut);
        for (std::size_t i = 0; i < y_seg.size(); ++i) {
            CHECK_MSG(std::memcmp(&y_seg[i], &y_ref[i], sizeof(float)) == 0,
                      "integration: segmented/reference divergence");
        }
        computed_rows += static_cast<std::uint64_t>(rows);
        // Release this sub-batch's residency before pinning the next one,
        // mirroring a real engine that unpins at kernel completion.
        guards.clear();
    }

    CHECK_EQ(computed_rows, static_cast<std::uint64_t>(total_requests));
    CHECK(pool.stats().device_evictions >= 1u);
    CHECK(pool.stats().disk_loads >= 1u);
}
