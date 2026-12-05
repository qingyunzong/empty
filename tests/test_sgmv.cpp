#include <cstdint>
#include <vector>

#include "lora_sgmv/adapter_pool.hpp"
#include "lora_sgmv/disk_store.hpp"
#include "lora_sgmv/sgmv.hpp"

#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace {

constexpr int kIn = 8;
constexpr int kOut = 6;
constexpr int kRanks[] = {4, 8, 16, 32};

struct BuiltPool {
    lora_sgmv::DiskStore disk;
    std::unique_ptr<lora_sgmv::AdapterPool> pool;
};

BuiltPool buildPoolWithAdapters() {
    BuiltPool built;
    lora_sgmv::PoolConfig config;
    config.device_slots_per_rank = {{4, 4}, {8, 4}, {16, 4}, {32, 4}};
    config.host_cache_bytes = 1 << 20;
    built.pool = std::make_unique<lora_sgmv::AdapterPool>(built.disk, config);
    lora_sgmv::AdapterId id = 1;
    for (int rank : kRanks) {
        built.disk.store(lora_sgmv_test::makeAdapter(id, kIn, kOut, rank,
                                                      0.5f * static_cast<float>(rank)));
        ++id;
    }
    return built;
}

}  // namespace

TEST_CASE(sgmv_mixed_ranks_match_reference_and_per_sample_path) {
    BuiltPool built = buildPoolWithAdapters();
    lora_sgmv::AdapterPool& pool = *built.pool;

    // Batch deliberately interleaves ranks and repeats adapters so the
    // segmented kernel forms non-trivial same-adapter runs.
    const std::vector<lora_sgmv::LoRASample> samples = {
        {1, 4, 0.5f},          // rank 4
        {lora_sgmv::kNoAdapter, 0, 1.0f},  // passthrough
        {2, 8, 0.5f},          // rank 8
        {2, 8, 0.5f},          // same adapter -> grouped segment
        {3, 16, 0.5f},         // rank 16
        {4, 32, 0.5f},         // rank 32
        {1, 4, 0.5f},          // rank 4 again, different segment
        {lora_sgmv::kNoAdapter, 0, 1.0f}};
    const int batch = static_cast<int>(samples.size());

    std::vector<lora_sgmv::PinGuard> guards;
    std::vector<lora_sgmv::AdapterId> needed = {1, 2, 3, 4};
    CHECK(pool.tryPinBatch(needed, guards));

    const std::vector<float> x =
        lora_sgmv_test::makeMatrix(static_cast<std::size_t>(batch) * kIn,
                                   /*seed=*/4242);
    const std::vector<float> y_base =
        lora_sgmv_test::makeMatrix(static_cast<std::size_t>(batch) * kOut,
                                   /*seed=*/99);

    std::vector<float> y_seg(y_base.size(), 0.0f);
    std::vector<float> y_ref(y_base.size(), 0.0f);
    std::vector<float> y_independent(y_base.size(), 0.0f);

    lora_sgmv::sgmvSegmented(pool, samples, x.data(), y_base.data(),
                             y_seg.data(), kIn, kOut);
    lora_sgmv::sgmvPerSampleReference(pool, samples, x.data(), y_base.data(),
                                      y_ref.data(), kIn, kOut);

    // Bit-exact agreement between the segmented kernel and the independent
    // per-sample execution path.
    for (std::size_t i = 0; i < y_seg.size(); ++i) {
        CHECK_MSG(std::memcmp(&y_seg[i], &y_ref[i], sizeof(float)) == 0,
                  "segmented and per-sample outputs diverge at index " +
                      std::to_string(i));
    }

    // Numeric validation against an independently written row formula.
    for (int row = 0; row < batch; ++row) {
        const lora_sgmv::LoRASample& sample =
            samples[static_cast<std::size_t>(row)];
        const std::size_t in_off =
            static_cast<std::size_t>(row) * static_cast<std::size_t>(kIn);
        const std::size_t out_off =
            static_cast<std::size_t>(row) * static_cast<std::size_t>(kOut);
        if (sample.adapter == lora_sgmv::kNoAdapter) {
            for (int t = 0; t < kOut; ++t) {
                CHECK_EQ(y_seg[out_off + static_cast<std::size_t>(t)],
                         y_base[out_off + static_cast<std::size_t>(t)]);
            }
            continue;
        }
        const lora_sgmv::AdapterWeights* w = pool.weights(sample.adapter);
        lora_sgmv_test::referenceLoraRow(
            x.data() + in_off, *w, sample.scale,
            y_base.data() + out_off, y_independent.data() + out_off, kIn,
            kOut, sample.rank);
        for (int t = 0; t < kOut; ++t) {
            CHECK_NEAR(y_seg[out_off + static_cast<std::size_t>(t)],
                       y_independent[out_off + static_cast<std::size_t>(t)],
                       1e-4);
        }
    }
}

TEST_CASE(sgmv_scale_and_passthrough_semantics) {
    BuiltPool built = buildPoolWithAdapters();
    lora_sgmv::AdapterPool& pool = *built.pool;
    lora_sgmv::PinGuard guard = pool.acquire(1);
    CHECK(guard.valid());

    const lora_sgmv::AdapterWeights* w = pool.weights(1);
    std::vector<float> x(static_cast<std::size_t>(kIn), 0.0f);
    for (int k = 0; k < kIn; ++k) {
        x[static_cast<std::size_t>(k)] = 0.25f;
    }
    std::vector<float> y_base(static_cast<std::size_t>(kOut), 3.0f);
    std::vector<float> y(y_base.size(), 0.0f);
    const std::vector<lora_sgmv::LoRASample> samples = {{1, 4, 0.5f}};
    lora_sgmv::sgmvSegmented(pool, samples, x.data(), y_base.data(), y.data(),
                             kIn, kOut);

    std::vector<float> expected(y_base.size(), 0.0f);
    lora_sgmv_test::referenceLoraRow(x.data(), *w, 0.5f, y_base.data(),
                                     expected.data(), kIn, kOut, 4);
    for (int t = 0; t < kOut; ++t) {
        CHECK_NEAR(y[static_cast<std::size_t>(t)],
                   expected[static_cast<std::size_t>(t)], 1e-6);
    }

    std::vector<float> y_zero(y_base.size(), 0.0f);
    // A LoRA-disabled row must reproduce the base output untouched.
    const std::vector<lora_sgmv::LoRASample> pass_samples = {
        {lora_sgmv::kNoAdapter, 0, 1.0f}};
    lora_sgmv::sgmvSegmented(pool, pass_samples, x.data(), y_base.data(),
                             y_zero.data(), kIn, kOut);
    for (int t = 0; t < kOut; ++t) {
        CHECK_EQ(y_zero[static_cast<std::size_t>(t)], 3.0f);
    }
}

TEST_CASE(sgmv_rejects_unpinned_adapter) {
    BuiltPool built = buildPoolWithAdapters();
    lora_sgmv::AdapterPool& pool = *built.pool;
    const std::vector<lora_sgmv::LoRASample> samples = {{1, 4, 0.5f}};
    std::vector<float> x(static_cast<std::size_t>(kIn), 1.0f);
    std::vector<float> yb(static_cast<std::size_t>(kOut), 1.0f);
    std::vector<float> y(yb.size(), 0.0f);
    bool threw = false;
    try {
        lora_sgmv::sgmvSegmented(pool, samples, x.data(), yb.data(), y.data(),
                                 kIn, kOut);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}
