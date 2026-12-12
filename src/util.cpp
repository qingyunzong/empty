#include "segdir_internal.hpp"

#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(__i386__)
#include <nmmintrin.h>
#endif

namespace segdir::detail {

std::vector<uint8_t> SegmentState::bitmapBytes() const {
    std::vector<uint8_t> out(word_count * sizeof(uint64_t));
    for (size_t i = 0; i < word_count; ++i) {
        uint64_t v = words[i].load(std::memory_order_relaxed);
        std::memcpy(out.data() + i * sizeof(uint64_t), &v, sizeof(v));
    }
    return out;
}

void SegmentState::loadBitmap(std::span<const uint8_t> bytes) {
    const size_t n = std::min(word_count, bytes.size() / sizeof(uint64_t));
    uint64_t total = 0;
    for (size_t i = 0; i < n; ++i) {
        uint64_t v;
        std::memcpy(&v, bytes.data() + i * sizeof(uint64_t), sizeof(v));
        words[i].store(v, std::memory_order_relaxed);
        total += static_cast<uint64_t>(__builtin_popcountll(v));
    }
    deleted.store(total, std::memory_order_relaxed);
}

// ---------- CRC32C ----------

namespace {

uint32_t crc32c_table[256];

void initTable() {
    constexpr uint32_t kPoly = 0x82f63b78u;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ (kPoly & (uint32_t(0) - (crc & 1u)));
        crc32c_table[i] = crc;
    }
}

const bool kTableReady = [] {
    initTable();
    return true;
}();

uint32_t crc32c_sw(const uint8_t* p, size_t n, uint32_t crc) {
    (void)kTableReady;
    crc = ~crc;
    while (n--)
        crc = crc32c_table[(crc ^ *p++) & 0xffu] ^ (crc >> 8);
    return ~crc;
}

#if defined(__x86_64__) || defined(__i386__)
__attribute__((target("sse4.2")))
uint32_t crc32c_hw(const uint8_t* p, size_t n, uint32_t crc) {
    crc = ~crc;
    while (n >= 8) {
        uint64_t v;
        std::memcpy(&v, p, sizeof(v));
        crc = static_cast<uint32_t>(_mm_crc32_u64(crc, v));
        p += 8;
        n -= 8;
    }
    if (n >= 4) {
        uint32_t v;
        std::memcpy(&v, p, sizeof(v));
        crc = _mm_crc32_u32(crc, v);
        p += 4;
        n -= 4;
    }
    while (n--)
        crc = _mm_crc32_u8(crc, *p++);
    return ~crc;
}
#endif

} // namespace

uint32_t crc32c(std::span<const uint8_t> data, uint32_t seed) noexcept {
#if defined(__x86_64__) || defined(__i386__)
    static const bool has_sse42 = __builtin_cpu_supports("sse4.2");
    if (has_sse42)
        return crc32c_hw(data.data(), data.size(), seed);
#endif
    return crc32c_sw(data.data(), data.size(), seed);
}

// ---------- filesystem ----------

std::string joinPath(std::string_view dir, std::string_view name) {
    std::string out(dir);
    if (!out.empty() && out.back() != '/') out.push_back('/');
    out.append(name);
    return out;
}

void fsyncPath(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        throw Error(std::error_code(errno, std::generic_category()),
                    "open for fsync failed: " + path);
    if (::fsync(fd) != 0) {
        const int e = errno;
        ::close(fd);
        throw Error(std::error_code(e, std::generic_category()),
                    "fsync failed: " + path);
    }
    ::close(fd);
}

void fsyncDirectory(const std::string& dir) {
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        throw Error(std::error_code(errno, std::generic_category()),
                    "open directory failed: " + dir);
    if (::fsync(fd) != 0) {
        const int e = errno;
        ::close(fd);
        throw Error(std::error_code(e, std::generic_category()),
                    "fsync directory failed: " + dir);
    }
    ::close(fd);
}

int createExclusive(const std::string& path) {
    const int fd = ::open(path.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0)
        throw Error(std::error_code(errno, std::generic_category()),
                    "create failed: " + path);
    return fd;
}

void writeAll(int fd, std::span<const uint8_t> data) {
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw Error(std::error_code(errno, std::generic_category()),
                        "write failed");
        }
        off += static_cast<size_t>(n);
    }
}

void durableRename(const std::string& from, const std::string& to,
                   const std::string& dir, bool sync_directory) {
    if (::rename(from.c_str(), to.c_str()) != 0)
        throw Error(std::error_code(errno, std::generic_category()),
                    "rename failed: " + from + " -> " + to);
    if (sync_directory) fsyncDirectory(dir);
}

std::vector<uint8_t> readWholeFile(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        throw Error(std::error_code(errno, std::generic_category()),
                    "open failed: " + path);
    std::vector<uint8_t> out;
    uint8_t chunk[64 * 1024];
    for (;;) {
        const ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) continue;
            const int e = errno;
            ::close(fd);
            throw Error(std::error_code(e, std::generic_category()),
                        "read failed: " + path);
        }
        if (n == 0) break;
        out.insert(out.end(), chunk, chunk + n);
    }
    ::close(fd);
    return out;
}

std::vector<std::string> listFiles(const std::string& dir) {
    DIR* d = ::opendir(dir.c_str());
    if (!d)
        throw Error(std::error_code(errno, std::generic_category()),
                    "opendir failed: " + dir);
    std::vector<std::string> names;
    while (dirent* e = ::readdir(d)) {
        if (e->d_name[0] == '.') continue;
        struct stat st;
        const std::string full = joinPath(dir, e->d_name);
        if (::stat(full.c_str(), &st) != 0) {
            ::closedir(d);
            throw Error(std::error_code(errno, std::generic_category()),
                        "stat failed: " + full);
        }
        if (S_ISREG(st.st_mode)) names.emplace_back(e->d_name);
    }
    ::closedir(d);
    return names;
}

void removeFile(const std::string& path) {
    if (::unlink(path.c_str()) != 0 && errno != ENOENT)
        throw Error(std::error_code(errno, std::generic_category()),
                    "unlink failed: " + path);
}

} // namespace segdir::detail
