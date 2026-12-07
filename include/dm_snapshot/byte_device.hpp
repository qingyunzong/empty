#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace dmsnap {

// Abstract byte-addressable device used to simulate both the origin volume
// and the independent COW volume. The engine only depends on this interface,
// so tests can plug in memory, file-backed or fault-injecting devices.
class ByteDevice {
public:
    virtual ~ByteDevice() = default;

    virtual std::size_t size() const = 0;

    // Reads exactly length bytes. Implementations may zero-fill a short read
    // (used when a file-backed image was truncated after a simulated crash).
    virtual void readBytes(std::size_t offset, void* destination,
                           std::size_t length) = 0;

    virtual void writeBytes(std::size_t offset, const void* source,
                            std::size_t length) = 0;

    // Forces buffered writes to become durable. Default is a no-op for memory
    // devices.
    virtual void flush() {}
};

// Fixed-capacity in-RAM byte device, zero-initialized.
class MemoryByteDevice final : public ByteDevice {
public:
    explicit MemoryByteDevice(std::size_t byte_size);

    std::size_t size() const override { return data_.size(); }
    void readBytes(std::size_t offset, void* destination,
                   std::size_t length) override;
    void writeBytes(std::size_t offset, const void* source,
                    std::size_t length) override;

    std::uint8_t* data() { return data_.data(); }
    const std::uint8_t* data() const { return data_.data(); }

private:
    std::vector<std::uint8_t> data_;
};

// File-backed byte device (standard C++17 <fstream>/<filesystem> only).
// `create` makes a new file of exactly capacity_bytes (sparse, zero filled);
// `openExisting` reopens an image left by a previous run (possibly truncated).
class FileByteDevice final : public ByteDevice {
public:
    static std::unique_ptr<FileByteDevice> create(const std::string& path,
                                                  std::size_t capacity_bytes);
    static std::unique_ptr<FileByteDevice> openExisting(const std::string& path);

    ~FileByteDevice() override;

    std::size_t size() const override { return size_; }
    void readBytes(std::size_t offset, void* destination,
                   std::size_t length) override;
    void writeBytes(std::size_t offset, const void* source,
                    std::size_t length) override;
    void flush() override;
    void close();

    const std::string& path() const { return path_; }

private:
    FileByteDevice(std::string path, std::size_t capacity_bytes, bool create_new);

    std::string path_;
    std::fstream stream_;
    std::size_t size_ = 0;
};

}  // namespace dmsnap
