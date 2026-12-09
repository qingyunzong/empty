#include "manifest_kernel/pointer.hpp"

#include <cstring>
#include <limits>

#include "manifest_kernel/manifest.hpp"
#include "manifest_kernel/crc32.hpp"
#include "manifest_kernel/error.hpp"

namespace mk {

namespace {

constexpr std::size_t kPointerPrefixSize = 52;

}  // namespace

bool is_safe_manifest_name(std::string_view name) {
    if (name.empty() || name.size() > 255) return false;
    if (name == "." || name == "..") return false;
    if (name.find('/') != std::string_view::npos || name.find('\\') != std::string_view::npos) {
        return false;
    }
    if (name.find('\0') != std::string_view::npos) return false;
    return ManifestCodec::is_manifest_file_name(name);
}

Bytes encode_pointer_record(const PointerRecord& record) {
    if (!is_safe_manifest_name(record.manifest_name)) {
        throw ManifestError(ErrorCode::InvalidPointer, "unsafe manifest name in pointer record");
    }
    if (record.manifest_name.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw ManifestError(ErrorCode::InvalidPointer, "pointer manifest name too long");
    }

    Bytes result;
    result.reserve(kPointerPrefixSize + record.manifest_name.size() + 4);
    result.insert(result.end(), kPointerMagic, kPointerMagic + sizeof(kPointerMagic));
    append_u32_le(result, kPointerFormatVersion);
    append_u32_le(result, record.slot);
    append_u32_le(result, static_cast<std::uint32_t>(record.manifest_name.size()));
    append_u64_le(result, record.generation);
    append_u64_le(result, record.manifest_size);
    append_u32_le(result, record.manifest_crc32);
    append_u32_le(result, record.flags);
    append_u64_le(result, record.sequence);
    append_bytes(result, record.manifest_name.data(), record.manifest_name.size());

    const std::uint32_t record_crc = crc32_ieee(result);
    append_u32_le(result, record_crc);
    return result;
}

std::optional<PointerRecord> decode_pointer_record(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kPointerPrefixSize + 4) return std::nullopt;
    if (std::memcmp(bytes.data(), kPointerMagic, sizeof(kPointerMagic)) != 0) return std::nullopt;

    const std::uint32_t stored_crc = load_u32_le(bytes.data() + bytes.size() - 4);
    if (crc32_ieee(bytes.data(), bytes.size() - 4) != stored_crc) return std::nullopt;

    ByteReader reader(bytes);
    std::uint8_t magic[8];
    std::span<const std::uint8_t> magic_bytes;
    if (!reader.read_bytes(sizeof(magic), magic_bytes)) return std::nullopt;
    std::memcpy(magic, magic_bytes.data(), sizeof(magic));

    PointerRecord record;
    std::uint32_t version = 0;
    std::uint32_t name_length = 0;
    if (!reader.read_u32(version) || version != kPointerFormatVersion) return std::nullopt;
    if (!reader.read_u32(record.slot)) return std::nullopt;
    if (!reader.read_u32(name_length)) return std::nullopt;
    if (!reader.read_u64(record.generation)) return std::nullopt;
    if (!reader.read_u64(record.manifest_size)) return std::nullopt;
    if (!reader.read_u32(record.manifest_crc32)) return std::nullopt;
    if (!reader.read_u32(record.flags)) return std::nullopt;
    if (!reader.read_u64(record.sequence)) return std::nullopt;
    if (!reader.read_string(name_length, record.manifest_name)) return std::nullopt;

    if (reader.remaining() != 4) return std::nullopt;
    if (!is_safe_manifest_name(record.manifest_name)) return std::nullopt;
    return record;
}

PointerStore::PointerStore(std::filesystem::path root) : root_(std::move(root)) {}

std::filesystem::path PointerStore::primary_path() const {
    return root_ / "pointer.primary";
}

std::filesystem::path PointerStore::backup_path() const {
    return root_ / "pointer.backup";
}

std::optional<PointerRecord> PointerStore::read_primary() const {
    const auto path = primary_path();
    if (!fsutil::exists(path)) return std::nullopt;
    return decode_pointer_record(fsutil::read_file(path));
}

std::optional<PointerRecord> PointerStore::read_backup() const {
    const auto path = backup_path();
    if (!fsutil::exists(path)) return std::nullopt;
    return decode_pointer_record(fsutil::read_file(path));
}

void PointerStore::write_primary(const PointerRecord& record,
                                 const fsutil::AtomicWriteFaults& faults) {
    fsutil::write_file_atomic(primary_path(), encode_pointer_record(record), faults);
}

void PointerStore::write_backup(const PointerRecord& record,
                               const fsutil::AtomicWriteFaults& faults) {
    fsutil::write_file_atomic(backup_path(), encode_pointer_record(record), faults);
}

}  // namespace mk
