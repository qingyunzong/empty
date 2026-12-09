#include "ps/ps_kernel.hpp"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace ps;

namespace {

int g_failures = 0;

#define POWER_CHECK(condition)                                                                 \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            std::cerr << "POWER CHECK failed: " #condition " at " << __FILE__ << ':'           \
                      << __LINE__ << '\n';                                                     \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (false)

enum class CrashMode {
    WalTornFrame,
    SnapshotTempIncomplete,
    SnapshotRenamedBeforeManifest,
    ManifestTempIncomplete,
    CleanCheckpoint,
};

struct CycleFaultState {
    CrashMode mode = CrashMode::CleanCheckpoint;
    std::atomic<std::uint64_t> wal_append_calls{0};
    std::uint64_t wal_trigger_call = UINT64_MAX;
    bool stage_fired = false;
};

FaultHooks make_fault_hooks(const std::shared_ptr<CycleFaultState>& state) {
    FaultHooks hooks;
    hooks.wal_partial_prefix =
        [state](Seq sequence, std::size_t frame_size) -> std::optional<std::size_t> {
        (void)sequence;
        const std::uint64_t call = state->wal_append_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (state->mode == CrashMode::WalTornFrame && call == state->wal_trigger_call) {
            return std::max<std::size_t>(16, frame_size / 2);
        }
        return std::nullopt;
    };

    hooks.checkpoint_stage = [state](CheckpointStage stage) {
        if (state->stage_fired) {
            return;
        }
        bool fire = false;
        switch (state->mode) {
            case CrashMode::SnapshotTempIncomplete:
                fire = (stage == CheckpointStage::SnapshotTempSynced);
                break;
            case CrashMode::SnapshotRenamedBeforeManifest:
                fire = (stage == CheckpointStage::SnapshotRenamed);
                break;
            case CrashMode::ManifestTempIncomplete:
                fire = (stage == CheckpointStage::ManifestTempWritten);
                break;
            default:
                break;
        }
        if (fire) {
            state->stage_fired = true;
            throw PowerLossSimulated("injected power loss at checkpoint stage");
        }
    };
    return hooks;
}

std::uint64_t environment_integer(const char* name, std::uint64_t fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return fallback;
    }
    return std::strtoull(value, nullptr, 10);
}

const char* mode_name(CrashMode mode) {
    switch (mode) {
        case CrashMode::WalTornFrame:
            return "wal-torn";
        case CrashMode::SnapshotTempIncomplete:
            return "snapshot-temp";
        case CrashMode::SnapshotRenamedBeforeManifest:
            return "snapshot-renamed";
        case CrashMode::ManifestTempIncomplete:
            return "manifest-temp";
        case CrashMode::CleanCheckpoint:
            return "clean-checkpoint";
    }
    return "unknown";
}

} // namespace

int main() {
    const std::uint64_t cycle_count = environment_integer("PS_POWER_CYCLES", 25);
    const std::uint64_t operations_per_cycle = environment_integer("PS_POWER_OPS", 80);
    const std::string root = temporary_directory() + "/ps-power-cycle-" + std::to_string(::getpid());
    fs::remove_all(root);

    Config base_config;
    base_config.directory = root;
    base_config.wal_fsync = true;
    base_config.artifact_fsync = true;

    std::map<Key, std::optional<std::string>> expected;
    std::uint64_t total_successful_mutations = 0;
    std::uint64_t injected_crashes = 0;
    double worst_recovery_ms = 0.0;

    const std::vector<CrashMode> modes = {
        CrashMode::WalTornFrame,
        CrashMode::SnapshotTempIncomplete,
        CrashMode::SnapshotRenamedBeforeManifest,
        CrashMode::ManifestTempIncomplete,
        CrashMode::CleanCheckpoint,
    };

    for (std::uint64_t cycle = 0; cycle < cycle_count; ++cycle) {
        const CrashMode mode = modes[cycle % modes.size()];
        auto fault_state = std::make_shared<CycleFaultState>();
        fault_state->mode = mode;
        fault_state->wal_trigger_call = 12 + (cycle % 40);

        Config writer_config = base_config;
        writer_config.faults = make_fault_hooks(fault_state);

        bool crashed = false;
        bool checkpoint_attempted = false;
        try {
            auto db = PersistentSkipList::open(writer_config);

            for (std::uint64_t index = 0; index < operations_per_cycle; ++index) {
                const Key key = static_cast<Key>((cycle * 1009ULL + index * 7ULL) % 4096ULL);
                const bool delete_operation = ((cycle + index) % 11 == 0);
                const std::string value =
                    "cycle=" + std::to_string(cycle) + "&op=" + std::to_string(index) +
                    "&binary=\0" + std::string(12, static_cast<char>('Q' + (cycle % 12)));

                if (delete_operation) {
                    db->erase(key);
                    expected[key] = std::nullopt;
                } else {
                    db->put(key, value);
                    expected[key] = value;
                }
                ++total_successful_mutations;
            }

            if (mode != CrashMode::WalTornFrame) {
                checkpoint_attempted = true;
                db->checkpoint();
            }
            db->close();
        } catch (const PowerLossSimulated&) {
            crashed = true;
            ++injected_crashes;
        }

        if (crashed) {
            POWER_CHECK(fault_state->stage_fired || mode == CrashMode::WalTornFrame);
        } else if (mode != CrashMode::CleanCheckpoint && mode != CrashMode::WalTornFrame) {
            POWER_CHECK(false); // Every checkpoint fault mode must inject a crash.
        }

        Config recovery_config = base_config;
        recovery_config.faults = FaultHooks{};
        RecoveryReport report;
        {
            auto recovered = PersistentSkipList::open(recovery_config);
            report = recovered->recovery_report();
            worst_recovery_ms = std::max(worst_recovery_ms, report.recovery_milliseconds());

            std::uint64_t compared = 0;
            for (const auto& [key, expected_value] : expected) {
                const auto actual = recovered->get(key);
                if (expected_value.has_value()) {
                    POWER_CHECK(actual.has_value());
                    if (actual.has_value()) {
                        POWER_CHECK(*actual == *expected_value);
                    }
                } else {
                    POWER_CHECK(!actual.has_value());
                }
                ++compared;
            }
            POWER_CHECK(compared == expected.size());

            const std::vector<Entry> entries = recovered->entries();
            std::uint64_t expected_live = 0;
            for (const auto& [key, value] : expected) {
                if (value.has_value()) {
                    ++expected_live;
                }
            }
            POWER_CHECK(entries.size() == expected_live);
            recovered->close();
        }

        std::cout << "cycle=" << cycle << " mode=" << mode_name(mode)
                  << " crashed=" << (crashed ? "yes" : "no")
                  << " checkpoint=" << (checkpoint_attempted ? "yes" : "no")
                  << " expected_keys=" << expected.size()
                  << " snapshot_anchor=" << report.snapshot_anchor
                  << " replayed=" << report.wal_records_replayed
                  << " repaired_bytes=" << report.incomplete_bytes_removed
                  << " temp_removed=" << report.temporary_artifacts_removed
                  << " recovery_ms=" << report.recovery_milliseconds() << '\n';
    }

    // A final clean savepoint and restart must preserve the cumulative model.
    {
        Config final_config = base_config;
        final_config.faults = FaultHooks{};
        {
            auto db = PersistentSkipList::open(final_config);
            const CheckpointReport checkpoint = db->checkpoint();
            std::cout << "final checkpoint anchor=" << checkpoint.anchor_sequence
                      << " entries=" << checkpoint.live_entries
                      << " ms=" << checkpoint.checkpoint_milliseconds() << '\n';
            db->close();
        }
        {
            auto db = PersistentSkipList::open(final_config);
            const RecoveryReport& report = db->recovery_report();
            for (const auto& [key, expected_value] : expected) {
                const auto actual = db->get(key);
                if (expected_value.has_value()) {
                    POWER_CHECK(actual.has_value() && *actual == *expected_value);
                } else {
                    POWER_CHECK(!actual.has_value());
                }
            }
            POWER_CHECK(report.recovery_milliseconds() < 1000.0);
            db->close();
        }
        {
            auto db = PersistentSkipList::open(final_config);
            const RecoveryReport& report = db->recovery_report();
            POWER_CHECK(report.temporary_artifacts_removed == 0);
            POWER_CHECK(report.invalid_snapshots_removed == 0);
            db->close();
        }
    }

    fs::remove_all(root);
    std::cout << "ps_power_cycle_test: cycles=" << cycle_count
              << " successful_mutations=" << total_successful_mutations
              << " injected_crashes=" << injected_crashes
              << " worst_recovery_ms=" << worst_recovery_ms << '\n';

    if (g_failures == 0) {
        std::cout << "ps_power_cycle_test: all power-cycle state checks passed\n";
        return 0;
    }
    std::cerr << "ps_power_cycle_test: " << g_failures << " check(s) failed\n";
    return 1;
}
