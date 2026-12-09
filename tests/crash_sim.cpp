#include "ringlog/ringlog.hpp"
#include "ringlog/posix_storage.hpp"

#include "fault_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace ringlog;
using namespace ringlog::sim;

namespace {

struct AckedRecord {
    std::uint64_t sequence;
    std::vector<std::uint8_t> payload;
    std::uint32_t segment_id;
    std::uint64_t epoch;
};

struct RoundResult {
    std::uint64_t seed;
    bool reclaim_scenario;
    TearKind tear;
    bool injected_crash = false;
    std::size_t acked = 0;
    std::size_t recovered = 0;
    std::size_t verified_current = 0;
    std::size_t stale_checked = 0;
    std::string error;
};

struct FileRoundPaths {
    std::filesystem::path root;
    std::filesystem::path directory;
};

std::string tear_name(TearKind kind) {
    switch (kind) {
    case TearKind::HalfSector: return "half-sector";
    case TearKind::RandomByte: return "random-byte";
    case TearKind::SectorBoundary: return "sector-boundary";
    }
    return "unknown";
}

bool verify_recovery(const RecoveryResult& recovery,
                     const std::map<std::uint64_t, AckedRecord>& acked,
                     RoundResult& result) {
    bool ok = true;
    std::map<std::uint32_t, std::uint64_t> current_epoch;
    for (const RecoveredSegment& segment : recovery.segments) {
        if (!segment.descriptor_valid) {
            continue;
        }
        current_epoch[segment.segment_id] = segment.descriptor.epoch;
    }

    std::set<std::uint64_t> seen;
    std::map<std::uint64_t, const Record*> recovered_by_sequence;
    for (const Record& record : recovery.records) {
        result.recovered++;
        if (!seen.insert(record.sequence).second) {
            result.error = "duplicate recovered sequence";
            ok = false;
        }
        const auto epoch_it = current_epoch.find(record.segment_id);
        if (epoch_it == current_epoch.end() || epoch_it->second != record.epoch) {
            result.error = "stale or unknown-epoch record recovered";
            ok = false;
        }
        recovered_by_sequence.emplace(record.sequence, &record);
    }

    for (const auto& [sequence, acked_record] : acked) {
        const auto epoch_it = current_epoch.find(acked_record.segment_id);
        const bool generation_still_current =
            epoch_it != current_epoch.end() && epoch_it->second == acked_record.epoch;

        if (generation_still_current) {
            result.verified_current++;
            const auto recovered_it = recovered_by_sequence.find(sequence);
            if (recovered_it == recovered_by_sequence.end()) {
                result.error = "committed current-generation record missing";
                ok = false;
                continue;
            }
            if (recovered_it->second->payload != acked_record.payload) {
                result.error = "committed payload bytes changed after recovery";
                ok = false;
            }
            if (recovered_it->second->epoch != acked_record.epoch ||
                recovered_it->second->segment_id != acked_record.segment_id) {
                result.error = "recovered record identity changed";
                ok = false;
            }
        } else {
            result.stale_checked++;
            if (recovered_by_sequence.count(sequence) != 0) {
                result.error = "stale old-generation record resurrected";
                ok = false;
            }
        }
    }

    return ok;
}

RoundResult run_round(std::uint64_t round_index, std::uint64_t base_seed,
                      bool file_backend) {
    std::mt19937_64 rng(base_seed ^ (round_index * 0x9E3779B97F4A7C15ULL + 1));
    RoundResult result;
    result.seed = rng();
    result.reclaim_scenario = (round_index % 2 == 0);

    std::uniform_int_distribution<int> tear_distribution(0, 9);
    const int tear_choice = tear_distribution(rng);
    result.tear = tear_choice < 7 ? TearKind::HalfSector
                                  : tear_choice < 9 ? TearKind::RandomByte
                                                    : TearKind::SectorBoundary;

    Config config;
    config.fsync_each_append = true;
    config.max_payload = 256;

    std::uint32_t worker_count;
    int appends_per_worker;
    std::uint64_t crash_after;
    if (result.reclaim_scenario) {
        config.segment_count = 4 + static_cast<std::uint32_t>(rng() % 3);
        config.segment_capacity = 8 * 1024;
        config.reclaim_mode = Config::ReclaimMode::Ring;
        config.start_reclaimer = true;
        config.reclaim_interval = std::chrono::milliseconds{1};
        worker_count = 4;
        appends_per_worker = 40 + static_cast<int>(rng() % 81);
        crash_after = 10 + rng() % 220;
    } else {
        config.segment_count = 24 + static_cast<std::uint32_t>(rng() % 16);
        config.segment_capacity = 4 * 1024;
        config.reclaim_mode = Config::ReclaimMode::None;
        config.start_reclaimer = false;
        worker_count = 4;
        appends_per_worker = 12 + static_cast<int>(rng() % 12);
        crash_after = 3 + rng() % 80;
    }

    CrashController controller(result.seed ^ 0xA5A5A5A5A5A5A5A5ULL, crash_after,
                               result.tear);
    StorageFactory fault_factory;
    StorageFactory plain_factory;
    std::shared_ptr<std::vector<std::shared_ptr<MemoryStorage>>> memory_disks;
    std::shared_ptr<std::vector<std::shared_ptr<IStorage>>> file_disks;
    std::filesystem::path file_directory;

    if (file_backend) {
        const char* root_env = std::getenv("RINGLOG_FILE_CRASH_DIR");
        std::filesystem::path root =
            root_env != nullptr && *root_env != '\0'
                ? std::filesystem::path(root_env)
                : std::filesystem::path(std::getenv("TMPDIR") != nullptr
                                            ? std::getenv("TMPDIR")
                                            : "/tmp") /
                      "ringlog-file-crash";
        file_directory = root / ("round-" + std::to_string(round_index));
        std::filesystem::remove_all(file_directory);
        std::filesystem::create_directories(file_directory);
        config.directory = file_directory;

        file_disks = std::make_shared<std::vector<std::shared_ptr<IStorage>>>();
        file_disks->reserve(config.segment_count);
        for (std::uint32_t id = 0; id < config.segment_count; ++id) {
            char name[64];
            std::snprintf(name, sizeof(name), "segment-%04u.ring", id);
            file_disks->push_back(std::make_shared<PosixStorage>(
                file_directory / name, config.segment_capacity, true));
        }
        fault_factory = [file_disks, &controller](std::uint32_t id, std::uint64_t) {
            return std::make_unique<FaultStorage>((*file_disks).at(id), &controller);
        };
        plain_factory = make_posix_storage_factory(file_directory);
    } else {
        memory_disks =
            std::make_shared<std::vector<std::shared_ptr<MemoryStorage>>>();
        memory_disks->reserve(config.segment_count);
        for (std::uint32_t id = 0; id < config.segment_count; ++id) {
            memory_disks->push_back(
                std::make_shared<MemoryStorage>(config.segment_capacity));
        }
        fault_factory = [memory_disks, &controller](std::uint32_t id,
                                                    std::uint64_t) {
            return std::make_unique<FaultStorage>((*memory_disks).at(id), &controller);
        };
        plain_factory = [memory_disks](std::uint32_t id, std::uint64_t) {
            return std::make_unique<MemoryStorage>((*memory_disks).at(id)->bytes());
        };
    }

    std::map<std::uint64_t, AckedRecord> acked;
    std::mutex ledger_mutex;
    std::atomic<int> unexpected_errors{0};

    std::unique_ptr<RingLog> log;
    try {
        log = std::make_unique<RingLog>(config, fault_factory);
    } catch (const PowerLoss&) {
        // Power loss during preallocation/descriptor formatting is a valid round.
    } catch (const std::exception& error) {
        std::cerr << "round " << round_index << " constructor error: " << error.what() << '\n';
        unexpected_errors.fetch_add(1, std::memory_order_relaxed);
    }

    if (log) {
        std::vector<std::thread> workers;
        workers.reserve(worker_count);

        for (std::uint32_t worker = 0; worker < worker_count; ++worker) {
            workers.emplace_back([&, worker] {
                std::mt19937_64 worker_rng(
                    result.seed ^ (static_cast<std::uint64_t>(worker) *
                                   0xBF58476D1CE4E5B9ULL) ^
                    0x94D049BB133111EBULL);
                for (int iteration = 0; iteration < appends_per_worker; ++iteration) {
                    if (controller.crashed()) {
                        break;
                    }
                    std::vector<std::uint8_t> payload =
                        make_random_payload(result.seed, static_cast<int>(worker),
                                            iteration, worker_rng,
                                            result.reclaim_scenario ? 220 : 120);
                    try {
                        AppendResult appended = log->append(payload);
                        std::lock_guard lock(ledger_mutex);
                        acked.emplace(appended.sequence,
                                      AckedRecord{appended.sequence, std::move(payload),
                                                  appended.segment_id, appended.epoch});
                    } catch (const PowerLoss&) {
                        break;
                    } catch (const std::exception& error) {
                        std::cerr << "round " << round_index << " unexpected append error: "
                                  << error.what() << '\n';
                        unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
            });
        }

        for (std::thread& worker : workers) {
            worker.join();
        }
        log.reset();
    }

    result.injected_crash = controller.crashed();
    result.acked = acked.size();

    if (unexpected_errors.load() != 0) {
        result.error = "unexpected storage/log exception";
        return result;
    }

    RecoveryResult recovery = RingLog::scan(config, plain_factory);
    if (!verify_recovery(recovery, acked, result)) {
        std::cerr << "round " << round_index << " seed=" << result.seed
                  << " scenario=" << (result.reclaim_scenario ? "reclaim" : "boundary")
                  << " tear=" << tear_name(result.tear) << " crash="
                  << result.injected_crash << " acked=" << result.acked
                  << " recovered=" << result.recovered
                  << " verified_current=" << result.verified_current
                  << " stale_checked=" << result.stale_checked << " error="
                  << result.error << '\n';
    }
    return result;
}

int parse_u64(const std::string& text, std::uint64_t fallback) {
    try {
        return std::stoull(text);
    } catch (...) {
        return fallback;
    }
}

} // namespace

int main(int argc, char** argv) {
    std::uint64_t rounds = 300;
    std::uint64_t seed = 20261209ULL;
    bool file_backend = false;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--rounds" && i + 1 < argc) {
            rounds = parse_u64(argv[++i], rounds);
        } else if (argument == "--seed" && i + 1 < argc) {
            seed = parse_u64(argv[++i], seed);
        } else if (argument == "--backend" && i + 1 < argc) {
            const std::string backend = argv[++i];
            if (backend == "file" || backend == "posix") {
                file_backend = true;
            } else if (backend != "memory") {
                std::cerr << "unknown backend: " << backend << " (expected memory|file)\n";
                return 2;
            }
        } else if (argument == "--help") {
            std::cout << "usage: ringlog_crash_sim [--rounds N] [--seed S] "
                         "[--backend memory|file]\n";
            return 0;
        }
    }

    std::size_t failures = 0;
    std::size_t half_tears = 0;
    std::size_t random_tears = 0;
    std::size_t boundary_tears = 0;
    std::size_t total_acked = 0;
    std::size_t total_recovered = 0;
    std::size_t total_verified = 0;
    std::size_t total_stale_checked = 0;
    std::size_t reclaim_rounds = 0;

    const auto start = std::chrono::steady_clock::now();
    for (std::uint64_t round = 0; round < rounds; ++round) {
        RoundResult result = run_round(round, seed, file_backend);
        if (!result.error.empty()) {
            ++failures;
        }
        half_tears += result.tear == TearKind::HalfSector;
        random_tears += result.tear == TearKind::RandomByte;
        boundary_tears += result.tear == TearKind::SectorBoundary;
        reclaim_rounds += result.reclaim_scenario;
        total_acked += result.acked;
        total_recovered += result.recovered;
        total_verified += result.verified_current;
        total_stale_checked += result.stale_checked;

        if ((round + 1) % 100 == 0 || round + 1 == rounds) {
            std::cout << "completed " << (round + 1) << "/" << rounds
                      << " failures=" << failures
                      << " current_committed_verified=" << total_verified
                      << " old_generations_checked=" << total_stale_checked << '\n';
        }
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    std::cout << "crash simulation summary\n"
              << "  rounds=" << rounds << " seed=" << seed
              << " backend=" << (file_backend ? "posix-file" : "memory-disk")
              << " elapsed_ms=" << elapsed.count()
              << '\n'
              << "  scenarios: reclaim=" << reclaim_rounds
              << " boundary=" << rounds - reclaim_rounds << '\n'
              << "  tears: half_sector=" << half_tears << " random_byte=" << random_tears
              << " sector_boundary=" << boundary_tears << '\n'
              << "  acked_ledger=" << total_acked << " recovered_records=" << total_recovered
              << '\n'
              << "  committed_current_records_verified=" << total_verified << '\n'
              << "  stale_generation_records_checked=" << total_stale_checked << '\n';

    if (failures != 0) {
        std::cerr << "crash simulation FAILED: " << failures << " rounds\n";
        return 1;
    }
    std::cout << "crash simulation passed: zero current committed loss and zero stale resurrection\n";
    return 0;
}
