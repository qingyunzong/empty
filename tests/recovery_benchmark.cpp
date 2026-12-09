#include "ps/ps_kernel.hpp"

#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace ps;

namespace {

std::string make_value(std::uint64_t round, Key key) {
    std::string value(72, 'P');
    char prefix[64];
    const int length = std::snprintf(prefix, sizeof(prefix), "round=%06llu key=%012llu ",
                                     static_cast<unsigned long long>(round),
                                     static_cast<unsigned long long>(key));
    if (length > 0) {
        value.replace(0, static_cast<std::size_t>(length), prefix,
                      static_cast<std::size_t>(length));
    }
    return value;
}

} // namespace

int main(int argc, char** argv) {
    bool quick = false;
    bool delta_mode = false;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--quick") {
            quick = true;
        } else if (argument == "--delta") {
            delta_mode = true;
        }
    }

    const std::uint64_t key_count = quick ? 40'000 : 200'000;
    const std::uint64_t rounds = quick ? 3 : 5;
    const std::uint64_t checkpoint_every = quick ? 20'000 : 100'000;
    const std::string root =
        temporary_directory() + "/ps-recovery-bench-" + std::to_string(::getpid());
    fs::remove_all(root);

    Config config;
    config.directory = root;
    config.wal_fsync = false;
    config.artifact_fsync = true;

    std::uint64_t operations = 0;
    std::uint64_t checkpoints = 0;
    const auto setup_started = std::chrono::steady_clock::now();
    {
        auto db = PersistentSkipList::open(config);
        const std::uint64_t base_rounds = delta_mode ? rounds - 1 : rounds;
        for (std::uint64_t round = 0; round < base_rounds; ++round) {
            for (Key key = 0; key < static_cast<Key>(key_count); ++key) {
                db->put(key, make_value(round, key));
                ++operations;
                if (operations % checkpoint_every == 0) {
                    const CheckpointReport report = db->checkpoint();
                    ++checkpoints;
                    std::cout << "checkpoint#" << checkpoints
                              << " anchor=" << report.anchor_sequence
                              << " entries=" << report.live_entries
                              << " ms=" << report.checkpoint_milliseconds() << '\n';
                }
            }
        }

        if (delta_mode) {
            const CheckpointReport base_checkpoint = db->checkpoint();
            ++checkpoints;
            std::cout << "delta base checkpoint anchor=" << base_checkpoint.anchor_sequence
                      << " entries=" << base_checkpoint.live_entries
                      << " ms=" << base_checkpoint.checkpoint_milliseconds() << '\n';

            // Accumulate a large post-anchor WAL delta without another snapshot.
            for (Key key = 0; key < static_cast<Key>(key_count); ++key) {
                db->put(key, make_value(rounds - 1, key));
                ++operations;
            }
            std::cout << "delta WAL updates after anchor=" << key_count << '\n';
        } else {
            const CheckpointReport final_checkpoint = db->checkpoint();
            ++checkpoints;
            std::cout << "final checkpoint anchor=" << final_checkpoint.anchor_sequence
                      << " entries=" << final_checkpoint.live_entries
                      << " bytes=" << final_checkpoint.snapshot_bytes
                      << " ms=" << final_checkpoint.checkpoint_milliseconds() << '\n';
        }
        db->close();
    }
    const double setup_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - setup_started)
            .count();

    const auto recovery_started = std::chrono::steady_clock::now();
    auto recovered = PersistentSkipList::open(config);
    const auto recovery_finished = std::chrono::steady_clock::now();
    const double recovery_ms =
        std::chrono::duration<double, std::milli>(recovery_finished - recovery_started).count();
    const RecoveryReport& report = recovered->recovery_report();

    std::uint64_t verified = 0;
    for (Key key = 0; key < static_cast<Key>(key_count); ++key) {
        const auto actual = recovered->get(key);
        const std::string expected = make_value(rounds - 1, key);
        if (!actual.has_value() || *actual != expected) {
            std::cerr << "benchmark state mismatch at key=" << key << '\n';
            recovered->close();
            return 2;
        }
        ++verified;
    }
    const std::vector<Entry> entries = recovered->entries();
    if (entries.size() != key_count || verified != key_count) {
        std::cerr << "benchmark entry count mismatch entries=" << entries.size()
                  << " verified=" << verified << " expected=" << key_count << '\n';
        recovered->close();
        return 2;
    }

    std::cout << "PS_BENCHMARK_RESULT"
              << " mode=" << (quick ? "quick" : "full")
              << (delta_mode ? "-delta" : "")
              << " keys=" << key_count
              << " rounds=" << rounds
              << " updates=" << operations
              << " checkpoints=" << checkpoints
              << " setup_ms=" << setup_ms
              << " recovery_ms=" << recovery_ms
              << " measured_report_ms=" << report.recovery_milliseconds()
              << " snapshot_anchor=" << report.snapshot_anchor
              << " snapshot_entries=" << report.snapshot_entries
              << " wal_replayed=" << report.wal_records_replayed
              << " wal_bytes_scanned=" << report.wal_bytes_scanned
              << " temp_removed=" << report.temporary_artifacts_removed
              << " segments_removed=" << report.wal_segments_removed
              << " root=" << root << '\n';

    recovered->close();
    fs::remove_all(root);

    double recovery_limit_ms = 1000.0;
    if (const char* limit_environment = std::getenv("PS_RECOVERY_LIMIT_MS");
        limit_environment != nullptr && *limit_environment != '\0') {
        try {
            recovery_limit_ms = std::stod(limit_environment);
        } catch (const std::exception&) {
            recovery_limit_ms = 1000.0;
        }
    }

    if (recovery_ms >= recovery_limit_ms) {
        std::cerr << "recovery target missed: " << recovery_ms << " ms >= "
                  << recovery_limit_ms << " ms\n";
        return 3;
    }
    std::cout << "ps_recovery_benchmark: sub-second recovery and full state equivalence verified\n";
    return 0;
}
