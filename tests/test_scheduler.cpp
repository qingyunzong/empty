#include <cstdint>
#include <unordered_map>
#include <vector>

#include "lora_sgmv/scheduler.hpp"

#include "test_framework.hpp"

namespace {

lora_sgmv::SchedulerConfig makeConfig(float aging_weight) {
    lora_sgmv::SchedulerConfig config;
    config.slots_per_rank = {{4, 1}};  // one unique rank-4 adapter per batch
    config.max_batch_size = 8;
    config.reuse_weight = 1.0f;
    config.aging_weight = aging_weight;
    return config;
}

lora_sgmv::SchedulerConfig makeGuardConfig(std::uint64_t max_wait) {
    lora_sgmv::SchedulerConfig config = makeConfig(/*aging_weight=*/1.0f);
    config.max_sub_batches_per_round = 1;
    config.max_wait_guarantee = max_wait;
    return config;
}

lora_sgmv::BatchScheduler makeGuardScheduler(std::uint64_t max_wait) {
    lora_sgmv::BatchScheduler scheduler(makeGuardConfig(max_wait));
    scheduler.registerAdapter(1, 4);  // hot tenant
    scheduler.registerAdapter(2, 4);  // cold small tenant
    return scheduler;
}

lora_sgmv::BatchScheduler makeNoAgingScheduler() {
    lora_sgmv::SchedulerConfig config = makeConfig(/*aging_weight=*/0.0f);
    config.max_sub_batches_per_round = 1;
    config.max_wait_guarantee = 0;
    lora_sgmv::BatchScheduler scheduler(config);
    scheduler.registerAdapter(1, 4);
    scheduler.registerAdapter(2, 4);
    return scheduler;
}

lora_sgmv::BatchScheduler makeScheduler(float aging_weight) {
    lora_sgmv::BatchScheduler scheduler(makeConfig(aging_weight));
    scheduler.registerAdapter(1, 4);  // hot tenant
    scheduler.registerAdapter(2, 4);  // cold small tenant
    return scheduler;
}

bool batchContains(const lora_sgmv::SubBatch& batch,
                   std::uint64_t request_id) {
    for (const std::uint64_t id : batch.request_ids) {
        if (id == request_id) {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST_CASE(scheduler_splits_oversized_queue_into_feasible_sub_batches) {
    lora_sgmv::BatchScheduler scheduler = makeScheduler(/*aging=*/1.0f);
    std::vector<lora_sgmv::SchedulerRequest> queue;
    std::uint64_t rid = 0;
    // Three unique adapters but only one residency slot per sub-batch.
    for (lora_sgmv::AdapterId adapter : {1u, 2u, 3u}) {
        scheduler.registerAdapter(adapter, 4);
        for (int k = 0; k < 2; ++k) {
            queue.push_back({rid++, adapter, /*enqueue_tick=*/0});
        }
    }

    std::vector<lora_sgmv::SubBatch> batches =
        scheduler.schedule(queue, /*now=*/1);
    CHECK(queue.empty());
    CHECK_EQ(batches.size(), 3u);

    std::uint64_t total = 0;
    for (const lora_sgmv::SubBatch& batch : batches) {
        CHECK_EQ(batch.unique_adapters.size(), 1u);
        CHECK(batch.request_ids.size() <=
              static_cast<std::size_t>(scheduler.config().max_batch_size));
        total += static_cast<std::uint64_t>(batch.request_ids.size());
    }
    CHECK_EQ(total, 6u);
}

TEST_CASE(scheduler_clusters_requests_by_adapter) {
    lora_sgmv::BatchScheduler scheduler = makeScheduler(/*aging=*/1.0f);
    std::vector<lora_sgmv::SchedulerRequest> queue = {
        {0, 1, 0}, {1, 2, 0}, {2, 1, 0},
        {3, 2, 0}, {4, 1, 0}};

    std::vector<lora_sgmv::SubBatch> batches =
        scheduler.schedule(queue, /*now=*/1);
    // Each sub-batch holds exactly one adapter; adapter 1's three requests
    // stay together in the same sub-batch (reuse clustering).
    std::size_t adapter_one_batch = batches.size();
    for (std::size_t i = 0; i < batches.size(); ++i) {
        if (batches[i].unique_adapters.size() == 1 &&
            batches[i].unique_adapters[0] == 1) {
            adapter_one_batch = i;
        }
    }
    CHECK(adapter_one_batch < batches.size());
    CHECK_EQ(batches[adapter_one_batch].request_ids.size(), 3u);
}

TEST_CASE(scheduler_aging_prevents_cold_tenant_starvation) {
    lora_sgmv::BatchScheduler scheduler = makeGuardScheduler(/*max_wait=*/3);

    // One cold request from tenant 2 arrives at tick 0 and stays queued while
    // fresh hot tenant 1 traffic arrives every round. One sub-batch per round
    // means only one adapter group is served at each tick.
    std::uint64_t next_rid = 0;
    std::vector<lora_sgmv::SchedulerRequest> queue;
    queue.push_back({next_rid++, 2, /*enqueue_tick=*/0});

    const std::uint64_t cold_request = 0;
    std::uint64_t served_at_tick = 0;
    for (std::uint64_t tick = 1; tick <= 12; ++tick) {
        for (int k = 0; k < 4; ++k) {
            queue.push_back({next_rid++, 1, /*enqueue_tick=*/tick});
        }
        std::vector<lora_sgmv::SubBatch> batches =
            scheduler.schedule(queue, /*now=*/tick);
        CHECK_EQ(batches.size(), 1u);
        for (const lora_sgmv::SubBatch& batch : batches) {
            if (batchContains(batch, cold_request)) {
                served_at_tick = tick;
            }
        }
        if (served_at_tick != 0) {
            break;
        }
    }
    CHECK_MSG(served_at_tick != 0 && served_at_tick <= 4,
              "aging guard must serve the cold tenant within its wait bound");
}

TEST_CASE(scheduler_without_aging_hot_tenant_dominates) {
    // With the aging guard disabled, the large hot group always outscores the
    // single cold request while fresh hot traffic keeps arriving.
    lora_sgmv::BatchScheduler scheduler = makeNoAgingScheduler();

    std::uint64_t next_rid = 0;
    std::vector<lora_sgmv::SchedulerRequest> queue;
    queue.push_back({next_rid++, 2, /*enqueue_tick=*/0});
    const std::uint64_t cold_request = 0;

    bool cold_served = false;
    for (std::uint64_t tick = 1; tick <= 8; ++tick) {
        for (int k = 0; k < 4; ++k) {
            queue.push_back({next_rid++, 1, /*enqueue_tick=*/tick});
        }
        std::vector<lora_sgmv::SubBatch> batches =
            scheduler.schedule(queue, /*now=*/tick);
        CHECK_EQ(batches.size(), 1u);
        for (const lora_sgmv::SubBatch& batch : batches) {
            if (batchContains(batch, cold_request)) {
                cold_served = true;
            }
        }
    }
    CHECK_MSG(!cold_served,
              "without an aging guard, continuous hot traffic keeps the cold "
              "request waiting (demonstrates why the guard is required)");
}

TEST_CASE(scheduler_passthrough_requests_consume_no_device_slots) {
    lora_sgmv::BatchScheduler scheduler = makeGuardScheduler(/*max_wait=*/0);
    std::vector<lora_sgmv::SchedulerRequest> queue;
    std::uint64_t rid = 0;
    for (int k = 0; k < 3; ++k) {
        queue.push_back({rid++, lora_sgmv::kNoAdapter, 0});
    }
    queue.push_back({rid++, 1, 0});

    std::vector<lora_sgmv::SubBatch> batches =
        scheduler.schedule(queue, /*now=*/1);
    // The adapter group emits first (one device slot); the three passthrough
    // requests follow without ever requesting a device slot.
    std::size_t total = 0;
    bool saw_adapter_batch = false;
    for (const lora_sgmv::SubBatch& batch : batches) {
        total += batch.request_ids.size();
        if (!batch.unique_adapters.empty()) {
            CHECK_EQ(batch.unique_adapters.size(), 1u);
            CHECK_EQ(batch.unique_adapters[0], 1u);
            saw_adapter_batch = true;
        } else {
            // Passthrough-only batches carry no adapter residency demand.
            CHECK(batch.unique_adapters.empty());
        }
    }
    CHECK(saw_adapter_batch);
    CHECK_EQ(total, 4u);
    CHECK(queue.empty());
}
