#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "manifest_kernel/manifest.hpp"

namespace mk {

struct ReconcileOptions {
    bool dry_run = false;
    bool remove_temporary_files = true;
    bool remove_unreferenced_managed_files = true;
    bool write_audit_log = true;
    bool scan_all_regular_files = false;
    std::vector<std::string> data_extensions = {
        ".sst", ".ldb", ".db", ".dat", ".data", ".tbl"};
    std::vector<std::string> protected_file_names = {"reconcile.log"};
    std::vector<std::string> protected_prefixes = {"reconcile-audit-"};
};

struct ReconcileReport {
    std::size_t regular_files_scanned = 0;
    std::size_t referenced_files_present = 0;
    std::size_t orphan_files_removed = 0;
    std::size_t temporary_files_removed = 0;
    std::size_t missing_referenced_files = 0;
    std::uintmax_t bytes_reclaimed = 0;
    std::vector<std::string> removed_paths;
    std::vector<std::string> candidate_paths;
    std::vector<std::string> missing_paths;
    std::vector<std::string> warnings;
};

ReconcileReport reconcile_orphan_files(const std::filesystem::path& root,
                                     const ManifestState& state,
                                     const ReconcileOptions& options = {});

}  // namespace mk
