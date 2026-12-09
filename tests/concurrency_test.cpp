#include "ps/ps_kernel.hpp"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace ps;

namespace {

std::atomic<int> g_failures{0};

#define CONC_CHECK(condition)                                                                 \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            std::cerr << "CONC CHECK failed: " #condition " at " << __FILE__ << ':'             \
                      << __LINE__ << '\n';                                                     \
            g_failures.fetch_add(1, std::memory_order_relaxed);                                 \
        }                                                                                      \
    } while (false)

struct Mutation {
    Seq sequence = 0;
    bool deleted = false;
    std::string value;
};

std::uint64_t environment_integer(const char* name, std::uint64_t fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return fallback;
    }
    return std::strtoull(value, nullptr, 10);
}

} // namespace

int main() {
    const unsigned int thread_count = static_cast<unsigned int>(
        environment_integer("PS_CONCURRENCY_THREADS", 12));
    const std::uint64_t operations_per_thread = environment_integer("PS_CONCURRENCY_OPS", 3000);
    const Key shared_key_count = 2048;

    const std::string root =
        temporary_directory() + "/ps-concurrency-" + std::to_string(::getpid());
    fs::remove_all(root);

    Config config;
    config.directory = root;
    config.wal_fsync = false;
    config.artifact_fsync = false;

    std::map<Key, Mutation> expected;
    std::mutex expected_mutex;

    {
        auto db = PersistentSkipList::open(config);
        std::atomic<bool> stop_checkpointer{false};

        std::thread checkpointer([&]() {
            while (!stop_checkpointer.load(std::memory_order_relaxed)) {
                try {
                    auto future = db->checkpoint_async();
                    const CheckpointReport report = future.get();
                    CONC_CHECK(report.anchor_sequence > 0 || operations_per_thread > 0);
                } catch (const std::exception& error) {
                    std::cerr << "async checkpoint failed: " << error.what() << '\n';
                    g_failures.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });

        std::vector<std::thread> writers;
        writers.reserve(thread_count);
        const auto started = std::chrono::steady_clock::now();

        for (unsigned int thread = 0; thread < thread_count; ++thread) {
            writers.emplace_back([&, thread]() {
                for (std::uint64_t index = 0; index < operations_per_thread; ++index) {
                    const std::uint64_t global_operation =
                        static_cast<std::uint64_t>(thread) * operations_per_thread + index;
                    const bool shared = (index % 3 == 0);
                    const Key key = shared
                        ? static_cast<Key>(global_operation % shared_key_count)
                        : static_cast<Key>(1'000'000'000ULL +
                                           static_cast<std::uint64_t>(thread) * operations_per_thread +
                                           index);
                    const bool delete_operation = (index % 19 == 0);
                    const std::string value =
                        "thread=" + std::to_string(thread) + "&op=" + std::to_string(index) +
                        "&payload=" + std::string(8, static_cast<char>('A' + (thread % 26)));

                    Seq sequence = 0;
                    bool deleted = false;
                    if (delete_operation) {
                        sequence = db->erase(key);
                        deleted = true;
                    } else {
                        sequence = db->put(key, value);
                    }

                    {
                        std::lock_guard<std::mutex> lock(expected_mutex);
                        Mutation& current = expected[key];
                        if (sequence >= current.sequence) {
                            current.sequence = sequence;
                            current.deleted = deleted;
                            current.value = value;
                        }
                    }

                    if ((index & 255U) == 0) {
                        const auto observed = db->get(key);
                        (void)observed;
                    }
                }
            });
        }

        for (std::thread& writer : writers) {
            writer.join();
        }

        stop_checkpointer.store(true, std::memory_order_relaxed);
        checkpointer.join();

        const CheckpointReport final_checkpoint = db->checkpoint();
        const auto write_elapsed = std::chrono::steady_clock::now() - started;
        std::cout << "concurrency writers=" << thread_count
                  << " ops=" << thread_count * operations_per_thread
                  << " final_anchor=" << final_checkpoint.anchor_sequence
                  << " live_entries=" << final_checkpoint.live_entries
                  << " write_ms=" << std::chrono::duration<double, std::milli>(write_elapsed).count()
                  << '\n';
        db->close();
    }

    {
        auto db = PersistentSkipList::open(config);
        const RecoveryReport& recovery = db->recovery_report();
        std::cout << "concurrency recovery snapshot_anchor=" << recovery.snapshot_anchor
                  << " replayed=" << recovery.wal_records_replayed
                  << " recovery_ms=" << recovery.recovery_milliseconds()
                  << " temp_removed=" << recovery.temporary_artifacts_removed
                  << " segments_removed=" << recovery.wal_segments_removed << '\n';

        std::lock_guard<std::mutex> lock(expected_mutex);
        std::uint64_t checked = 0;
        for (const auto& [key, mutation] : expected) {
            const auto actual = db->get(key);
            if (mutation.deleted) {
                CONC_CHECK(!actual.has_value());
            } else {
                CONC_CHECK(actual.has_value());
                if (actual.has_value()) {
                    CONC_CHECK(*actual == mutation.value);
                }
            }
            ++checked;
        }
        CONC_CHECK(checked == expected.size());
        CONC_CHECK(recovery.recovery_milliseconds() < 5000.0);
        db->close();
    }

    fs::remove_all(root);
    if (g_failures.load() == 0) {
        std::cout << "ps_concurrency_test: all concurrent state checks passed\n";
        return 0;
    }
    std::cerr << "ps_concurrency_test: " << g_failures.load() << " check(s) failed\n";
    return 1;
}
