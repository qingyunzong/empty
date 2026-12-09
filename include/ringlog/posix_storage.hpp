#pragma once

#include "ringlog/storage.hpp"

#include <filesystem>

namespace ringlog {

class PosixStorage final : public IStorage {
public:
    PosixStorage(const std::filesystem::path& path, std::uint64_t capacity, bool create);
    ~PosixStorage() override;

    PosixStorage(const PosixStorage&) = delete;
    PosixStorage& operator=(const PosixStorage&) = delete;

    std::uint64_t size() const override;
    void read_at(std::uint64_t offset, void* destination, std::uint64_t length) const override;
    void write_at(std::uint64_t offset, const void* source, std::uint64_t length) override;
    void sync() override;

private:
    int fd_;
    std::uint64_t size_;
};

StorageFactory make_posix_storage_factory(const std::filesystem::path& directory);

} // namespace ringlog
