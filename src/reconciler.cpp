#include "manifest_kernel/reconciler.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <set>
#include <unordered_set>

#include "manifest_kernel/error.hpp"
#include "manifest_kernel/fs.hpp"

namespace mk {

namespace {

std::string normalize_relative_name(const std::string& name) {
    std::filesystem::path path(name);
    if (path.is_absolute()) return {};
    const std::filesystem::path normalized = path.lexically_normal();
    const std::string value = normalized.generic_string();
    if (value.rfind("../", 0) == 0 || value == "..") return {};
    return value;
}

std::string to_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
    return value;
}

bool has_any_extension(const std::string& filename, const std::vector<std::string>& extensions) {
    const std::string lower_name = to_lower(filename);
    for (const std::string& extension : extensions) {
        if (lower_name.size() >= extension.size() &&
            lower_name.compare(lower_name.size() - extension.size(), extension.size(),
                               to_lower(extension)) == 0) {
            return true;
        }
    }
    return false;
}

bool is_temporary_name(const std::string& filename) {
    return filename.find(".tmp") != std::string::npos ||
           filename.find(".partial") != std::string::npos ||
           filename.ends_with(".temp");
}

bool is_protected_metadata(const std::string& filename,
                           const ReconcileOptions& options) {
    if (filename == "pointer.primary" || filename == "pointer.backup") return true;
    if (filename.starts_with("pointer.")) return true;
    if (filename.starts_with("manifest-")) return true;
    for (const std::string& name : options.protected_file_names) {
        if (filename == name) return true;
    }
    for (const std::string& prefix : options.protected_prefixes) {
        if (filename.starts_with(prefix)) return true;
    }
    return false;
}

std::uint64_t unix_ns_now() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

}  // namespace

ReconcileReport reconcile_orphan_files(const std::filesystem::path& root,
                                       const ManifestState& state,
                                       const ReconcileOptions& options) {
    ReconcileReport report;
    std::unordered_set<std::string> referenced;
    referenced.reserve(state.entries.size() * 2 + 1);
    for (const ManifestEntry& entry : state.entries) {
        const std::string normalized = normalize_relative_name(entry.name);
        if (!normalized.empty()) referenced.insert(normalized);
    }

    for (const std::string& name : referenced) {
        if (!fsutil::exists(root / name)) {
            report.missing_referenced_files++;
            report.missing_paths.push_back(name);
        } else {
            report.referenced_files_present++;
        }
    }

    std::vector<std::filesystem::path> orphan_targets;
    std::vector<std::filesystem::path> temporary_targets;
    std::set<std::filesystem::path> parent_directories;

    std::error_code iterator_error;
    std::filesystem::recursive_directory_iterator iterator(
        root, std::filesystem::directory_options::none, iterator_error);
    if (iterator_error) {
        throw ManifestError(ErrorCode::Io,
                            "cannot enumerate reconciliation root " + root.string() + ": " +
                                iterator_error.message());
    }
    const std::filesystem::recursive_directory_iterator end;

    for (; iterator != end; iterator.increment(iterator_error)) {
        if (iterator_error) {
            report.warnings.push_back("directory iteration error: " + iterator_error.message());
            iterator_error.clear();
            continue;
        }

        const std::filesystem::directory_entry& entry = *iterator;
        std::error_code status_error;
        const std::filesystem::file_status status = entry.symlink_status(status_error);
        if (status_error || !std::filesystem::is_regular_file(status)) continue;

        const std::filesystem::path relative = std::filesystem::relative(entry.path(), root,
                                                                        status_error);
        if (status_error) continue;
        const std::string relative_name = relative.generic_string();
        const std::string filename = entry.path().filename().string();
        ++report.regular_files_scanned;

        if (is_protected_metadata(filename, options)) continue;
        if (referenced.contains(relative_name)) continue;

        const bool temporary = is_temporary_name(filename);
        const bool managed_data =
            options.scan_all_regular_files || temporary ||
            has_any_extension(filename, options.data_extensions) ||
            relative_name.rfind("data/", 0) == 0 || filename.starts_with("data-");
        if (!managed_data) continue;

        const std::uintmax_t size = fsutil::file_size(entry.path());
        report.bytes_reclaimed += size;
        if (temporary) {
            report.temporary_files_removed++;
            temporary_targets.push_back(entry.path());
            report.candidate_paths.push_back(relative_name);
        } else {
            report.orphan_files_removed++;
            orphan_targets.push_back(entry.path());
            report.candidate_paths.push_back(relative_name);
        }
    }

    std::vector<std::filesystem::path> all_targets;
    all_targets.insert(all_targets.end(), temporary_targets.begin(), temporary_targets.end());
    if (options.remove_unreferenced_managed_files) {
        all_targets.insert(all_targets.end(), orphan_targets.begin(), orphan_targets.end());
    } else {
        report.orphan_files_removed = 0;
    }

    if (options.dry_run) {
        report.orphan_files_removed = orphan_targets.size();
        report.temporary_files_removed = temporary_targets.size();
        return report;
    }

    if (!all_targets.empty()) {
        fault_check(FaultPoint::BeforeOrphanDelete, root.string());
        for (const std::filesystem::path& target : all_targets) {
            std::error_code remove_error;
            std::filesystem::remove(target, remove_error);
            if (remove_error) {
                throw ManifestError(ErrorCode::Io,
                                    "failed to remove orphan file " + target.string() + ": " +
                                        remove_error.message());
            }
            report.removed_paths.push_back(
                std::filesystem::relative(target, root).generic_string());
            parent_directories.insert(target.parent_path());
        }
        for (const std::filesystem::path& parent : parent_directories) {
            fsutil::fsync_directory(parent.empty() ? root : parent);
        }
        fault_check(FaultPoint::AfterOrphanDelete, root.string());
    }

    if (options.write_audit_log && (!report.removed_paths.empty() ||
                                   !report.missing_paths.empty())) {
        std::string audit = "{\"event\":\"orphan_reconcile\",\"generation\":" +
                            std::to_string(state.generation) + ",\"removed_files\":" +
                            std::to_string(report.removed_paths.size()) +
                            ",\"reclaimed_bytes\":" + std::to_string(report.bytes_reclaimed) +
                            ",\"missing_referenced\":" +
                            std::to_string(report.missing_paths.size()) +
                            ",\"time_unix_ns\":" + std::to_string(unix_ns_now()) + "}\n";
        fsutil::append_file_durable(root / "reconcile.log",
                                    std::span<const std::uint8_t>(
                                        reinterpret_cast<const std::uint8_t*>(audit.data()),
                                        audit.size()));
        fsutil::fsync_directory(root);
    }

    return report;
}

}  // namespace mk
