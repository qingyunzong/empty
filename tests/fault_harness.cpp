#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <random>
#include <string>

#include "manifest_kernel/error.hpp"
#include "manifest_kernel/crc32.hpp"
#include "manifest_kernel/manager.hpp"

#include "test_util.hpp"

using namespace mk;

namespace {

std::uint64_t option_u64(const std::map<std::string, std::string>& options,
                         const std::string& key,
                         std::uint64_t fallback) {
    const auto found = options.find(key);
    if (found == options.end() || found->second.empty()) return fallback;
    return std::stoull(found->second);
}

int option_int(const std::map<std::string, std::string>& options,
               const std::string& key,
               int fallback) {
    const auto found = options.find(key);
    if (found == options.end() || found->second.empty()) return fallback;
    return std::stoi(found->second);
}

bool has_flag(const std::map<std::string, std::string>& options, const std::string& key) {
    const auto found = options.find(key);
    return found != options.end();
}

ManifestEntry make_fault_entry(std::uint64_t id, std::uint64_t operation) {
    ManifestEntry entry;
    entry.file_id = id;
    entry.name = mktest::data_file_name(id);
    entry.size = 2048 + id * 31 + operation % 127;
    entry.checksum = static_cast<std::uint32_t>(0xabcdef01U ^ (id * 131U) ^ operation);
    entry.level = static_cast<std::uint32_t>(operation % 6);
    entry.flags = static_cast<std::uint32_t>(operation % 4);
    return entry;
}

int run_setup(const std::string& directory_argument,
              const std::map<std::string, std::string>& options) {
    const std::filesystem::path directory = directory_argument;
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) throw std::runtime_error("cannot create setup directory");

    const std::uint64_t files = option_u64(options, "--files", 128);
    const std::uint64_t orphans = option_u64(options, "--orphans", 32);
    const std::uint64_t operations = option_u64(options, "--ops", 500);
    if (files == 0) throw std::runtime_error("--files must be positive");

    auto manager = ManifestManager::open(directory);
    for (std::uint64_t id = 1; id <= files; ++id) {
        const std::string name = mktest::data_file_name(id);
        const std::filesystem::path data_path = directory / name;
        const std::string content = "fault-live-data-" + std::to_string(id);
        mktest::write_bytes_file(data_path, content);
        ManifestEntry entry = make_fault_entry(id, id);
        entry.size = content.size();
        entry.checksum = crc32_file(data_path);
        manager->add_file(entry);
    }

    for (std::uint64_t id = 0; id < orphans; ++id) {
        mktest::write_bytes_file(directory / ("fault-orphan-" + std::to_string(id) + ".sst"),
                                 "orphan");
    }
    for (int id = 0; id < 16; ++id) {
        mktest::write_bytes_file(directory / ("fault-temp-" + std::to_string(id) + ".tmp"),
                                 "temp");
    }

    std::mt19937_64 random(0x51f15eEDULL);
    for (std::uint64_t operation = 0; operation < operations; ++operation) {
        const std::uint64_t id = 1 + random() % files;
        manager->add_file(make_fault_entry(id, operation + 1));
    }

    std::cout << "SETUP_OK dir=" << directory.string() << " files=" << files
              << " orphans=" << orphans << " temp_files=16 ops=" << operations
              << " generation=" << manager->generation()
              << " sequence=" << manager->sequence() << std::endl;
    return 0;
}

int run_compact(const std::string& directory_argument,
                const std::map<std::string, std::string>& options) {
    auto manager = ManifestManager::open(directory_argument);
    const int rounds = option_int(options, "--rounds", 1);
    for (int round = 0; round < rounds; ++round) {
        const CompactionResult result = manager->compact();
        std::cout << "COMPACT_OK round=" << round + 1
                  << " old_generation=" << result.old_generation
                  << " new_generation=" << result.new_generation
                  << " entries=" << result.live_entries
                  << " old_bytes=" << result.old_manifest_bytes
                  << " compact_bytes=" << result.new_manifest_bytes
                  << " delta_frames=" << result.delta_frames_copied
                  << " obsolete_removed=" << result.obsolete_manifests_removed
                  << " reclaimed_bytes=" << result.obsolete_bytes_reclaimed << std::endl;
    }
    return 0;
}

int run_recover(const std::string& directory_argument,
                const std::map<std::string, std::string>& options) {
    auto manager = ManifestManager::open(directory_argument);
    const ManifestView view = manager->view();
    const PointerRecord pointer = manager->active_pointer_record();
    std::cout << "RECOVER_OK dir=" << directory_argument
              << " generation=" << manager->generation()
              << " sequence=" << manager->sequence()
              << " entries=" << view.entries.size()
              << " pointer_role=" << pointer.role
              << " pointer_generation=" << pointer.generation
              << " manifest=" << pointer.manifest_name << std::endl;

    const std::uint64_t expected = option_u64(options, "--expect", 0);
    if (expected != 0 && view.entries.size() != expected) {
        throw std::runtime_error("expected " + std::to_string(expected) + " entries, got " +
                                 std::to_string(view.entries.size()));
    }

    if (!has_flag(options, "--no-reconcile")) {
        const ReconcileReport report = manager->reconcile_orphans();
        std::cout << "RECONCILE_OK scanned=" << report.regular_files_scanned
                  << " referenced_present=" << report.referenced_files_present
                  << " orphans_removed=" << report.orphan_files_removed
                  << " temp_removed=" << report.temporary_files_removed
                  << " missing_referenced=" << report.missing_referenced_files
                  << " reclaimed_bytes=" << report.bytes_reclaimed << std::endl;
        if (report.missing_referenced_files != 0) {
            throw std::runtime_error("referenced data files are missing");
        }

        const ManifestGcReport gc = manager->garbage_collect_manifests(2);
        std::cout << "GC_OK manifests_removed=" << gc.removed_manifests
                  << " temp_metadata_removed=" << gc.removed_temporary_metadata
                  << " reclaimed_bytes=" << gc.reclaimed_bytes << std::endl;
    }

    if (has_flag(options, "--verify")) {
        const RecoveredManifest recovered = ManifestRecovery(directory_argument).recover();
        if (expected != 0 && recovered.state.size() != expected) {
            throw std::runtime_error("verification entry count mismatch");
        }
        if (!recovered.warnings.empty()) {
            for (const std::string& warning : recovered.warnings) {
                std::cerr << "RECOVER_WARNING " << warning << '\n';
            }
        }
        std::cout << "VERIFY_OK entries=" << recovered.state.size()
                  << " source=" << static_cast<int>(recovered.source) << std::endl;
    }
    return 0;
}

void print_usage() {
    std::cerr << "Usage:\n"
                 "  mk_fault_harness setup <dir> [--files N] [--orphans N] [--ops N]\n"
                 "  mk_fault_harness compact <dir> [--rounds N]\n"
                 "  mk_fault_harness recover <dir> [--expect N] [--reconcile|--no-reconcile]\n"
                 "                             [--verify]\n";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2) {
            print_usage();
            return 2;
        }
        const std::string mode = argv[1];
        std::string directory;
        std::map<std::string, std::string> options;
        for (int index = 2; index < argc; ++index) {
            const std::string token = argv[index];
            if (token.rfind("--", 0) == 0) {
                std::string value;
                if (index + 1 < argc && std::string(argv[index + 1]).rfind("--", 0) != 0) {
                    value = argv[++index];
                }
                options[token] = value;
            } else if (directory.empty()) {
                directory = token;
            }
        }

        if (directory.empty()) {
            print_usage();
            return 2;
        }
        if (mode == "setup") return run_setup(directory, options);
        if (mode == "compact") return run_compact(directory, options);
        if (mode == "recover") return run_recover(directory, options);
        print_usage();
        return 2;
    } catch (const ManifestError& error) {
        std::cerr << "HARNESS_MANIFEST_ERROR code=" << static_cast<int>(error.code()) << " "
                  << error.what() << '\n';
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "HARNESS_ERROR " << error.what() << '\n';
        return 2;
    }
}
