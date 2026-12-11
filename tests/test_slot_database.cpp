#include "pslot/slot_database.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace fs = std::filesystem;
using pslot::Config;
using pslot::SlotDatabase;
using pslot::SlotDatabaseError;
using pslot::SlotErrorCode;

namespace {

std::atomic<int> g_check_count{0};
std::atomic<int> g_failure_count{0};

#define CHECK(condition)                                                                          \
    do {                                                                                         \
        ++g_check_count;                                                                         \
        if (!(condition)) {                                                                     \
            ++g_failure_count;                                                                   \
            std::cerr << "CHECK failed: " << __FILE__ << ':' << __LINE__ << ' ' << #condition    \
                      << '\n';                                                                   \
        }                                                                                        \
    } while (false)

#define CHECK_ERROR_CODE(expression, expected_code)                                               \
    do {                                                                                         \
        bool caught = false;                                                                     \
        SlotErrorCode actual_code = SlotErrorCode::Success;                                      \
        try {                                                                                    \
            (void)(expression);                                                                  \
        } catch (const SlotDatabaseError& error) {                                               \
            caught = true;                                                                       \
            actual_code = error.code();                                                          \
        } catch (const std::exception& error) {                                                  \
            std::cerr << "unexpected exception: " << error.what() << '\n';                      \
        }                                                                                        \
        ++g_check_count;                                                                         \
        if (!caught || actual_code != (expected_code)) {                                          \
            ++g_failure_count;                                                                   \
            std::cerr << "CHECK_ERROR_CODE failed at " << __FILE__ << ':' << __LINE__             \
                      << " expected " << pslot::slot_error_name(expected_code) << " actual "    \
                      << (caught ? pslot::slot_error_name(actual_code) : "no exception") << '\n'; \
        }                                                                                        \
    } while (false)

struct TempDirectory {
    fs::path path;

    explicit TempDirectory(const std::string& name) {
        static std::atomic<unsigned long> sequence{0};
        fs::path root;
        if (const char* test_root = std::getenv("PSLOT_TEST_ROOT"); test_root != nullptr && *test_root != '\0') {
            root = test_root;
        } else if (const char* tmpdir = std::getenv("TMPDIR"); tmpdir != nullptr && *tmpdir != '\0') {
            root = tmpdir;
        } else {
            root = fs::temp_directory_path();
        }
        std::error_code error;
        fs::create_directories(root, error);
        path = root / ("pslot-test-" + std::to_string(static_cast<unsigned long>(::getpid())) + '-' +
                       std::to_string(sequence.fetch_add(1)) + '-' + name);
        fs::create_directories(path, error);
    }

    ~TempDirectory() {
        if (std::getenv("PSLOT_KEEP_DIR") == nullptr) {
            std::error_code error;
            fs::remove_all(path, error);
        }
    }
};

Config make_config(const fs::path& directory, std::uint64_t slots) {
    Config config;
    config.directory = directory;
    config.slot_count = slots;
    config.checkpoint_every_records = 0;
    return config;
}

void test_basic_allocation_and_reopen() {
    TempDirectory directory("basic");
    const Config config = make_config(directory.path, 64);
    std::vector<std::uint64_t> allocated;

    {
        auto database = SlotDatabase::open(config);
        CHECK(database->verify_integrity().ok);
        CHECK(database->free_count() == 64);

        allocated.reserve(64);
        for (std::uint64_t index = 0; index < 64; ++index) {
            allocated.push_back(database->allocate());
        }
        CHECK(allocated.size() == 64);
        std::vector<std::uint64_t> sorted = allocated;
        std::sort(sorted.begin(), sorted.end());
        CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
        CHECK(database->allocated_count() == 64);
        CHECK(database->free_count() == 0);
        CHECK_ERROR_CODE(database->allocate(), SlotErrorCode::SlotExhausted);

        database->release(allocated[0]);
        CHECK(database->free_count() == 1);
        CHECK_ERROR_CODE(database->release(allocated[0]), SlotErrorCode::SlotNotAllocated);
        CHECK_ERROR_CODE(database->release(9999), SlotErrorCode::InvalidArgument);

        const std::uint64_t reused = database->allocate();
        CHECK(reused == allocated[0]);

        const std::vector<std::uint64_t> released_batch{allocated[1], allocated[2], allocated[3]};
        CHECK(database->release_batch(released_batch) == released_batch.size());
        CHECK(database->free_count() == 3);

        const std::vector<std::uint64_t> batch = database->allocate_batch(3);
        CHECK(batch == released_batch);
        CHECK(database->allocated_count() == 64);

        const std::vector<std::uint64_t> duplicate_batch{batch[0], batch[0]};
        CHECK_ERROR_CODE(database->release_batch(duplicate_batch), SlotErrorCode::InvalidArgument);
        CHECK(database->allocated_count() == 64);
        CHECK(database->verify_integrity().ok);

        CHECK(database->release_batch(batch) == batch.size());
        CHECK(database->allocated_count() == 61);
        CHECK(database->free_count() == 3);
        database->checkpoint();
        CHECK(database->verify_integrity().ok);
    }

    {
        auto database = SlotDatabase::open(config);
        CHECK(database->recovery_report().checkpoint_loaded);
        CHECK(database->slot_count() == 64);
        CHECK(database->allocated_count() == 61);
        CHECK(database->free_count() == 3);
        CHECK(database->verify_integrity().ok);
        CHECK(database->is_allocated(allocated[0]));
        CHECK(database->is_allocated(allocated[4]));
        CHECK(!database->is_allocated(allocated[1]));
        CHECK(!database->is_allocated(allocated[2]));
        CHECK(!database->is_allocated(allocated[3]));
        const std::vector<std::uint64_t> persisted_allocated = database->allocated_slots();
        CHECK(persisted_allocated.size() == 61);
    }
}

void append_bytes(const fs::path& path, const void* data, std::size_t size) {
    std::ofstream output(path, std::ios::binary | std::ios::app);
    CHECK(output.good());
    output.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    CHECK(output.good());
}

std::vector<std::uint8_t> read_bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    CHECK(input.good());
    const std::streamsize size = input.tellg();
    input.seekg(0);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    input.read(reinterpret_cast<char*>(data.data()), size);
    CHECK(input.good());
    return data;
}

void test_torn_and_corrupt_wal_tail() {
    TempDirectory directory("wal-tail");
    const Config config = make_config(directory.path, 128);
    const fs::path wal_path = directory.path / "pslot.wal";
    std::uint64_t first = 0;
    std::uint64_t second = 0;

    {
        auto database = SlotDatabase::open(config);
        first = database->allocate();
        second = database->allocate();
    }

    {
        std::uint32_t claimed_length = 64;
        unsigned char partial[8] = {0};
        append_bytes(wal_path, &claimed_length, sizeof(claimed_length));
        append_bytes(wal_path, partial, sizeof(partial));
    }

    {
        auto database = SlotDatabase::open(config);
        CHECK(database->allocated_count() == 2);
        CHECK(database->verify_integrity().ok);
        CHECK(database->recovery_report().torn_bytes_truncated == 12);
        CHECK(fs::file_size(wal_path) == 2ULL * 52ULL);
    }

    {
        std::vector<std::uint8_t> wal = read_bytes(wal_path);
        CHECK(wal.size() == 104);
        const std::size_t last_record_start = wal.size() - 52;
        wal[last_record_start + 40] ^= 0x01U;
        std::ofstream output(wal_path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(wal.data()),
                     static_cast<std::streamsize>(wal.size()));
        CHECK(output.good());
    }

    {
        auto database = SlotDatabase::open(config);
        CHECK(database->allocated_count() == 1);
        CHECK(database->is_allocated(first));
        CHECK(!database->is_allocated(second));
        CHECK(database->recovery_report().torn_bytes_truncated == 52);
        CHECK(database->verify_integrity().ok);
    }
}

void test_checkpoint_snapshot_and_wal_replay() {
    TempDirectory directory("checkpoint-replay");
    const Config config = make_config(directory.path, 256);

    std::uint64_t first = 0;
    std::uint64_t second = 0;
    std::uint64_t third = 0;
    std::uint64_t fourth = 0;
    std::uint64_t fifth = 0;

    {
        auto database = SlotDatabase::open(config);
        first = database->allocate();
        second = database->allocate();
        database->checkpoint();

        third = database->allocate();
        fourth = database->allocate();
        database->release(first);
        database->checkpoint();

        fifth = database->allocate();
        database->close();
    }

    {
        auto database = SlotDatabase::open(config);
        const auto& report = database->recovery_report();
        CHECK(report.checkpoint_loaded);
        CHECK(report.checkpoint_sequence == 2);
        CHECK(report.wal_records_replayed == 1);
        CHECK(database->allocated_count() == 4);
        CHECK(database->is_allocated(second));
        CHECK(database->is_allocated(third));
        CHECK(database->is_allocated(fourth));
        CHECK(database->is_allocated(fifth));
        CHECK(database->verify_integrity().ok);
        database->checkpoint();
    }

    {
        auto database = SlotDatabase::open(config);
        CHECK(database->allocated_count() == 4);
        CHECK(database->verify_integrity().ok);
    }
}

void test_automatic_checkpoint_threshold() {
    TempDirectory directory("auto-checkpoint");
    Config config = make_config(directory.path, 64);
    config.checkpoint_every_records = 3;

    {
        auto database = SlotDatabase::open(config);
        std::vector<std::uint64_t> ids;
        for (int index = 0; index < 10; ++index) {
            ids.push_back(database->allocate());
        }
        CHECK(database->allocated_count() == 10);
        CHECK(database->verify_integrity().ok);
    }

    auto database = SlotDatabase::open(config);
    CHECK(database->recovery_report().checkpoint_loaded);
    CHECK(database->allocated_count() == 10);
    CHECK(database->verify_integrity().ok);
}

void test_concurrent_allocation_release() {
    TempDirectory directory("concurrent");
    Config config = make_config(directory.path, 4096);

    auto database = SlotDatabase::open(config);
    database->start_periodic_checkpoint(std::chrono::milliseconds(2));

    constexpr int thread_count = 16;
    constexpr int iterations_per_thread = 250;
    constexpr std::uint64_t batch_size = 16;
    std::vector<std::atomic<std::uint64_t>> owner(config.slot_count);
    for (auto& marker : owner) {
        marker.store(0, std::memory_order_relaxed);
    }
    std::atomic<std::uint64_t> epoch{0};
    std::atomic<std::uint64_t> operation_count{0};

    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    for (int thread_index = 0; thread_index < thread_count; ++thread_index) {
        workers.emplace_back([&, thread_index] {
            for (int iteration = 0; iteration < iterations_per_thread; ++iteration) {
                const std::vector<std::uint64_t> ids = database->allocate_batch(batch_size);
                const std::uint64_t current_epoch =
                    epoch.fetch_add(1, std::memory_order_relaxed) + 1;
                for (const std::uint64_t slot : ids) {
                    const std::uint64_t previous = owner[slot].exchange(
                        current_epoch, std::memory_order_acq_rel);
                    CHECK(previous == 0);
                }

                if ((iteration + thread_index) % 17 == 0) {
                    std::this_thread::yield();
                }

                for (const std::uint64_t slot : ids) {
                    owner[slot].store(0, std::memory_order_release);
                }
                CHECK(database->release_batch(ids) == ids.size());
                operation_count.fetch_add(batch_size * 2, std::memory_order_relaxed);
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }

    database->stop_periodic_checkpoint();
    CHECK(operation_count.load() ==
          static_cast<std::uint64_t>(thread_count * iterations_per_thread * batch_size * 2));
    CHECK(database->allocated_count() == 0);
    CHECK(database->free_count() == config.slot_count);
    CHECK(database->verify_integrity().ok);
    database->checkpoint();
    database->close();

    auto reopened = SlotDatabase::open(config);
    CHECK(reopened->allocated_count() == 0);
    CHECK(reopened->free_count() == config.slot_count);
    CHECK(reopened->verify_integrity().ok);
}

void test_randomized_model_recovery() {
    TempDirectory directory("random-model");
    const Config config = make_config(directory.path, 512);
    std::mt19937 rng(0x517A7A);
    std::set<std::uint64_t> model;

    auto database = SlotDatabase::open(config);

    auto check_against_model = [&](const char* phase) {
        const std::vector<std::uint64_t> actual = database->allocated_slots();
        const std::vector<std::uint64_t> expected(model.begin(), model.end());
        CHECK(actual == expected);
        CHECK(database->allocated_count() == model.size());
        CHECK(database->free_count() == config.slot_count - model.size());
        CHECK(database->verify_integrity().ok);
        if (actual != expected) {
            std::cerr << "model mismatch in phase " << phase << '\n';
        }
    };

    for (int step = 0; step < 3000; ++step) {
        const int action = static_cast<int>(rng() % 4U);

        if (action == 0 && model.size() < config.slot_count) {
            const std::uint64_t slot = database->allocate();
            CHECK(model.insert(slot).second);
        } else if (action == 1 && !model.empty()) {
            const std::size_t index = static_cast<std::size_t>(rng() % model.size());
            auto iterator = model.begin();
            std::advance(iterator, static_cast<std::ptrdiff_t>(index));
            const std::uint64_t slot = *iterator;
            database->release(slot);
            model.erase(iterator);
        } else if (action == 2 && model.size() < config.slot_count) {
            const std::uint64_t available = config.slot_count - model.size();
            const std::uint64_t count = 1 + rng() % std::min<std::uint64_t>(8, available);
            const std::vector<std::uint64_t> ids = database->allocate_batch(count);
            CHECK(ids.size() == count);
            for (const std::uint64_t slot : ids) {
                CHECK(model.insert(slot).second);
            }
        } else if (!model.empty()) {
            std::vector<std::uint64_t> current(model.begin(), model.end());
            std::shuffle(current.begin(), current.end(), rng);
            const std::uint64_t count =
                1 + rng() % std::min<std::uint64_t>(8, static_cast<std::uint64_t>(current.size()));
            std::vector<std::uint64_t> released(current.begin(), current.begin() + count);
            CHECK(database->release_batch(released) == released.size());
            for (const std::uint64_t slot : released) {
                CHECK(model.erase(slot) == 1);
            }
        }

        if (step % 97 == 0) {
            database->checkpoint();
            check_against_model("checkpoint");
        }
        if (step % 401 == 0) {
            database.reset();
            database = SlotDatabase::open(config);
            check_against_model("reopen");
        }
    }

    database->checkpoint();
    check_against_model("final");
    database->close();

    Config adopted_config = config;
    adopted_config.slot_count = 0;
    auto reopened = SlotDatabase::open(adopted_config);
    const std::vector<std::uint64_t> actual = reopened->allocated_slots();
    const std::vector<std::uint64_t> expected(model.begin(), model.end());
    CHECK(actual == expected);
    CHECK(reopened->verify_integrity().ok);
}

void test_database_lock_is_exclusive() {
    TempDirectory directory("lock");
    const Config config = make_config(directory.path, 32);
    auto first = SlotDatabase::open(config);
    CHECK_ERROR_CODE(SlotDatabase::open(config), SlotErrorCode::DatabaseInUse);
    first->close();
    auto second = SlotDatabase::open(config);
    CHECK(second->verify_integrity().ok);
}

} // namespace

int main() {
    test_basic_allocation_and_reopen();
    test_torn_and_corrupt_wal_tail();
    test_checkpoint_snapshot_and_wal_replay();
    test_automatic_checkpoint_threshold();
    test_concurrent_allocation_release();
    test_randomized_model_recovery();
    test_database_lock_is_exclusive();

    std::cout << "pslot tests: checks=" << g_check_count.load()
              << " failures=" << g_failure_count.load()
              << '\n';
    return g_failure_count.load() == 0 ? 0 : 1;
}
