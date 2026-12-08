#include "sb/sequence_barrier.hpp"

#include "sb_test_util.hpp"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace sb;
using namespace std::chrono_literals;

void test_out_of_order_prefix() {
    SequenceBarrier barrier;

    const Sequence first = barrier.allocate();
    const Sequence second = barrier.allocate();
    const Sequence third = barrier.allocate();
    SB_CHECK_EQ(first, 1U);
    SB_CHECK_EQ(second, 2U);
    SB_CHECK_EQ(third, 3U);
    SB_CHECK_EQ(barrier.visible(), 0U);

    SB_CHECK_EQ(barrier.publish(third), 0U);
    SB_CHECK_EQ(barrier.visible(), 0U);
    SB_CHECK_EQ(barrier.pending_count(), 1U);

    SB_CHECK_EQ(barrier.publish(second), 0U);
    SB_CHECK_EQ(barrier.visible(), 0U);
    SB_CHECK_EQ(barrier.pending_count(), 2U);

    SB_CHECK_EQ(barrier.publish(first), 3U);
    SB_CHECK_EQ(barrier.visible(), 3U);
    SB_CHECK_EQ(barrier.pending_count(), 0U);
    SB_CHECK(barrier.is_visible(1));
    SB_CHECK(barrier.is_visible(2));
    SB_CHECK(barrier.is_visible(3));
    SB_CHECK(!barrier.is_visible(4));
    SB_CHECK(barrier.check_invariant());

    SB_CHECK_EQ(barrier.publish(second), 3U);
    SB_CHECK_EQ(barrier.visible(), 3U);
}

void test_discard_fills_terminal_gap() {
    SequenceBarrier barrier;

    const Sequence first = barrier.allocate();
    const Sequence second = barrier.allocate();
    const Sequence third = barrier.allocate();

    barrier.publish(third);
    barrier.discard(second);
    SB_CHECK_EQ(barrier.visible(), 0U);

    barrier.publish(first);
    SB_CHECK_EQ(barrier.visible(), 3U);
    SB_CHECK_EQ(barrier.pending_count(), 0U);
    SB_CHECK(barrier.check_invariant());
}

void test_wait_for_visible() {
    SequenceBarrier barrier;
    std::thread publisher([&] {
        std::this_thread::sleep_for(20ms);
        barrier.publish(1);
    });

    SB_CHECK(barrier.wait_for_visible(1, 1s));
    SB_CHECK_EQ(barrier.visible(), 1U);
    publisher.join();

    std::thread blocking_publisher([&] {
        std::this_thread::sleep_for(20ms);
        barrier.publish(2);
    });
    SB_CHECK(barrier.wait_until_visible(2));
    blocking_publisher.join();
    SB_CHECK_EQ(barrier.visible(), 2U);
}

void test_lease_raii() {
    {
        SequenceBarrier barrier;
        {
            SequenceLease lease(barrier);
            SB_CHECK_EQ(lease.sequence(), 1U);
            SB_CHECK(!lease.terminal());
        }
        SB_CHECK_EQ(barrier.visible(), 1U);
    }

    {
        SequenceBarrier barrier;
        SequenceLease lease(barrier);
        lease.publish();
        SB_CHECK(lease.terminal());
        SB_CHECK_EQ(barrier.visible(), 1U);
    }
}

void test_concurrent_publish_stress() {
    constexpr int kWriterThreads = 16;
    constexpr int kOperationsPerThread = 2500;
    constexpr Sequence kTotal =
        static_cast<Sequence>(kWriterThreads) * kOperationsPerThread;

    SequenceBarrier barrier;
    std::atomic<bool> stop_observer{false};
    std::thread observer([&] {
        while (!stop_observer.load(std::memory_order_relaxed)) {
            SB_CHECK(barrier.check_invariant());
            std::this_thread::yield();
        }
    });

    std::vector<std::thread> writers;
    writers.reserve(kWriterThreads);
    for (int thread_index = 0; thread_index < kWriterThreads; ++thread_index) {
        writers.emplace_back([&] {
            for (int operation = 0; operation < kOperationsPerThread; ++operation) {
                const Sequence sequence = barrier.allocate();
                if ((sequence & 3U) == 0) {
                    std::this_thread::yield();
                }
                barrier.publish(sequence);
            }
        });
    }

    for (std::thread& writer : writers) {
        writer.join();
    }
    stop_observer.store(true, std::memory_order_release);
    observer.join();

    SB_CHECK_EQ(barrier.allocated_count(), kTotal);
    SB_CHECK_EQ(barrier.visible(), kTotal);
    SB_CHECK_EQ(barrier.pending_count(), 0U);
    SB_CHECK(barrier.check_invariant());
}

int main() {
    test_out_of_order_prefix();
    test_discard_fills_terminal_gap();
    test_wait_for_visible();
    test_lease_raii();
    test_concurrent_publish_stress();
    return 0;
}
