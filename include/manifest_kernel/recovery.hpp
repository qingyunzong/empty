#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "manifest_kernel/manifest.hpp"
#include "manifest_kernel/pointer.hpp"

namespace mk {

struct RecoveredManifest {
    PointerRecord pointer;
    std::filesystem::path path;
    ManifestState state;
    std::uint32_t file_crc32 = 0;
    enum class Source { PrimaryPointer, BackupPointer, ManifestScan } source = Source::ManifestScan;
    std::vector<std::string> warnings;
};

class ManifestRecovery {
public:
    explicit ManifestRecovery(std::filesystem::path root);

    RecoveredManifest recover() const;
    std::vector<std::filesystem::path> manifest_files() const;
    std::uint64_t maximum_manifest_generation() const;

private:
    std::filesystem::path root_;
    PointerStore pointers_;
};

}  // namespace mk
