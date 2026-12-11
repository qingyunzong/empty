#include "pslot/slot_database.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace {

struct Options {
    std::string directory;
    std::uint64_t slots = 4096;
    int threads = 4;
    std::uint64_t batch = 16;
    std::uint64_t duration_ms = 30'000;
    std::uint64_t checkpoint_ms = 5;
};

std::string argument_value(int argc, char** argv, const std::string& name,
                           const std::string& fallback) {
    for (int index = 1; index < argc; ++index) {
        if (name == argv[index] && index + 1 < argc) {
            return argv[index + 1];
        }
    }
    return fallback;
}

std::uint64_t parse_uint64(const std::string& text, std::uint64_t fallback) {
    if (text.empty()) {
        return fallback;
    }
    try {
        return std::stoull(text);
    } catch (...) {
        return fallback;
    }
}

Options parse_options(int argc, char** argv) {
    Options options;
    options.directory = argument_value(argc, argv, "--dir", "");
    options.slots = parse_uint64(argument_value(argc, argv, "--slots", "4096"), options.slots);
    options.threads = static_cast<int>(
        parse_uint64(argument_value(argc, argv, "--threads", "4"), options.threads));
    options.batch = parse_uint64(argument_value(argc, argv, "--batch", "16"), options.batch);
    options.duration_ms =
        parse_uint64(argument_value(argc, argv, "--duration-ms", "30000"), options.duration_ms);
    options.checkpoint_ms =
        parse_uint64(argument_value(argc, argv, "--checkpoint-ms", "5"), options.checkpoint_ms);
    if (options.directory.empty()) {
        throw std::invalid_argument("--dir is required");
    }
    if (options.threads <= 0) {
        options.threads = 1;
    }
    if (options.batch == 0) {
        options.batch = 1;
    }
    return options;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const Options options = parse_options(argc, argv);

        pslot::Config config;
        config.directory = options.directory;
        config.slot_count = options.slots;
        config.checkpoint_every_records = 0;
        config.fsync_wal_each_commit = false;

        auto database = pslot::SlotDatabase::open(config);
        database->start_periodic_checkpoint(std::chrono::milliseconds(options.checkpoint_ms));

        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> completed_batches{0};
        const std::uint64_t held_count = std::min<std::uint64_t>(4, options.slots / 8);

        std::vector<std::thread> workers;
        workers.reserve(static_cast<std::size_t>(options.threads));
        for (int thread_index = 0; thread_index < options.threads; ++thread_index) {
            workers.emplace_back([&, thread_index] {
                std::vector<std::uint64_t> held = database->allocate_batch(held_count);
                std::uint64_t local_batches = 0;
                while (!stop.load(std::memory_order_acquire)) {
                    const std::uint64_t size = options.batch + static_cast<std::uint64_t>(
                        (thread_index + local_batches) % 5);
                    std::vector<std::uint64_t> ids = database->allocate_batch(size);
                    if ((local_batches & 31U) == 0) {
                        database->release(ids.front());
                        ids.erase(ids.begin());
                    }
                    database->release_batch(ids);
                    ++local_batches;
                    completed_batches.fetch_add(1, std::memory_order_relaxed);
                    if ((local_batches & 255U) == 0) {
                        std::this_thread::yield();
                    }
                }
                database->release_batch(held);
            });
        }

        std::cout << "READY pid=" << ::getpid() << " dir=" << options.directory
                  << " slots=" << options.slots << " threads=" << options.threads << '\n';
        std::cout.flush();

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(options.duration_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        stop.store(true, std::memory_order_release);
        for (std::thread& worker : workers) {
            worker.join();
        }
        database->stop_periodic_checkpoint();
        database->checkpoint();
        database->close();

        std::cout << "WORKER_DONE batches=" << completed_batches.load() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "pslot_crash_worker error: " << error.what() << '\n';
        return 1;
    }
}
