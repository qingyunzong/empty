#include <atomic>
#include <cmath>
#include <thread>
#include <vector>

#include "ddsketch/sharded_ddsketch.hpp"
#include "test_framework.hpp"

using namespace ddsketch;

TEST_CASE(sharded_basic_merge_matches_single_sketch) {
    const double alpha = 0.02;
    ShardedDDSketch sharded(alpha, 4, 2048);
    DDSketch reference(alpha, 2048);

    XorShift64 rng(0x13579bdf);
    std::thread worker([&] {
        for (int i = 0; i < 20000; ++i) {
            const double value =
                std::pow(10.0, -5.0 + rng.unit() * 10.0);
            sharded.record(value);
            reference.record(value);
        }
    });
    worker.join();

    DDSketch merged = sharded.merge();
    CHECK(merged.total_count() == reference.total_count());
    for (double q : {0.01, 0.5, 0.9, 0.99, 0.999}) {
        CHECK(merged.quantile(q) == reference.quantile(q));
    }
}

TEST_CASE(sharded_multithreaded_no_loss_and_consistency) {
    const double alpha = 0.01;
    const int thread_count = 8;
    const int per_thread = 50000;

    ShardedDDSketch writer(alpha, thread_count, 4096);
    std::atomic<bool> stop{false};
    std::atomic<int> concurrent_merges{0};
    const int lossless_bins = thread_count * 4096;
    DDSketch drained(writer.mapping(), lossless_bins, writer.fold_mode());

    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    for (int t = 0; t < thread_count; ++t) {
        workers.emplace_back([&, t] {
            XorShift64 rng(0x1000 + static_cast<std::uint64_t>(t));
            for (int i = 0; i < per_thread; ++i) {
                const double value =
                    std::pow(10.0, -6.0 + rng.unit() * 12.0);
                writer.record(value);
            }
        });
    }

    std::thread merger([&] {
        while (!stop.load(std::memory_order_acquire)) {
            writer.merge_into(drained);
            concurrent_merges.fetch_add(1, std::memory_order_acq_rel);
            if (!drained.empty()) {
                CHECK(drained.total_count() >= 0);
                CHECK(!std::isnan(drained.quantile(0.5)));
            }
            std::this_thread::yield();
        }
    });

    for (std::thread& worker : workers) {
        worker.join();
    }
    stop.store(true, std::memory_order_release);
    merger.join();

    CHECK(concurrent_merges.load() > 0);
    writer.merge_into(drained);
    DDSketch& final_sketch = drained;
    CHECK(final_sketch.total_count() ==
          static_cast<std::int64_t>(thread_count) * per_thread);
    CHECK(writer.total_count() ==
          static_cast<std::int64_t>(thread_count) * per_thread);

    for (double q : {0.0, 0.001, 0.5, 0.99, 0.999, 1.0}) {
        const double estimate = final_sketch.quantile(q);
        CHECK(std::isfinite(estimate));
        CHECK(estimate >= 0.0);
    }
}

TEST_CASE(sharded_merge_order_is_commutative) {
    const double alpha = 0.03;
    ShardedDDSketch first(alpha, 4, 1024);
    ShardedDDSketch second(alpha, 4, 1024);

    std::thread t1([&] {
        XorShift64 rng(0x2468ace0);
        for (int i = 0; i < 5000; ++i) {
            first.record(std::pow(10.0, -3.0 + rng.unit() * 6.0));
        }
    });
    std::thread t2([&] {
        XorShift64 rng(0x13579bdf);
        for (int i = 0; i < 5000; ++i) {
            second.record(std::pow(10.0, -3.0 + rng.unit() * 6.0));
        }
    });
    t1.join();
    t2.join();

    DDSketch first_snapshot = first.merge();
    DDSketch second_snapshot = second.merge();

    DDSketch ab = first_snapshot;
    ab.merge(second_snapshot);

    DDSketch ba = second_snapshot;
    ba.merge(first_snapshot);

    CHECK(ab.total_count() == ba.total_count());
    for (double q : {0.1, 0.5, 0.9, 0.99}) {
        CHECK(ab.quantile(q) == ba.quantile(q));
    }

    ShardedDDSketch mismatched(0.07, 4, 1024);
    std::thread t3([&] { mismatched.record(1.0); });
    t3.join();
    DDSketch target = first_snapshot;
    CHECK_THROWS(target.merge(mismatched.merge()));
}

TEST_CASE(sharded_rejects_excess_threads) {
    ShardedDDSketch writer(0.05, 2, 64);
    auto worker = [&](double value) {
        return std::thread([&, value] { writer.record(value); });
    };
    std::thread t1 = worker(1.0);
    t1.join();
    std::thread t2 = worker(2.0);
    t2.join();
    std::thread t3([&] {
        bool threw = false;
        try {
            writer.record(4.0);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        CHECK(threw);
    });
    t3.join();
}
