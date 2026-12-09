#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

namespace ps {

class File {
public:
    File() = default;
    explicit File(int fd) : fd_(fd) {}
    ~File();

    File(const File&) = delete;
    File& operator=(const File&) = delete;

    File(File&& other) noexcept;
    File& operator=(File&& other) noexcept;

    static File open_read(const std::filesystem::path& path);
    static File open_read_write(const std::filesystem::path& path);
    static File open_write_create(const std::filesystem::path& path);
    static File open_append_create(const std::filesystem::path& path);

    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    std::size_t write_some(std::span<const std::uint8_t> bytes);
    void write_all(std::span<const std::uint8_t> bytes);
    std::size_t read_some(std::span<std::uint8_t> bytes);
    void read_exact(std::span<std::uint8_t> bytes);
    std::size_t pread_some(std::span<std::uint8_t> bytes, std::uint64_t offset) const;
    void pread_exact(std::span<std::uint8_t> bytes, std::uint64_t offset) const;

    [[nodiscard]] std::uint64_t size() const;
    void truncate(std::uint64_t size) const;
    void fsync() const;
    void close();

private:
    int fd_ = -1;
};

void ensure_directory(const std::filesystem::path& path);
void fsync_directory(const std::filesystem::path& path);
void rename_atomic(const std::filesystem::path& source, const std::filesystem::path& target);
void remove_path_if_exists(const std::filesystem::path& path);

std::string temporary_directory();

} // namespace ps
