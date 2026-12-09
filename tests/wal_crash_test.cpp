#include "gsb/wal_batch_kernel.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace gsb::wal;

namespace {

int failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "[FAIL] " << message << '\n';
        ++failures;
    }
}

std::filesystem::path test_root() {
    const char* root = std::getenv("GSB_WAL_TMPDIR");
    if (root == nullptr || *root == '\0') {
        root = std::getenv("TMPDIR");
    }
    std::filesystem::path root_path =
        (root != nullptr && *root != '\0')
            ? std::filesystem::path(root)
            : std::filesystem::current_path() / "build-tmp" / "wal-crash-test";
    std::error_code error;
    std::filesystem::path base = root_path / "wal-crash-test";
    std::filesystem::create_directories(base, error);
    if (error) {
        throw std::runtime_error("cannot create crash test root: " + error.message());
    }
    std::string pattern = (base / "crash-XXXXXX").string();
    std::vector<char> template_buffer(pattern.begin(), pattern.end());
    template_buffer.push_back('\0');
    if (::mkdtemp(template_buffer.data()) == nullptr) {
        throw std::runtime_error("cannot create unique crash directory: " +
                                 std::string(std::strerror(errno)));
    }
    return std::filesystem::path(template_buffer.data());
}

std::span<const std::byte> bytes(const std::string& value) {
    return std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(value.data()), value.size());
}

// Runs in a forked child. _exit() simulates a hard process crash without
// running C++ destructors or buffered-object cleanup.
[[noreturn]] void crash_child(const std::string& directory, int mode) {
    WalConfig config;
    config.directory = directory;
    config.segment_max_bytes = 128;

    SegmentWal wal(config);
    wal.open();

    if (mode == 0) {
        wal.begin_batch();
        wal.append_record(bytes("good-before-crash"));
        wal.commit_batch();

        wal.begin_batch();
        wal.append_record(bytes("half-begin"));
        wal.rotate_segment();
        wal.append_record(bytes("half-cross"));
        wal.sync();
        _exit(0);
    }

    wal.begin_batch();
    wal.append_record(bytes("cross-one"));
    wal.rotate_segment();
    wal.append_record(bytes("cross-two"));
    const WrittenBatchInfo info = wal.commit_batch();
    wal.sync();
    if (!info.crosses_segment || info.end_segment <= info.begin_segment) {
        _exit(2);
    }
    _exit(0);
}

int run_child(const std::filesystem::path& directory, int mode) {
    pid_t child = ::fork();
    if (child < 0) {
        std::cerr << "fork failed: " << std::strerror(errno) << '\n';
        return 3;
    }
    if (child == 0) {
        crash_child(directory.string(), mode);
    }

    int status = 0;
    if (::waitpid(child, &status, 0) < 0) {
        std::cerr << "waitpid failed: " << std::strerror(errno) << '\n';
        return 3;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::cerr << "crash child mode " << mode << " failed status=" << status
                  << '\n';
        return 1;
    }
    return 0;
}

std::vector<std::string> payloads(const std::filesystem::path& directory) {
    std::vector<std::string> result;
    for (const RecoveredBatch& batch : SegmentWal::recover_all(directory)) {
        for (const RecoveredRecord& record : batch.records) {
            result.emplace_back(
                reinterpret_cast<const char*>(record.payload.data()),
                record.payload.size());
        }
    }
    return result;
}

bool contains(const std::vector<std::string>& values,
              const std::string& expected) {
    for (const std::string& value : values) {
        if (value == expected) {
            return true;
        }
    }
    return false;
}

}  // namespace

int main() {
    const std::filesystem::path directory = test_root();
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    check(!error, "create crash directory");

    if (run_child(directory, 0) != 0) {
        return 1;
    }
    RecoveryReport after_half_crash = SegmentWal::recover(directory);
    check(after_half_crash.complete_batches == 1,
          "one complete batch before half-batch crash");
    check(after_half_crash.discarded_orphan_batches == 1,
          "one orphan half-batch discarded");
    check(after_half_crash.cross_segment_batches >= 1,
          "good batch crossed a segment roll");

    if (run_child(directory, 1) != 0) {
        return 1;
    }
    RecoveryReport final_report = SegmentWal::recover(directory);
    const std::vector<std::string> recovered = payloads(directory);

    check(final_report.complete_batches == 2,
          "two complete batches after restart crash child");
    check(final_report.discarded_orphan_batches == 1,
          "previous half-batch remains discarded");
    check(final_report.cross_segment_batches == 2,
          "both anchored batches crossed segment boundaries");
    check(contains(recovered, "good-before-crash"), "good payload replayed");
    check(contains(recovered, "cross-one"), "cross first payload replayed");
    check(contains(recovered, "cross-two"), "cross second payload replayed");
    check(!contains(recovered, "half-begin"), "half first payload must not replay");
    check(!contains(recovered, "half-cross"), "half second payload must not replay");

    std::cout << "crash recovery report: segments="
              << final_report.segments_scanned
              << " complete=" << final_report.complete_batches
              << " cross=" << final_report.cross_segment_batches
              << " discarded_orphans=" << final_report.discarded_orphan_batches
              << " recovered_records=" << final_report.recovered_records << '\n';

    if (failures != 0) {
        std::cerr << "wal_crash_test failed with " << failures << " checks\n";
        return 1;
    }
    std::cout << "All hard-crash recovery checks passed\n";
    return 0;
}
