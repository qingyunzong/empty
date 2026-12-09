#pragma once

#include <cstddef>
#include <filesystem>
#include <span>
#include <vector>

namespace lve::file_util {

void ensure_directory(const std::filesystem::path& directory);
void write_all(int file_descriptor, const void* data, std::size_t size);
void write_all(int file_descriptor, std::span<const std::byte> data);
void fsync_fd(int file_descriptor);
void fsync_directory(const std::filesystem::path& directory);
std::vector<std::byte> read_all(const std::filesystem::path& path);
void write_atomic(const std::filesystem::path& target, std::span<const std::byte> data);

}  // namespace lve::file_util
