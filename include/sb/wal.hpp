#pragma once

#include "sb/wal_codec.hpp"

#include <condition_variable>
#include <cerrno>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <system_error>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>
#else
#include <fstream>
#endif

namespace sb {

class IWalSink {
public:
    virtual ~IWalSink() = default;

    virtual void write_all(std::span<const std::uint8_t> bytes) = 0;
    virtual void flush() = 0;
    virtual void sync() = 0;
};

class MemoryWalSink final : public IWalSink {
public:
    void write_all(std::span<const std::uint8_t> bytes) override {
        buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
    }

    void flush() override {}
    void sync() override {}

    const std::vector<std::uint8_t>& bytes() const noexcept {
        return buffer_;
    }

    std::vector<std::uint8_t> take_bytes() && {
        return std::move(buffer_);
    }

private:
    std::vector<std::uint8_t> buffer_;
};

#if defined(__unix__) || defined(__APPLE__)
class FileWalSink final : public IWalSink {
public:
    explicit FileWalSink(const std::filesystem::path& path) {
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
        if (fd_ < 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "failed to open WAL file");
        }
    }

    ~FileWalSink() override {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    FileWalSink(const FileWalSink&) = delete;
    FileWalSink& operator=(const FileWalSink&) = delete;

    void write_all(std::span<const std::uint8_t> bytes) override {
        const auto* pointer = bytes.data();
        std::size_t remaining = bytes.size();

        while (remaining > 0) {
            const ssize_t written = ::write(fd_, pointer, remaining);
            if (written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw std::system_error(errno, std::generic_category(),
                                        "failed to write WAL frame");
            }
            pointer += static_cast<std::size_t>(written);
            remaining -= static_cast<std::size_t>(written);
        }
    }

    void flush() override {}

    void sync() override {
        if (::fsync(fd_) != 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "failed to fsync WAL file");
        }
    }

    int native_handle() const noexcept {
        return fd_;
    }

private:
    int fd_ = -1;
};
#else
class FileWalSink final : public IWalSink {
public:
    explicit FileWalSink(const std::filesystem::path& path)
        : output_(path, std::ios::binary | std::ios::out | std::ios::app) {
        if (!output_) {
            throw std::system_error(errno, std::generic_category(),
                                    "failed to open WAL file");
        }
    }

    void write_all(std::span<const std::uint8_t> bytes) override {
        output_.write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
        if (!output_) {
            throw std::runtime_error("failed to write WAL frame");
        }
    }

    void flush() override {
        output_.flush();
    }

    void sync() override {
        output_.flush();
    }

private:
    std::ofstream output_;
};
#endif

class WalLog {
public:
    struct AppendResult {
        Sequence sequence;
        std::uint64_t offset;
        std::uint64_t frame_bytes;
    };

    explicit WalLog(std::unique_ptr<IWalSink> sink) : sink_(std::move(sink)) {}

    static WalLog open_file(const std::filesystem::path& path) {
        return WalLog(std::make_unique<FileWalSink>(path));
    }

    AppendResult append(const WalRecord& record, bool sync = false) {
        std::vector<std::uint8_t> frame = encode_wal_frame(record);

        std::lock_guard lock(write_mutex_);
        sink_->write_all(frame);
        if (sync) {
            sink_->sync();
        }

        const AppendResult result{record.sequence, byte_offset_, frame.size()};
        byte_offset_ += frame.size();
        ++frames_written_;
        return result;
    }

    void sync() {
        std::lock_guard lock(write_mutex_);
        sink_->sync();
    }

    std::uint64_t bytes_written() const {
        std::lock_guard lock(write_mutex_);
        return byte_offset_;
    }

    std::uint64_t frames_written() const {
        std::lock_guard lock(write_mutex_);
        return frames_written_;
    }

private:
    mutable std::mutex write_mutex_;
    std::unique_ptr<IWalSink> sink_;
    std::uint64_t byte_offset_ = 0;
    std::uint64_t frames_written_ = 0;
};

class OrderedWalLog {
public:
    struct AppendResult {
        Sequence sequence;
        std::uint64_t offset;
        std::uint64_t frame_bytes;
    };

    explicit OrderedWalLog(std::unique_ptr<IWalSink> sink,
                           Sequence initial_next = kFirstSequence)
        : sink_(std::move(sink)),
          next_expected_(initial_next),
          appended_through_(initial_next - kFirstSequence) {}

    static OrderedWalLog open_file(const std::filesystem::path& path,
                                   Sequence initial_next = kFirstSequence) {
        return OrderedWalLog(std::make_unique<FileWalSink>(path), initial_next);
    }

    AppendResult append(const WalRecord& record, bool sync = false) {
        if (record.sequence == 0) {
            throw std::invalid_argument("WAL sequence must be positive");
        }

        std::vector<std::uint8_t> frame = encode_wal_frame(record);

        std::unique_lock lock(mutex_);
        pending_.emplace(record.sequence,
                         PendingFrame{std::move(frame), sync, 0});
        drain_locked();

        cv_.wait(lock, [&] {
            return appended_through_ >= record.sequence;
        });

        auto completed = completed_.find(record.sequence);
        if (completed == completed_.end()) {
            throw std::runtime_error("ordered WAL coordinator lost sequence result");
        }

        AppendResult result = completed->second;
        completed_.erase(completed);
        return result;
    }

    void sync() {
        std::lock_guard lock(mutex_);
        sink_->sync();
    }

    std::uint64_t bytes_written() const {
        std::lock_guard lock(mutex_);
        return byte_offset_;
    }

    Sequence appended_through() const {
        std::lock_guard lock(mutex_);
        return appended_through_;
    }

    std::size_t pending_count() const {
        std::lock_guard lock(mutex_);
        return pending_.size();
    }

private:
    struct PendingFrame {
        std::vector<std::uint8_t> frame;
        bool sync_requested;
        std::uint64_t offset;
    };

    void drain_locked() {
        bool sync_needed = false;

        while (true) {
            auto it = pending_.find(next_expected_);
            if (it == pending_.end()) {
                break;
            }

            PendingFrame& pending_frame = it->second;
            const std::uint64_t offset = byte_offset_;
            sink_->write_all(pending_frame.frame);
            if (pending_frame.sync_requested) {
                sync_needed = true;
            }

            completed_.emplace(next_expected_,
                               AppendResult{next_expected_, offset,
                                            pending_frame.frame.size()});
            byte_offset_ += pending_frame.frame.size();
            appended_through_ = next_expected_;
            ++next_expected_;
            pending_.erase(it);
        }

        if (sync_needed) {
            sink_->sync();
        }
        cv_.notify_all();
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::unique_ptr<IWalSink> sink_;
    std::map<Sequence, PendingFrame> pending_;
    std::map<Sequence, AppendResult> completed_;
    Sequence next_expected_;
    Sequence appended_through_;
    std::uint64_t byte_offset_ = 0;
};

} // namespace sb
