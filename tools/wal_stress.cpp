#include "gsb/wal_batch_kernel.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

using namespace gsb::wal;
using Clock = std::chrono::steady_clock;

namespace {

struct Options {
    std::filesystem::path data_dir;
    bool quick = false;
    bool assert_latency = false;
    unsigned burst_threads = 16;
    unsigned payload_bytes = 64;
    std::uint64_t phase_ms = 700;
    std::uint64_t single_ms = 1200;
    int cycles = 3;
    std::uint64_t segment_bytes = 262144;
    std::uint64_t max_merge_wait_ns = 120'000;
};

struct LatencyStats {
    std::uint64_t count = 0;
    std::int64_t min_ns = 0;
    std::int64_t p50_ns = 0;
    std::int64_t p95_ns = 0;
    std::int64_t p99_ns = 0;
    std::int64_t max_ns = 0;
    double mean_ns = 0.0;
};

struct PhaseResult {
    std::string name;
    unsigned threads = 0;
    std::uint64_t operations = 0;
    double elapsed_seconds = 0.0;
    LatencyStats latency;
};

std::filesystem::path default_data_dir() {
    const char* root = std::getenv("GSB_WAL_TMPDIR");
    if (root == nullptr || *root == '\0') {
        root = std::getenv("TMPDIR");
    }
    if (root != nullptr && *root != '\0') {
        return std::filesystem::path(root) /
               ("gsb-wal-stress-" + std::to_string(::getpid()));
    }
    return std::filesystem::current_path() / "build-tmp" /
           ("gsb-wal-stress-" + std::to_string(::getpid()));
}

LatencyStats summarize(std::vector<std::int64_t> samples) {
    LatencyStats stats;
    stats.count = samples.size();
    if (samples.empty()) {
        return stats;
    }
    std::sort(samples.begin(), samples.end());
    stats.min_ns = samples.front();
    stats.max_ns = samples.back();
    stats.p50_ns = samples[static_cast<std::size_t>(0.50 * (samples.size() - 1))];
    stats.p95_ns = samples[static_cast<std::size_t>(0.95 * (samples.size() - 1))];
    stats.p99_ns = samples[static_cast<std::size_t>(0.99 * (samples.size() - 1))];
    double sum = 0.0;
    for (std::int64_t sample : samples) {
        sum += static_cast<double>(sample);
    }
    stats.mean_ns = sum / static_cast<double>(samples.size());
    return stats;
}

PhaseResult run_phase(WalBatchKernel& kernel,
                     const std::string& name,
                     unsigned thread_count,
                     std::uint64_t duration_ms,
                     unsigned payload_bytes) {
    std::vector<std::vector<std::int64_t>> per_thread(thread_count);
    std::vector<std::exception_ptr> errors(thread_count);
    std::vector<std::thread> workers;
    workers.reserve(thread_count);

    const auto start = Clock::now();
    const auto deadline = start + std::chrono::milliseconds(duration_ms);

    for (unsigned thread = 0; thread < thread_count; ++thread) {
        workers.emplace_back([&, thread] {
            try {
                std::vector<std::byte> payload(payload_bytes);
                for (unsigned i = 0; i < payload_bytes; ++i) {
                    payload[i] = static_cast<std::byte>(
                        (static_cast<unsigned>(i) * 31U + thread * 17U) & 0xFFU);
                }
                std::vector<std::int64_t>& samples = per_thread[thread];
                samples.reserve(20000);
                while (Clock::now() < deadline) {
                    const auto before = Clock::now();
                    const CommitOutcome outcome = kernel.submit(
                        std::span<const std::byte>(payload.data(), payload.size()));
                    const auto after = Clock::now();
                    if (outcome.record_sequence == 0 || outcome.batch_id == 0) {
                        throw std::runtime_error("invalid commit outcome");
                    }
                    samples.push_back(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            after - before)
                            .count());
                }
            } catch (...) {
                errors[thread] = std::current_exception();
            }
        });
    }

    for (std::thread& worker : workers) {
        worker.join();
    }
    for (const std::exception_ptr& error : errors) {
        if (error != nullptr) {
            try {
                std::rethrow_exception(error);
            } catch (const std::exception& ex) {
                std::cerr << "stress worker failed: " << ex.what() << '\n';
            }
            std::exit(2);
        }
    }

    std::vector<std::int64_t> all_samples;
    std::uint64_t operations = 0;
    for (auto& samples : per_thread) {
        operations += samples.size();
        all_samples.insert(all_samples.end(), samples.begin(), samples.end());
    }
    const auto end = Clock::now();

    PhaseResult result;
    result.name = name;
    result.threads = thread_count;
    result.operations = operations;
    result.elapsed_seconds =
        std::chrono::duration<double>(end - start).count();
    result.latency = summarize(std::move(all_samples));
    return result;
}

void print_phase(const PhaseResult& phase) {
    const double throughput = phase.elapsed_seconds > 0.0
                                  ? static_cast<double>(phase.operations) /
                                        phase.elapsed_seconds
                                  : 0.0;
    std::cout << "PHASE " << std::left << std::setw(18) << phase.name
              << " threads=" << std::right << std::setw(2) << phase.threads
              << " ops=" << std::setw(8) << phase.operations
              << " throughput=" << std::fixed << std::setprecision(0)
              << std::setw(10) << throughput << "/s"
              << " latency_ns min/p50/p95/p99/max="
              << phase.latency.min_ns << '/' << phase.latency.p50_ns << '/'
              << phase.latency.p95_ns << '/' << phase.latency.p99_ns << '/'
              << phase.latency.max_ns
              << " mean=" << std::setprecision(1) << phase.latency.mean_ns
              << '\n';
}

std::uint64_t count_recovered_records(const std::filesystem::path& directory) {
    const auto batches = SegmentWal::recover_all(directory);
    std::uint64_t records = 0;
    std::uint64_t cross_batches = 0;
    for (const RecoveredBatch& batch : batches) {
        records += batch.records.size();
        cross_batches += batch.crosses_segment ? 1ULL : 0ULL;
    }
    std::cout << "RECOVERY directory=" << directory.string()
              << " batches=" << batches.size()
              << " records=" << records
              << " cross_segment_batches=" << cross_batches << '\n';
    return records;
}

WalConfig make_config(const Options& options,
                     const std::filesystem::path& directory) {
    WalConfig config;
    config.directory = directory;
    config.segment_max_bytes = options.segment_bytes;
    config.target_batch_records = 32;
    config.target_batch_bytes = 32ULL * 1024;
    config.max_batch_records = 256;
    config.max_batch_bytes = 256ULL * 1024;
    config.min_merge_wait = Duration::zero();
    config.max_merge_wait =
        std::chrono::nanoseconds(options.max_merge_wait_ns);
    config.low_load_submitters = 1;
    config.burst_submitters = options.burst_threads;
    config.fsync_on_commit = false;
    return config;
}

int run_single_latency(const Options& options) {
    const auto directory = options.data_dir / "single-concurrency";
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    WalBatchKernel kernel(make_config(options, directory));
    kernel.start();
    PhaseResult phase = run_phase(kernel, "single", 1, options.single_ms,
                                 options.payload_bytes);
    kernel.stop();
    print_phase(phase);
    const std::uint64_t recovered = count_recovered_records(directory);
    const KernelStats stats = kernel.stats();
    std::cout << "STATS single batches=" << stats.batches_committed
              << " immediate=" << stats.immediate_batches
              << " adaptive=" << stats.adaptive_batches
              << " deadline=" << stats.deadline_batches
              << " avg_merge_ns=" << stats.average_merge_wait_ns
              << " current_wait_ns=" << stats.current_dynamic_wait_ns << '\n';

    if (recovered != phase.operations) {
        std::cerr << "atomicity check failed: recovered " << recovered
                  << " expected " << phase.operations << '\n';
        return 1;
    }
    if (options.assert_latency && phase.latency.p99_ns > 1'000'000) {
        std::cerr << "single-concurrency p99 latency too high: "
                  << phase.latency.p99_ns << " ns\n";
        return 1;
    }
    return 0;
}

int run_load_mutation(const Options& options) {
    const auto directory = options.data_dir / "load-mutation";
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    WalBatchKernel kernel(make_config(options, directory));
    kernel.start();

    std::vector<PhaseResult> phases;
    std::uint64_t expected_operations = 0;
    for (int cycle = 0; cycle < options.cycles; ++cycle) {
        PhaseResult light = run_phase(
            kernel, "light-" + std::to_string(cycle + 1), 1,
            options.phase_ms, options.payload_bytes);
        phases.push_back(light);
        expected_operations += light.operations;

        PhaseResult burst = run_phase(
            kernel, "burst-" + std::to_string(cycle + 1),
            options.burst_threads, options.phase_ms,
            options.payload_bytes);
        phases.push_back(burst);
        expected_operations += burst.operations;
    }

    kernel.stop();
    for (const PhaseResult& phase : phases) {
        print_phase(phase);
    }
    const std::uint64_t recovered = count_recovered_records(directory);
    const KernelStats stats = kernel.stats();
    std::cout << "STATS mutation submissions=" << stats.submissions
              << " batches=" << stats.batches_committed
              << " records=" << stats.records_committed
              << " immediate=" << stats.immediate_batches
              << " adaptive=" << stats.adaptive_batches
              << " deadline=" << stats.deadline_batches
              << " early_catch=" << stats.early_catch_batches
              << " max_batch=" << stats.max_batch_records
              << " avg_merge_ns=" << stats.average_merge_wait_ns
              << " current_wait_ns=" << stats.current_dynamic_wait_ns
              << " smoothed_fill=" << std::fixed << std::setprecision(3)
              << stats.smoothed_fill << '\n';

    if (recovered != expected_operations ||
        stats.records_committed != expected_operations) {
        std::cerr << "mutation atomicity check failed: recovered=" << recovered
                  << " committed=" << stats.records_committed
                  << " expected=" << expected_operations << '\n';
        return 1;
    }
    if (stats.fatal) {
        std::cerr << "kernel reported fatal error\n";
        return 1;
    }

    if (options.assert_latency) {
        for (const PhaseResult& phase : phases) {
            const bool light = phase.name.rfind("light-", 0) == 0;
            const std::int64_t limit = light ? 1'000'000 : 5'000'000;
            if (phase.latency.p99_ns > limit) {
                std::cerr << phase.name << " p99 latency "
                          << phase.latency.p99_ns << " ns exceeds " << limit
                          << " ns\n";
                return 1;
            }
        }
    }
    return 0;
}

void print_usage(const char* program) {
    std::cout << "Usage: " << program << " [options]\n"
              << "  --data-dir PATH       WAL root directory\n"
              << "  --quick               Short smoke/TSAN profile\n"
              << "  --assert-latency      Fail on generous latency caps\n"
              << "  --burst-threads N     Burst concurrency (default 16)\n"
              << "  --phase-ms N          Phase duration (default 700)\n"
              << "  --single-ms N         Single-concurrency duration (default 1200)\n"
              << "  --cycles N            Light/burst cycles (default 3)\n"
              << "  --payload-bytes N     Record payload size (default 64)\n";
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    options.data_dir = default_data_dir();

    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto next_value = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << name << '\n';
                std::exit(3);
            }
            return argv[++i];
        };
        if (argument == "--help" || argument == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (argument == "--quick") {
            options.quick = true;
        } else if (argument == "--assert-latency") {
            options.assert_latency = true;
        } else if (argument == "--data-dir") {
            options.data_dir = next_value("--data-dir");
        } else if (argument == "--burst-threads") {
            options.burst_threads = static_cast<unsigned>(
                std::stoul(next_value("--burst-threads")));
        } else if (argument == "--phase-ms") {
            options.phase_ms = std::stoull(next_value("--phase-ms"));
        } else if (argument == "--single-ms") {
            options.single_ms = std::stoull(next_value("--single-ms"));
        } else if (argument == "--cycles") {
            options.cycles = std::stoi(next_value("--cycles"));
        } else if (argument == "--payload-bytes") {
            options.payload_bytes = static_cast<unsigned>(
                std::stoul(next_value("--payload-bytes")));
        } else {
            std::cerr << "unknown argument: " << argument << '\n';
            print_usage(argv[0]);
            return 3;
        }
    }

    if (options.quick) {
        options.burst_threads = std::min<unsigned>(options.burst_threads, 8);
        options.phase_ms = 120;
        options.single_ms = 250;
        options.cycles = 2;
    }

    std::error_code error;
    std::filesystem::create_directories(options.data_dir, error);
    if (error) {
        std::cerr << "cannot create data directory " << options.data_dir.string()
                  << ": " << error.message() << '\n';
        return 3;
    }

    std::cout << "WAL load stress: data=" << options.data_dir.string()
              << " quick=" << options.quick
              << " burst_threads=" << options.burst_threads
              << " phase_ms=" << options.phase_ms
              << " cycles=" << options.cycles << '\n';

    int result = run_single_latency(options);
    if (result != 0) {
        return result;
    }
    return run_load_mutation(options);
}
