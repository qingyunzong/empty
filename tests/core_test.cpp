#include "ps/ps_kernel.hpp"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>

namespace fs = std::filesystem;
using namespace ps;

namespace {

int g_failures = 0;

#define PS_CHECK(condition)                                                                 \
    do {                                                                                     \
        if (!(condition)) {                                                                  \
            std::cerr << "CHECK failed: " #condition " at " << __FILE__ << ':' << __LINE__   \
                      << '\n';                                                               \
            ++g_failures;                                                                    \
        }                                                                                    \
    } while (false)

std::string test_root(const std::string& name) {
    return temporary_directory() + "/ps-core-" + name + "-" + std::to_string(::getpid());
}

void write_text_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << content;
}

} // namespace

int main() {
    // Basic upsert, binary values, deletion and snapshot/replay equivalence.
    {
        const std::string root = test_root("basic");
        fs::remove_all(root);
        Config config;
        config.directory = root;

        {
            auto db = PersistentSkipList::open(config);
            PS_CHECK(db->put(1, "alpha") == 1);
            const std::string binary_value = std::string("binary\0value", 12);
            PS_CHECK(db->put(2, binary_value) == 2);
            PS_CHECK(db->put(1, "beta") == 3);
            PS_CHECK(db->put(0, "") == 4);
            PS_CHECK(db->erase(2));

            const CheckpointReport checkpoint = db->checkpoint();
            PS_CHECK(checkpoint.anchor_sequence == 5);
            PS_CHECK(checkpoint.live_entries == 2); // keys 0 and 1
            PS_CHECK(checkpoint.snapshot_bytes > 0);
            db->close();
        }

        {
            auto db = PersistentSkipList::open(config);
            PS_CHECK(db->get(1).value_or("") == "beta");
            PS_CHECK(db->get(0).has_value());
            PS_CHECK(db->get(0)->empty());
            PS_CHECK(!db->get(2).has_value());
            const RecoveryReport& report = db->recovery_report();
            PS_CHECK(report.used_snapshot);
            PS_CHECK(report.snapshot_anchor == 5);
            PS_CHECK(report.snapshot_entries == 2);
            PS_CHECK(report.wal_records_replayed == 0);
            PS_CHECK(report.recovery_milliseconds() < 5000.0);

            PS_CHECK(db->put(1, "gamma") == 6);
            PS_CHECK(db->put(3, "three") == 7);
            const CheckpointReport second = db->checkpoint();
            PS_CHECK(second.anchor_sequence == 7);
            PS_CHECK(second.live_entries == 3);
            db->close();
        }

        {
            auto db = PersistentSkipList::open(config);
            PS_CHECK(db->get(1).value_or("") == "gamma");
            PS_CHECK(db->get(3).value_or("") == "three");
            PS_CHECK(db->get(0).has_value() && db->get(0)->empty());
            PS_CHECK(!db->get(2).has_value());
            PS_CHECK(db->recovery_report().snapshot_anchor == 7);
            db->close();
        }
        fs::remove_all(root);
    }

    // No snapshot: every WAL record is replayed and final state is equivalent.
    {
        const std::string root = test_root("wal-only");
        fs::remove_all(root);
        Config config;
        config.directory = root;
        config.wal_fsync = false;
        config.artifact_fsync = false;

        std::map<Key, std::optional<std::string>> expected;
        {
            auto db = PersistentSkipList::open(config);
            for (std::uint64_t i = 0; i < 120; ++i) {
                const Key key = i % 23;
                if (i % 7 == 0) {
                    db->erase(key);
                    expected[key] = std::nullopt;
                } else {
                    const std::string value = "value-" + std::to_string(i) + "-" + std::string(3, 'x');
                    db->put(key, value);
                    expected[key] = value;
                }
            }
            db->close();
        }

        {
            auto db = PersistentSkipList::open(config);
            const RecoveryReport& report = db->recovery_report();
            PS_CHECK(!report.used_snapshot);
            PS_CHECK(report.wal_records_replayed == 120);
            for (const auto& [key, value] : expected) {
                const auto actual = db->get(key);
                if (value.has_value()) {
                    PS_CHECK(actual.has_value() && *actual == *value);
                } else {
                    PS_CHECK(!actual.has_value());
                }
            }
            db->close();
        }
        fs::remove_all(root);
    }

    // A torn WAL frame is truncated and the preceding committed prefix survives.
    {
        const std::string root = test_root("torn-wal");
        fs::remove_all(root);
        Config fault_config;
        fault_config.directory = root;
        fault_config.wal_fsync = false;
        fault_config.artifact_fsync = false;

        struct TornState {
            bool injected = false;
        };
        auto torn_state = std::make_shared<TornState>();
        fault_config.faults.wal_partial_prefix =
            [torn_state](Seq sequence, std::size_t frame_size) -> std::optional<std::size_t> {
                if (!torn_state->injected && sequence == 11) {
                    torn_state->injected = true;
                    return frame_size / 2;
                }
                return std::nullopt;
            };

        {
            auto db = PersistentSkipList::open(fault_config);
            for (std::uint64_t i = 1; i <= 10; ++i) {
                PS_CHECK(db->put(1000 + i, "ok") == i);
            }
            bool crashed = false;
            try {
                db->put(2000, "torn-value");
            } catch (const PowerLossSimulated&) {
                crashed = true;
            }
            PS_CHECK(crashed);
            db.reset();
        }

        Config clean_config;
        clean_config.directory = root;
        clean_config.wal_fsync = false;
        clean_config.artifact_fsync = false;
        {
            auto db = PersistentSkipList::open(clean_config);
            for (std::uint64_t i = 1; i <= 10; ++i) {
                PS_CHECK(db->get(1000 + i).value_or("") == "ok");
            }
            PS_CHECK(!db->get(2000).has_value());
            PS_CHECK(db->recovery_report().incomplete_bytes_removed > 0);
            db->close();
        }
        fs::remove_all(root);
    }

    // Orphan temp/manifest and invalid snapshot nodes are removed idempotently.
    {
        const std::string root = test_root("garbage");
        fs::remove_all(root);
        Config config;
        config.directory = root;
        {
            auto db = PersistentSkipList::open(config);
            db->put(42, "survive");
            db->checkpoint();
            db->close();
        }

        write_text_file(fs::path(root) / "snapshots" / "tmp" / "orphan.snap.tmp", "partial snapshot");
        write_text_file(fs::path(root) / "snapshots" / "manifest.tmp", "partial manifest");
        write_text_file(fs::path(root) / "wal" / "wal-garbage.tmp", "partial wal");
        write_text_file(fs::path(root) / "snapshots" / "snapshot-9999999999999999999.snap", "not a snapshot");

        {
            auto db = PersistentSkipList::open(config);
            const RecoveryReport& report = db->recovery_report();
            PS_CHECK(report.temporary_artifacts_removed >= 3);
            PS_CHECK(report.invalid_snapshots_removed == 1);
            PS_CHECK(db->get(42).value_or("") == "survive");
            db->close();
        }
        {
            auto db = PersistentSkipList::open(config);
            const RecoveryReport& report = db->recovery_report();
            PS_CHECK(report.temporary_artifacts_removed == 0);
            PS_CHECK(report.invalid_snapshots_removed == 0);
            PS_CHECK(db->get(42).value_or("") == "survive");
            db->close();
        }
        fs::remove_all(root);
    }

    // Asynchronous savepoint at sequence zero still anchors and replays later WAL.
    {
        const std::string root = test_root("async-zero");
        fs::remove_all(root);
        Config config;
        config.directory = root;
        config.wal_fsync = false;
        config.artifact_fsync = false;
        {
            auto db = PersistentSkipList::open(config);
            const CheckpointReport report = db->checkpoint_async().get();
            PS_CHECK(report.anchor_sequence == 0);
            db->put(7, "after-zero");
            db->close();
        }
        {
            auto db = PersistentSkipList::open(config);
            PS_CHECK(db->get(7).value_or("") == "after-zero");
            PS_CHECK(db->recovery_report().used_snapshot);
            PS_CHECK(db->recovery_report().snapshot_anchor == 0);
            PS_CHECK(db->recovery_report().wal_records_replayed == 1);
            db->close();
        }
        fs::remove_all(root);
    }

    if (g_failures == 0) {
        std::cout << "ps_core_test: all checks passed\n";
        return 0;
    }
    std::cerr << "ps_core_test: " << g_failures << " check(s) failed\n";
    return 1;
}
