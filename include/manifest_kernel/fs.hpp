#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

#include "manifest_kernel/binary.hpp"
#include "manifest_kernel/fault.hpp"

namespace mk::fsutil {

struct AtomicWriteFaults {
    FaultPoint after_temp_fsynced = FaultPoint::None;
    FaultPoint before_rename = FaultPoint::None;
    FaultPoint after_rename = FaultPoint::None;
    FaultPoint after_directory_fsync = FaultPoint::None;
};

Bytes read_file(const std::filesystem::path& path);
void write_file_atomic(const std::filesystem::path& target,
                       std::span<const std::uint8_t> data,
                       const AtomicWriteFaults& faults = {});
void append_file_durable(const std::filesystem::path& path,
                         std::span<const std::uint8_t> data);
void fsync_file(const std::filesystem::path& path);
void fsync_directory(const std::filesystem::path& directory);
void remove_file_durable(const std::filesystem::path& path,
                         FaultPoint before_remove = FaultPoint::None,
                         FaultPoint after_remove = FaultPoint::None);
bool exists(const std::filesystem::path& path);
std::uintmax_t file_size(const std::filesystem::path& path);

}  // namespace mk::fsutil
