#pragma once

#include "segdir/segdir.hpp"

#include <atomic>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace segdir::detail {

// One live segment plus its deletion bitmap.
//
// The bitmap is a fixed array of 64-bit atomic words sized for doc_count.
// Reads (search threads) are lock-free relaxed loads; writers hold the
// directory mutex and use relaxed ORs. Re-snapshotting the same segment just
// shares the same state, so deletions are globally visible per segment id and
// can never be lost by a copy-on-write registry swap.
struct SegmentState {
    explicit SegmentState(SegmentInfo meta)
        : info(std::move(meta)),
          word_count((info.doc_count + 63) / 64),
          words(std::make_unique<std::atomic<uint64_t>[]>(
              (info.doc_count + 63) / 64)),
          deleted(0) {}

    SegmentInfo info;
    size_t word_count;
    std::unique_ptr<std::atomic<uint64_t>[]> words;
    std::atomic<uint64_t> deleted;

    bool markDeleted(uint32_t doc) noexcept {
        if (doc >= info.doc_count) return false;
        const uint64_t bit = uint64_t(1) << (doc & 63u);
        auto& word = words[doc >> 6];
        const uint64_t before = word.fetch_or(bit, std::memory_order_relaxed);
        if ((before & bit) != 0) return false;
        deleted.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool isDeleted(uint32_t doc) const noexcept {
        if (doc >= info.doc_count) return false;
        const uint64_t word = words[doc >> 6].load(std::memory_order_relaxed);
        return ((word >> (doc & 63u)) & 1u) != 0;
    }

    uint64_t deletedCount() const noexcept {
        return deleted.load(std::memory_order_relaxed);
    }

    // Non-atomic snapshot used while building manifest records under the
    // directory mutex (no other thread can mutate concurrently).
    std::vector<uint8_t> bitmapBytes() const;
    void loadBitmap(std::span<const uint8_t> bytes);
};

// ---------- little-endian encoding ----------

class Writer {
public:
    void u8(uint8_t v) { buf_.push_back(v); }
    void u16(uint16_t v) {
        u8(uint8_t(v));
        u8(uint8_t(v >> 8));
    }
    void u32(uint32_t v) {
        u16(uint16_t(v));
        u16(uint16_t(v >> 16));
    }
    void u64(uint64_t v) {
        u32(uint32_t(v));
        u32(uint32_t(v >> 32));
    }
    void bytes(std::span<const uint8_t> data) {
        u32(static_cast<uint32_t>(data.size()));
        buf_.insert(buf_.end(), data.begin(), data.end());
    }
    void str(std::string_view s) {
        u32(static_cast<uint32_t>(s.size()));
        buf_.insert(buf_.end(), s.begin(), s.end());
    }

    const std::vector<uint8_t>& data() const noexcept { return buf_; }
    std::vector<uint8_t> take() noexcept { return std::move(buf_); }
    void reset() noexcept { buf_.clear(); }

private:
    std::vector<uint8_t> buf_;
};

class Reader {
public:
 Reader(std::span<const uint8_t> in) : in_(in) {}

    size_t remaining() const noexcept { return in_.size() - pos_; }

    uint8_t u8() {
        require(1);
        return in_[pos_++];
    }
    uint16_t u16() {
        return uint16_t(u8()) | uint16_t(u8() << 8);
    }
    uint32_t u32() {
        return uint32_t(u16()) | uint32_t(u16() << 16);
    }
    uint64_t u64() {
        return uint64_t(u32()) | (uint64_t(u32()) << 32);
    }
    std::string_view str() {
        const uint32_t n = u32();
        require(n);
        auto out = std::string_view(
            reinterpret_cast<const char*>(in_.data() + pos_), n);
        pos_ += n;
        return out;
    }
    std::span<const uint8_t> bytes() {
        const uint32_t n = u32();
        require(n);
        auto out = in_.subspan(pos_, n);
        pos_ += n;
        return out;
    }

private:
    void require(size_t n) const {
        if (n > remaining())
            throw Error(std::make_error_code(std::errc::protocol_error),
                        "corrupt segdir record: truncated");
    }
    std::span<const uint8_t> in_;
    size_t pos_ = 0;
};

// ---------- CRC32C (Castagnoli) ----------

uint32_t crc32c(std::span<const uint8_t> data, uint32_t seed = 0) noexcept;

// ---------- filesystem helpers ----------

void fsyncPath(const std::string& path);
void fsyncDirectory(const std::string& dir);
std::string joinPath(std::string_view dir, std::string_view name);

// O_CREAT|O_EXCL atomic create; throws on failure.
int createExclusive(const std::string& path);

// Full durable rename: rename(2) + fsync of the containing directory.
void durableRename(const std::string& from, const std::string& to,
                   const std::string& dir, bool sync_directory);

void writeAll(int fd, std::span<const uint8_t> data);
std::vector<uint8_t> readWholeFile(const std::string& path);

// Lists plain files in dir (non-recursive). Empty names skipped.
std::vector<std::string> listFiles(const std::string& dir);

void removeFile(const std::string& path);

// ---------- on-disk names / record types ----------

constexpr std::string_view kWalPrefix = "wal-";
constexpr std::string_view kManifestPrefix = "manifest-";
constexpr std::string_view kSegmentPrefix = "seg-";
constexpr std::string_view kTmpSuffix = ".tmp";

// WAL record tags.
enum RecordType : uint8_t {
    kAlloc = 1,
    kRegister = 2,
    kDelete = 3,
    kMerge = 4,
};

#pragma pack(push, 1)
struct RecordHeader {
    uint32_t magic;      // 'S','D','L','1'
    uint32_t length;     // payload bytes
    uint32_t crc;        // crc32c of payload
};
#pragma pack(pop)

constexpr uint32_t kRecordMagic = 0x314c4453u; // "SDL1" little endian
constexpr uint32_t kMaxRecordPayload = 64u * 1024 * 1024;

} // namespace segdir::detail
