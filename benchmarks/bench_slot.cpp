#include "pslot/slot_database.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include <sched.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

struct BenchOptions {
    fs::path directory;
    std::uint64_t slots = 1'000'000;
    std::uint64_t iterations_per_thread = 500'000;
    int threads = 1;
    std::uint64_t batch = 1;
    std::uint64_t checkpoint_every = 0;
    bool fsync_each_commit = false;
    bool pin_cpu = false;
    bool keep_directory = false;
    double target_ops_per_second = 900'000.0;
};

std::uint64_t parse_number(const std::string& text, std::uint64_t fallback) {
    if (text.empty()) {
        return fallback;
    }
    try {
        return std::stoull(text);
    } catch (...) {
        return fallback;
    }
}

BenchOptions parse_options(int argc, char** argv) {
    BenchOptions options;
    const char* tmpdir = std::getenv("TMPDIR");
    fs::path root = (tmpdir != nullptr && *tmpdir != '\0') ? fs::path(tmpdir)
                                                          : fs::temp_directory_path();
    options.directory = root / ("pslot-bench-" + std::to_string(static_cast<unsigned long>(::getpid())));

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--dir" && index + 1 < argc) {
            options.directory = argv[++index];
        } else if (argument == "--slots" && index + 1 < argc) {
            options.slots = parse_number(argv[++index], options.slots);
        } else if (argument == "--iterations" && index + 1 < argc) {
            options.iterations_per_thread = parse_number(argv[++index], options.iterations_per_thread);
        } else if (argument == "--threads" && index + 1 < argc) {
            options.threads = static_cast<int>(parse_number(argv[++index], options.threads));
        } else if (argument == "--batch" && index + 1 < argc) {
            options.batch = parse_number(argv[++index], options.batch);
        } else if (argument == "--checkpoint-every" && index + 1 < argc) {
            options.checkpoint_every = parse_number(argv[++index], options.checkpoint_every);
        } else if (argument == "--target" && index + 1 < argc) {
            options.target_ops_per_second = std::stod(argv[++index]);
        } else if (argument == "--fsync-each") {
            options.fsync_each_commit = true;
        } else if (argument == "--pin") {
            options.pin_cpu = true;
        } else if (argument == "--keep") {
            options.keep_directory = true;
        } else if (argument == "--help" || argument == "-h") {
            std::cout << "usage: pslot_benchmark [--dir DIR] [--slots N] "
                         "[--iterations N] [--threads T] [--batch B] "
                         "[--checkpoint-every R] [--fsync-each] [--pin] [--keep]\n";
            std::exit(0);
        } else {
            std::cerr << "unknown argument: " << argument << '\n';
            std::exit(2);
        }
    }

    if (options.threads <= 0) {
        options.threads = 1;
    }
    if (options.batch == 0) {
        options.batch = 1;
    }
    return options;
}

void pin_to_cpu_zero() {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    if (::sched_setaffinity(0, sizeof(set), &set) != 0) {
        std::cerr << "warning: failed to pin benchmark to CPU 0\n";
    }
}

using Clock = std::chrono::steady_clock;

struct WorkerResult {
    std::uint64_t operations = 0;
    std::uint64_t checksum = 0;
};

WorkerResult run_worker(pslot::SlotDatabase& database, std::uint64_t iterations,
                        std::uint64_t batch) {
    WorkerResult result;
    if (batch == 1) {
        for (std::uint64_t index = 0; index < iterations; ++index) {
            const std::uint64_t slot = database.allocate();
            database.release(slot);
            result.checksum ^= slot + index;
            result.operations += 2;
        }
        return result;
    }

    for (std::uint64_t index = 0; index < iterations; ++index) {
        std::vector<std::uint64_t> slots = database.allocate_batch(batch);
        result.checksum ^= slots.front() + index;
        database.release_batch(slots);
        result.operations += batch * 2;
    }
    return result;
}

} // namespace

int main(int argc, char** argv) {
    const BenchOptions options = parse_options(argc, argv);
    if (options.pin_cpu) {
        pin_to_cpu_zero();
    }

    std::error_code remove_error;
    fs::remove_all(options.directory, remove_error);

    pslot::Config config;
    config.directory = options.directory;
    config.slot_count = options.slots;
    config.checkpoint_every_records = options.checkpoint_every;
    config.fsync_wal_each_commit = options.fsync_each_commit;

    auto database = pslot::SlotDatabase::open(config);
    if (!database->verify_integrity().ok) {
        std::cerr << "initial integrity check failed\n";
        return 2;
    }

    run_worker(*database, std::min<std::uint64_t>(10'000, options.iterations_per_thread / 10 + 1),
               options.batch);

    WorkerResult aggregate;
    const auto start = Clock::now();
    if (options.threads == 1) {
        aggregate = run_worker(*database, options.iterations_per_thread, options.batch);
    } else {
        std::vector<WorkerResult> results(static_cast<std::size_t>(options.threads));
        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(options.threads));
        std::atomic<bool> start_flag{false};
        for (int thread_index = 0; thread_index < options.threads; ++thread_index) {
            threads.emplace_back([&, thread_index] {
                while (!start_flag.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                results[static_cast<std::size_t>(thread_index)] =
                    run_worker(*database, options.iterations_per_thread, options.batch);
            });
        }
        start_flag.store(true, std::memory_order_release);
        for (std::thread& thread : threads) {
            thread.join();
        }
        for (const WorkerResult& result : results) {
            aggregate.operations += result.operations;
            aggregate.checksum ^= result.checksum;
        }
    }
    const auto finish = Clock::now();
    const double elapsed_seconds =
        std::chrono::duration<double>(finish - start).count();
    const double operations_per_second =
        static_cast<double>(aggregate.operations) / elapsed_seconds;

    const pslot::IntegrityReport integrity = database->verify_integrity();
    database->close();

    std::cout << "pslot_benchmark "
              << "threads=" << options.threads
              << " slots=" << options.slots
              << " batch=" << options.batch
              << " iterations_per_thread=" << options.iterations_per_thread
              << " operations=" << aggregate.operations
              << " elapsed_sec=" << elapsed_seconds
              << " ops_per_sec=" << operations_per_second
              << " checksum=" << aggregate.checksum
              << " integrity_ok=" << (integrity.ok ? 1 : 0)
              << " fsync_each=" << (options.fsync_each_commit ? 1 : 0)
              << " checkpoint_every=" << options.checkpoint_every << '\n';

    if (!integrity.ok) {
        std::cerr << "benchmark integrity check failed\n";
        return 3;
    }
    if (operations_per_second + 1.0 < options.target_ops_per_second) {
        std::cerr << "BENCH_TARGET_FAIL target=" << options.target_ops_per_second
                  << " actual=" << operations_per_second << '\n';
        return 1;
    }
    std::cout << "BENCH_TARGET_PASS target=" << options.target_ops_per_second << '\n';

    if (!options.keep_directory) {
        std::error_code remove_error2;
        fs::remove_all(options.directory, remove_error2);
    }
    return 0;
}
