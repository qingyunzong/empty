#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

#include "manifest_kernel/binary.hpp"
#include "manifest_kernel/fs.hpp"

namespace mk {

inline constexpr char kPointerMagic[8] = {'M', 'K', '_', 'P', 'T', 'R', '0', '1'};
inline constexpr std::uint32_t kPointerFormatVersion = 1;

struct PointerRecord {
    std::string role;
    std::uint32_t slot = 0;
    std::uint64_t generation = 0;
    std::string manifest_name;
    std::uint64_t manifest_size = 0;
    std::uint32_t manifest_crc32 = 0;
    std::uint64_t sequence = 0;
    std::uint32_t flags = 0;
};

Bytes encode_pointer_record(const PointerRecord& record);
std::optional<PointerRecord> decode_pointer_record(std::span<const std::uint8_t> bytes);
bool is_safe_manifest_name(std::string_view name);

class PointerStore {
public:
    explicit PointerStore(std::filesystem::path root);

    const std::filesystem::path& root() const noexcept { return root_; }
    std::filesystem::path primary_path() const;
    std::filesystem::path backup_path() const;

    std::optional<PointerRecord> read_primary() const;
    std::optional<PointerRecord> read_backup() const;

    void write_primary(const PointerRecord& record,
                       const fsutil::AtomicWriteFaults& faults = {});
    void write_backup(const PointerRecord& record,
                      const fsutil::AtomicWriteFaults& faults = {});

private:
    std::filesystem::path root_;
};

}  // namespace mk
