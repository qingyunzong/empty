#include "manifest_kernel/recovery.hpp"

#include <algorithm>
#include <optional>

#include "manifest_kernel/crc32.hpp"
#include "manifest_kernel/error.hpp"
#include "manifest_kernel/fs.hpp"

namespace mk {

namespace {

struct Candidate {
    RecoveredManifest recovered;
    int pointer_priority = 3;
};

void add_pointer_candidate(const PointerStore& pointers,
                          const std::optional<PointerRecord>& record,
                          RecoveredManifest::Source source,
                          int priority,
                          std::vector<Candidate>& candidates,
                          std::vector<std::string>& warnings) {
    (void)pointers;
    if (!record.has_value()) return;

    const PointerRecord& pointer = *record;
    const std::filesystem::path manifest_path =
        pointers.root() / pointer.manifest_name;
    if (!fsutil::exists(manifest_path)) {
        warnings.push_back("pointer target missing: " + pointer.manifest_name);
        return;
    }

    Bytes bytes;
    try {
        bytes = fsutil::read_file(manifest_path);
    } catch (const ManifestError& error) {
        warnings.push_back("cannot read pointer target " + pointer.manifest_name + ": " + error.what());
        return;
    }

    if (pointer.manifest_size > bytes.size()) {
        warnings.push_back("pointer base length exceeds manifest size: " + pointer.manifest_name);
        return;
    }
    const std::span<const std::uint8_t> base_prefix(bytes.data(), pointer.manifest_size);
    if (crc32_ieee(base_prefix) != pointer.manifest_crc32) {
        warnings.push_back("pointer base checksum mismatch: " + pointer.manifest_name);
        return;
    }

    ManifestCodec::DecodeResult decoded;
    try {
        decoded = ManifestCodec::decode(bytes);
    } catch (const ManifestError& error) {
        warnings.push_back("manifest decode failed for " + pointer.manifest_name + ": " + error.what());
        return;
    }

    if (decoded.state.generation != pointer.generation) {
        warnings.push_back("pointer generation mismatch: " + pointer.manifest_name);
        return;
    }

    Candidate candidate;
    candidate.pointer_priority = priority;
    candidate.recovered.pointer = pointer;
    candidate.recovered.path = manifest_path;
    candidate.recovered.state = std::move(decoded.state);
    candidate.recovered.file_crc32 = crc32_ieee(bytes);
    candidate.recovered.source = source;
    candidates.push_back(std::move(candidate));
}

void add_scan_candidate(const std::filesystem::path& manifest_path,
                        std::vector<Candidate>& candidates,
                        std::vector<std::string>& warnings) {
    Bytes bytes;
    try {
        bytes = fsutil::read_file(manifest_path);
    } catch (const ManifestError& error) {
        warnings.push_back("cannot scan manifest " + manifest_path.string() + ": " + error.what());
        return;
    }

    const auto header = ManifestCodec::peek_header(bytes);
    if (!header.has_value()) {
        warnings.push_back("invalid manifest header: " + manifest_path.filename().string());
        return;
    }

    ManifestCodec::DecodeResult decoded;
    try {
        decoded = ManifestCodec::decode(bytes);
    } catch (const ManifestError& error) {
        warnings.push_back("scan decode failed for " + manifest_path.filename().string() +
                            ": " + error.what());
        return;
    }

    Candidate candidate;
    candidate.pointer_priority = 2;
    candidate.recovered.path = manifest_path;
    candidate.recovered.state = std::move(decoded.state);
    candidate.recovered.file_crc32 = crc32_ieee(bytes);
    candidate.recovered.source = RecoveredManifest::Source::ManifestScan;
    candidate.recovered.pointer.role = "scan";
    candidate.recovered.pointer.slot = 99;
    candidate.recovered.pointer.generation = candidate.recovered.state.generation;
    candidate.recovered.pointer.manifest_name = manifest_path.filename().string();
    candidate.recovered.pointer.manifest_size = bytes.size();
    candidate.recovered.pointer.manifest_crc32 = candidate.recovered.file_crc32;
    candidate.recovered.pointer.sequence = candidate.recovered.state.sequence;
    candidates.push_back(std::move(candidate));
}

}  // namespace

ManifestRecovery::ManifestRecovery(std::filesystem::path root)
    : root_(std::move(root)), pointers_(root_) {}

std::vector<std::filesystem::path> ManifestRecovery::manifest_files() const {
    std::vector<std::filesystem::path> files;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(root_, error)) {
        if (error) break;
        std::error_code status_error;
        if (!entry.is_regular_file(status_error)) continue;
        std::uint64_t generation = 0;
        if (ManifestCodec::is_manifest_file_name(entry.path().filename().string(), &generation)) {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) {
        std::uint64_t left_generation = 0;
        std::uint64_t right_generation = 0;
        ManifestCodec::is_manifest_file_name(left.filename().string(), &left_generation);
        ManifestCodec::is_manifest_file_name(right.filename().string(), &right_generation);
        return left_generation < right_generation;
    });
    return files;
}

std::uint64_t ManifestRecovery::maximum_manifest_generation() const {
    std::uint64_t maximum = 0;
    for (const auto& path : manifest_files()) {
        std::uint64_t generation = 0;
        ManifestCodec::is_manifest_file_name(path.filename().string(), &generation);
        maximum = std::max(maximum, generation);
    }
    return maximum;
}

RecoveredManifest ManifestRecovery::recover() const {
    std::vector<std::string> warnings;
    std::vector<Candidate> candidates;

    const auto primary = pointers_.read_primary();
    const auto backup = pointers_.read_backup();
    fault_check(FaultPoint::RecoveryAfterPointerLoad, root_.string());

    add_pointer_candidate(pointers_, primary, RecoveredManifest::Source::PrimaryPointer, 0,
                          candidates, warnings);
    add_pointer_candidate(pointers_, backup, RecoveredManifest::Source::BackupPointer, 1,
                          candidates, warnings);

    for (const auto& path : manifest_files()) {
        add_scan_candidate(path, candidates, warnings);
    }

    if (candidates.empty()) {
        throw ManifestError(ErrorCode::NoValidManifest,
                            "no valid manifest or pointer under " + root_.string());
    }

    const Candidate* best = &candidates.front();
    for (const Candidate& candidate : candidates) {
        if (candidate.recovered.state.generation > best->recovered.state.generation) {
            best = &candidate;
        } else if (candidate.recovered.state.generation == best->recovered.state.generation &&
                   candidate.pointer_priority < best->pointer_priority) {
            best = &candidate;
        }
    }

    RecoveredManifest result = std::move(best->recovered);
    result.warnings = std::move(warnings);
    fault_check(FaultPoint::RecoveryAfterManifestDecode, result.path.string());
    return result;
}

}  // namespace mk
