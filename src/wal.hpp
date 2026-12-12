#pragma once

#include "coding.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace gpi::detail {

inline constexpr char kWalMagic[4] = {'G', 'P', 'I', 'W'};
inline constexpr std::uint16_t kWalVersion = 1;
inline constexpr std::uint8_t kFrameBatch = 1;
inline constexpr std::size_t kHeaderSize = 20;
inline constexpr std::size_t kCrcSize = 4;
inline constexpr std::uint32_t kMaxPayloadSize = 1U << 30;

class WalLog {
public:
    static std::unique_ptr<WalLog> open(const std::string& path, bool fsync_on_commit);
    ~WalLog();

    WalLog(const WalLog&) = delete;
    WalLog& operator=(const WalLog&) = delete;

    std::uint64_t appendBatch(std::string_view payload);
    void replay(const std::function<void(std::uint64_t, const std::string&)>& visitor);
    void resetAfterCheckpoint();
    void sync();
    void close();

    std::uint64_t lastSequence() const noexcept { return last_sequence_; }
    std::uint64_t nextSequence() const noexcept { return next_sequence_; }
    std::uint64_t bytes() const noexcept { return bytes_; }
    std::uint64_t frameCount() const noexcept { return frame_count_; }
    void setSequenceBase(std::uint64_t sequence) noexcept {
        last_sequence_ = sequence;
        next_sequence_ = sequence + 1;
    }

private:
    WalLog(std::string path, int fd, bool fsync_on_commit);

    void writeAll(const void* data, std::size_t size);
    bool readExact(void* data, std::size_t size);

    std::string path_;
    int fd_;
    bool fsync_on_commit_;
    std::uint64_t next_sequence_ = 1;
    std::uint64_t last_sequence_ = 0;
    std::uint64_t bytes_ = 0;
    std::uint64_t frame_count_ = 0;
    std::string frame_buffer_;
};

int acquireDirectoryLock(const std::string& directory);
void releaseDirectoryLock(int lock_fd);
void fsyncDirectory(const std::string& directory);
void createDirectoryIfNeeded(const std::string& directory, bool create);

}  // namespace gpi::detail
