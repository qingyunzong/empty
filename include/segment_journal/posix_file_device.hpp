#pragma once

#include <cstdint>
#include <span>
#include <string>

#include <unistd.h>

#include <fcntl.h>
#include <sys/stat.h>

#include "segment_journal/block_device.hpp"
#include "segment_journal/types.hpp"

namespace sj {

// 基于普通文件的块设备适配：pread/pwrite 定位原子、fsync 提供持久化屏障、
// ftruncate 实现尾部截断。嵌入到真实平台时可替换为裸分区/NVMe 后端。
class PosixFileDevice final : public IBlockDevice {
public:
    // create=true 时新建并扩容到 capacity；否则打开既有文件。
    PosixFileDevice(const std::string& path, uint64_t capacity, bool create)
        : capacity_(capacity) {
        const int flags = create ? (O_RDWR | O_CREAT | O_TRUNC)
                                 : (O_RDWR);
        fd_ = ::open(path.c_str(), flags, 0600);
        if (fd_ < 0) {
            throw JournalError("failed to open journal file");
        }
        if (create && ::ftruncate(fd_, static_cast<off_t>(capacity)) != 0) {
            ::close(fd_);
            throw JournalError("failed to size journal file");
        }
        struct stat st {};
        if (::fstat(fd_, &st) != 0 ||
            static_cast<uint64_t>(st.st_size) != capacity) {
            ::close(fd_);
            throw JournalError("journal file size mismatch");
        }
    }

    ~PosixFileDevice() override {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    PosixFileDevice(const PosixFileDevice&) = delete;
    PosixFileDevice& operator=(const PosixFileDevice&) = delete;

    uint64_t capacity() const override { return capacity_; }

    void pwrite(uint64_t offset,
                std::span<const uint8_t> data) override {
        size_t written = 0;
        while (written < data.size()) {
            ssize_t n = ::pwrite(fd_, data.data() + written,
                                 data.size() - written,
                                 static_cast<off_t>(offset + written));
            if (n <= 0) {
                throw JournalError("pwrite failed");
            }
            written += static_cast<size_t>(n);
        }
    }

    void pread(uint64_t offset, std::span<uint8_t> out) override {
        size_t read_total = 0;
        while (read_total < out.size()) {
            ssize_t n = ::pread(fd_, out.data() + read_total,
                                out.size() - read_total,
                                static_cast<off_t>(offset + read_total));
            if (n == 0) {
                throw JournalError("unexpected EOF in pread");
            }
            if (n < 0) {
                throw JournalError("pread failed");
            }
            read_total += static_cast<size_t>(n);
        }
    }

    void fsync() override {
        if (::fsync(fd_) != 0) {
            throw JournalError("fsync failed");
        }
    }

    void truncate(uint64_t offset) override {
        if (::ftruncate(fd_, static_cast<off_t>(offset)) != 0 ||
            ::ftruncate(fd_, static_cast<off_t>(capacity_)) != 0) {
            throw JournalError("truncate failed");
        }
        // ftruncate 扩容后空洞读为零，语义与仿真设备一致。
    }

private:
    int fd_ = -1;
    uint64_t capacity_;
};

}  // namespace sj
