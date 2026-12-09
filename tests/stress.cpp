#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "manifest_kernel/crc32.hpp"
#include "manifest_kernel/fs.hpp"
#include "manifest_kernel/manager.hpp"

#include "test_util.hpp"

using namespace mk;
using clock_seconds = std::chrono::duration<double>;

namespace {

struct StressConfig {
    std::filesystem::path directory;
    std::uint64_t files = 2000;
    int rounds = 100;
    std::uint64_t operations_per_round = 1000;
    int reader_threads = 4;
    bool keep_directory = false;
};

StressConfig parse_config(int argc, char** argv) {
    StressConfig config;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        auto next_value = [&]() -> std::string {
            if (index + 1 >= argc) throw std::runtime_error("missing value for " + argument);
            return argv[++index];
        };
        if (argument == "--dir") config.directory = next_value();
        else if (argument == "--files") config.files = std::stoull(next_value());
        else if (argument == "--rounds") config.rounds = std::stoi(next_value());
        else if (argument == "--ops") config.operations_per_round = std::stoull(next_value());
        else if (argument == "--readers") config.reader_threads = std::stoi(next_value());
        else if (argument == "--keep") config.keep_directory = true;
        else throw std::runtime_error("unknown argument: " + argument);
    }
    if (config.files == 0 || config.rounds <= 0) throw std::runtime_error("files and rounds must be positive");
    return config;
}

ManifestEntry stress_entry(std::uint64_t id, std::uint32_t round, std::uint64_t operation) {
    ManifestEntry entry;
    entry.file_id = id;
    entry.name = mktest::data_file_name(id);
    entry.size = 4096 + id * 64 + round * 17 + operation % 257;
    entry.checksum = static_cast<std::uint32_t>(0x9e3779b97f4a7c15ULL ^
                                               (id * 0xbf58476d1ce4e5b9ULL) ^
                                               (operation * 0x94d049bb133111ebULL));
    entry.level = static_cast<std::uint32_t>((round + operation) % 7);
    entry.flags = static_cast<std::uint32_t>(operation % 8);
    return entry;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const StressConfig config = parse_config(argc, argv);
        const bool owns_directory = config.directory.empty();
        std::filesystem::path work = config.directory;
        if (owns_directory) work = mktest::make_temp_directory("mk-stress");
        std::error_code error;
        std::filesystem::create_directories(work, error);
        if (error) throw std::runtime_error("cannot create stress directory");

        std::cout << "STRESS_START dir=" << work.string()
                  << " files=" << config.files << " rounds=" << config.rounds
                  << " ops_per_round=" << config.operations_per_round
                  << " readers=" << config.reader_threads << '\n';

        auto manager = ManifestManager::open(work);
        for (std::uint64_t id = 1; id <= config.files; ++id) {
            const std::string name = mktest::data_file_name(id);
            const std::filesystem::path data_path = work / name;
            const std::string content = "stress-data-" + std::to_string(id) + "-" +
                                        std::string(16, static_cast<char>('A' + id % 26));
            mktest::write_bytes_file(data_path, content);
            ManifestEntry entry = stress_entry(id, 0, id);
            entry.size = content.size();
            entry.checksum = crc32_file(data_path);
            manager->add_file(entry);
        }

        const std::uint64_t orphan_count = std::min<std::uint64_t>(500, config.files / 4 + 1);
        constexpr std::uint64_t temporary_count = 24;
        for (std::uint64_t id = 0; id < orphan_count; ++id) {
            mktest::write_bytes_file(work / ("stress-orphan-" + std::to_string(id) + ".sst"),
                                     "orphan-data");
        }
        for (std::uint64_t id = 0; id < temporary_count; ++id) {
            mktest::write_bytes_file(work / ("stress-temp-" + std::to_string(id) + ".tmp"),
                                     "temporary");
        }

        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> reader_reads{0};
        std::atomic<bool> reader_failure{false};
        std::vector<std::thread> readers;
        for (int thread_index = 0; thread_index < config.reader_threads; ++thread_index) {
            readers.emplace_back([&] {
                while (!stop.load(std::memory_order_relaxed)) {
                    const ManifestView view = manager->view();
                    if (view.entries.size() != config.files) {
                        reader_failure.store(true, std::memory_order_relaxed);
                        return;
                    }
                    reader_reads.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
            });
        }

        const auto start = std::chrono::steady_clock::now();
        std::uint64_t total_operations = 0;
        std::uint64_t max_old_bytes = 0;
        std::uint64_t max_compact_bytes = 0;
        std::uint64_t total_gc_removed = 0;

        for (int round = 0; round < config.rounds; ++round) {
            std::mt19937_64 random(0x123456789abcdef0ULL ^
                                   static_cast<std::uint64_t>(round + 1));
            for (std::uint64_t operation = 0; operation < config.operations_per_round;
                 ++operation) {
                const std::uint64_t id = 1 + random() % config.files;
                manager->add_file(stress_entry(id, static_cast<std::uint32_t>(round),
                                              total_operations + operation + 1));
            }
            total_operations += config.operations_per_round;

            const std::filesystem::path active_path = manager->active_manifest_path();
            const std::uint64_t old_bytes = fsutil::file_size(active_path);
            max_old_bytes = std::max(max_old_bytes, old_bytes);

            const CompactionResult result = manager->compact();
            if (result.live_entries != config.files) {
                throw std::runtime_error("compaction lost entries");
            }
            max_compact_bytes = std::max(max_compact_bytes, result.new_manifest_bytes);
            total_gc_removed += result.obsolete_manifests_removed;

            if ((round + 1) % std::max(1, config.rounds / 10) == 0) {
                std::cout << "STRESS_PROGRESS round=" << round + 1
                          << " generation=" << result.new_generation
                          << " old_bytes=" << old_bytes
                          << " compact_bytes=" << result.new_manifest_bytes
                          << " gc_removed=" << result.obsolete_manifests_removed << '\n';
            }
        }

        stop.store(true, std::memory_order_relaxed);
        for (std::thread& reader : readers) reader.join();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);

        if (reader_failure.load()) throw std::runtime_error("concurrent reader observed entry loss");
        if (manager->view().entries.size() != config.files) {
            throw std::runtime_error("final in-memory state has wrong entry count");
        }

        const ReconcileReport report = manager->reconcile_orphans();
        if (report.orphan_files_removed != orphan_count ||
            report.temporary_files_removed != temporary_count) {
            throw std::runtime_error("orphan reconciliation counts mismatch");
        }
        manager.reset();

        auto reopened = ManifestManager::open(work);
        if (reopened->view().entries.size() != config.files) {
            throw std::runtime_error("reopened manifest entry count mismatch");
        }
        ReconcileOptions idempotent_options;
        idempotent_options.write_audit_log = false;
        const ReconcileReport second_report = reopened->reconcile_orphans(idempotent_options);
        if (second_report.orphan_files_removed != 0 ||
            second_report.temporary_files_removed != 0) {
            throw std::runtime_error("reconciliation is not idempotent");
        }

        std::cout << "STRESS_RESULT {\"status\":\"ok\",\"dir\":\"" << work.string()
                  << "\",\"files\":" << config.files << ",\"rounds\":" << config.rounds
                  << ",\"operations\":" << total_operations << ",\"reader_reads\":"
                  << reader_reads.load() << ",\"elapsed_ms\":" << elapsed.count()
                  << ",\"max_append_manifest_bytes\":" << max_old_bytes
                  << ",\"max_compact_manifest_bytes\":" << max_compact_bytes
                  << ",\"obsolete_manifests_removed\":" << total_gc_removed
                  << ",\"orphans_removed\":" << report.orphan_files_removed
                  << ",\"temp_removed\":" << report.temporary_files_removed
                  << ",\"bytes_reclaimed\":" << report.bytes_reclaimed << "}\n";

        if (owns_directory && !config.keep_directory) mktest::remove_directory(work);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "STRESS_FAILED: " << error.what() << '\n';
        return 1;
    }
}
