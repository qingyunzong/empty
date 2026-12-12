#include "wal.hpp"

#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace segdir::detail {

std::string Wal::fileName(uint64_t seq) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "wal-%020llu",
                  static_cast<unsigned long long>(seq));
    return buf;
}

static bool hasWalPrefix(const std::string& name) {
    return name.rfind(kWalPrefix, 0) == 0;
}

static uint64_t parseSeq(const std::string& name) {
    return std::stoull(name.substr(kWalPrefix.size()));
}

// Returns the byte offset one past the last complete, valid frame.
static size_t validPrefixLen(const std::vector<uint8_t>& raw) {
    size_t pos = 0;
    while (pos + sizeof(RecordHeader) <= raw.size()) {
        RecordHeader hdr;
        std::memcpy(&hdr, raw.data() + pos, sizeof(hdr));
        if (hdr.magic != kRecordMagic) break;
        if (hdr.length > kMaxRecordPayload) break;
        const size_t frame = sizeof(RecordHeader) + hdr.length;
        if (pos + frame > raw.size()) break;
        const auto payload =
            std::span<const uint8_t>(raw.data() + pos + sizeof(hdr),
                                     hdr.length);
        if (crc32c(payload) != hdr.crc) break;
        pos += frame;
    }
    return pos;
}

static std::vector<std::string> walFiles(const std::string& dir) {
    std::vector<std::string> names;
    for (const auto& name : listFiles(dir))
        if (hasWalPrefix(name)) names.push_back(name);
    std::sort(names.begin(), names.end());
    return names;
}

void Wal::replay(const std::string& dir, const ReplayFn& fn) {
    for (const auto& name : walFiles(dir)) {
        const uint64_t seq = parseSeq(name);
        const std::vector<uint8_t> raw =
            readWholeFile(joinPath(dir, name));
        const size_t limit = validPrefixLen(raw);
        size_t pos = 0;
        while (pos < limit) {
            RecordHeader hdr;
            std::memcpy(&hdr, raw.data() + pos, sizeof(hdr));
            const auto payload =
                std::span<const uint8_t>(raw.data() + pos + sizeof(hdr),
                                         hdr.length);
            fn(seq, payload);
            pos += sizeof(RecordHeader) + hdr.length;
        }
        // Remaining bytes are a partially written, never-fsynced tail.
    }
}

uint64_t Wal::repairTornTails(const std::string& dir) {
    uint64_t highest = 0;
    for (const auto& name : walFiles(dir)) {
        const uint64_t seq = parseSeq(name);
        highest = std::max(highest, seq);
        const std::string path = joinPath(dir, name);
        const std::vector<uint8_t> raw = readWholeFile(path);
        const size_t valid = validPrefixLen(raw);
        if (valid == raw.size()) continue;
        const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0)
            throw Error(std::error_code(errno, std::generic_category()),
                        "open for repair failed: " + path);
        if (::ftruncate(fd, static_cast<off_t>(valid)) != 0) {
            const int e = errno;
            ::close(fd);
            throw Error(std::error_code(e, std::generic_category()),
                        "truncate repair failed: " + path);
        }
        if (::fsync(fd) != 0) {
            const int e = errno;
            ::close(fd);
            throw Error(std::error_code(e, std::generic_category()),
                        "fsync repair failed: " + path);
        }
        ::close(fd);
    }
    fsyncDirectory(dir);
    return highest;
}

Wal::Wal(const std::string& dir, uint64_t seq, bool sync_directory)
    : dir_(dir), sync_directory_(sync_directory) {
    openFile(seq);
}

Wal::~Wal() { close(); }

void Wal::openFile(uint64_t seq) {
    seq_ = seq;
    const std::string path = joinPath(dir_, fileName(seq));
    fd_ = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC,
                 0644);
    if (fd_ < 0)
        throw Error(std::error_code(errno, std::generic_category()),
                    "open wal failed: " + path);
    struct stat st;
    if (::fstat(fd_, &st) != 0)
        throw Error(std::error_code(errno, std::generic_category()),
                    "fstat wal failed");
    bytes_ = static_cast<uint64_t>(st.st_size);
    if (sync_directory_) fsyncDirectory(dir_);
}

void Wal::append(std::span<const uint8_t> payload) {
    if (payload.size() > kMaxRecordPayload)
        throw Error(std::make_error_code(std::errc::message_size),
                    "WAL record too large");
    RecordHeader hdr;
    hdr.magic = kRecordMagic;
    hdr.length = static_cast<uint32_t>(payload.size());
    hdr.crc = crc32c(payload);

    uint8_t frame[sizeof(RecordHeader)];
    std::memcpy(frame, &hdr, sizeof(hdr));
    writeAll(fd_, std::span<const uint8_t>(frame, sizeof(frame)));
    if (!payload.empty()) writeAll(fd_, payload);
    bytes_ += sizeof(RecordHeader) + payload.size();
}

void Wal::flush(bool sync) {
    if (fd_ < 0) return;
    if (sync && ::fsync(fd_) != 0)
        throw Error(std::error_code(errno, std::generic_category()),
                    "fsync wal failed");
}

void Wal::rotate(uint64_t new_seq) {
    close();
    openFile(new_seq);
}

void Wal::close() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

} // namespace segdir::detail
