#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace drbdal {

// Persistent storage backend abstraction. All offsets are byte offsets.
class IAlStorage {
public:
    virtual ~IAlStorage() = default;

    virtual void read(uint64_t offset, uint8_t* buffer, std::size_t length) = 0;
    virtual void write(uint64_t offset, const uint8_t* buffer,
                       std::size_t length) = 0;
    // Forces previously written data to durable storage where supported.
    virtual void flush() = 0;
    virtual uint64_t capacity() const = 0;
};

// In-memory backend (also used to model crash-consistent test storage).
class MemoryAlStorage : public IAlStorage {
public:
    explicit MemoryAlStorage(uint64_t capacity_bytes);

    void read(uint64_t offset, uint8_t* buffer, std::size_t length) override;
    void write(uint64_t offset, const uint8_t* buffer,
               std::size_t length) override;
    void flush() override;
    uint64_t capacity() const override;

    // Test helper: simulates a torn write by dropping the last length bytes.
    void truncateTail(uint64_t length);

private:
    std::vector<uint8_t> data_;
};

// std::fstream backed storage; flush() issues flush + OS sync semantics via
// the standard library only.
class FileAlStorage : public IAlStorage {
public:
    static FileAlStorage create(const std::string& path, uint32_t ring_slots);
    static FileAlStorage open(const std::string& path);

    FileAlStorage(FileAlStorage&&) noexcept = default;
    FileAlStorage& operator=(FileAlStorage&&) noexcept = default;
    ~FileAlStorage() override = default;

    void read(uint64_t offset, uint8_t* buffer, std::size_t length) override;
    void write(uint64_t offset, const uint8_t* buffer,
               std::size_t length) override;
    void flush() override;
    uint64_t capacity() const override;

private:
    FileAlStorage(std::fstream file, uint64_t capacity);

    std::fstream file_;
    uint64_t capacity_;
};

uint64_t alStorageSize(uint32_t ring_slots);

}  // namespace drbdal
