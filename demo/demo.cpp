// End-to-end demonstration of the lsfs log filesystem kernel:
// formats a simulated NOR device, builds a small tree with a large file,
// performs random IO against a reference array, injects power-cut truncation
// at a commit byte, remounts and verifies, and prints block-usage/leak info.

#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <vector>

#include "lsfs/block_device.hpp"
#include "lsfs/filesystem.hpp"

using namespace lsfs;

namespace {

std::vector<std::uint8_t> pattern(std::size_t n, std::uint32_t seed) {
    std::vector<std::uint8_t> out(n);
    std::uint32_t state = seed | 1u;
    for (std::size_t i = 0; i < n; ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        out[i] = static_cast<std::uint8_t>(state >> 24);
    }
    return out;
}

}  // namespace

int main() {
    constexpr std::uint32_t BS = 256;
    constexpr std::uint32_t BC = 512;
    MemoryBlockDevice device(BS, BC);

    std::printf("== lsfs demo: block=%u bytes, blocks=%u (%zu KiB image) ==\n",
                BS, BC, static_cast<std::size_t>(BS) * BC / 1024);

    const std::vector<std::uint8_t> reference = pattern(24000, 0xDEADBEEFu);
    {
        Filesystem fs(device);
        if (fs.format() != LSFS_OK) return 1;
        if (fs.mkdir("/logs") != LSFS_OK) return 1;
        if (fs.writeAll("/logs/big.bin", reference) != LSFS_OK) return 1;
        std::printf("[ok] formatted, created /logs/big.bin (%zu bytes)\n",
                    reference.size());

        std::vector<std::uint8_t> slice(512);
        std::size_t read = 0;
        if (fs.readAt("/logs/big.bin", 12345, slice.data(), slice.size(),
                      read) != LSFS_OK)
            return 1;
        bool match =
            std::equal(slice.begin(), slice.end(), reference.begin() + 12345);
        std::printf("[ok] random read @12345: %zu bytes, reference match=%s\n",
                    read, match ? "yes" : "NO");

        FsUsage usage = fs.usage();
        std::printf("[info] used blocks=%u/%u, metadata segments=%u, "
                    "files=%u, dirs=%u\n",
                    usage.usedBlocks, usage.blockCount,
                    usage.metadataPairSegments, usage.fileCount,
                    usage.directoryCount);
    }

    // Inject a power cut at byte 17 of a /logs/new.log creation commit.
    {
        FaultBlockDevice fault(device);
        fault.armSingleCallPrefix(17);
        Filesystem fs(fault);
        if (fs.mount() != LSFS_OK) return 1;
        bool lost = false;
        try {
            int rc = fs.createFile("/logs/new.log");
            (void)rc;
        } catch (const PowerLoss&) {
            lost = true;
        }
        std::printf("[fault] injected truncation, power-loss observed=%s\n",
                    lost ? "yes" : "no");
    }

    // Remount on the raw device and verify the tree and the large file.
    {
        Filesystem fs(device);
        if (fs.mount() != LSFS_OK) return 1;
        std::vector<DirEntryInfo> logs;
        if (fs.listDir("/logs", logs) != LSFS_OK) return 1;
        std::printf("[recover] /logs entries after crash:");
        for (const auto& entry : logs)
            std::printf(" %s(%s)", entry.name.c_str(),
                        entry.kind == KIND_DIRECTORY ? "dir" : "file");
        std::printf("\n");

        std::vector<std::uint8_t> actual;
        if (fs.readAll("/logs/big.bin", actual) != LSFS_OK) return 1;
        std::printf("[recover] big.bin %zu bytes, reference intact=%s\n",
                    actual.size(), actual == reference ? "yes" : "NO");

        std::string report;
        int rc = fs.checkConsistency(&report);
        std::printf("[fsck] %s (%s)\n", rc == LSFS_OK ? "consistent" : "ERROR",
                    report.c_str());
        if (rc != LSFS_OK || actual != reference) return 1;
    }

    std::printf("== demo completed successfully ==\n");
    return 0;
}
