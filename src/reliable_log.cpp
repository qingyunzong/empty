#include "reliable_log.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iomanip>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <nmmintrin.h>
#define HRELOG_HAVE_X86_CRC32C 1
#else
#define HRELOG_HAVE_X86_CRC32C 0
#endif

namespace hrelog {
namespace {

constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint32_t kRecordMagic = 0x484C4F47u;   // "HLOG"
constexpr std::uint32_t kSegmentMagic = 0x48534547u;  // "HSEG"
constexpr std::uint64_t kSuperMagic = 0x485355504552424Cull;  // "HSUPERBL"

constexpr std::size_t kRecordHeaderSize = 64;
constexpr std::size_t kSegmentHeaderSize = 64;
constexpr std::size_t kSuperblockHeaderSize = 128;
constexpr std::size_t kSuperblockSlotSize = 4096;
constexpr std::size_t kSuperblockSlots = 2;
constexpr std::uint64_t kDataStart =
    static_cast<std::uint64_t>(kSuperblockSlotSize * kSuperblockSlots);
constexpr std::uint32_t kMaxDataShards = 64;

struct RecordHeader {
  std::uint64_t payload_len = 0;
  std::uint64_t sequence = 0;
  std::uint32_t payload_crc = 0;
};

struct SegmentHeader {
  std::uint64_t segment_index = 0;
  std::uint64_t logical_start = 0;
  std::uint64_t segment_len = 0;
  std::uint32_t shard_index = 0;
  std::uint32_t data_shards = 0;
  std::uint32_t chunk_len = 0;
  std::uint32_t payload_crc = 0;
};

struct Superblock {
  std::uint64_t generation = 0;
  std::uint64_t committed_payload_end = 0;
  std::uint64_t committed_frame_end = 0;
  std::uint64_t segment_count = 0;
  std::uint32_t data_shards = 0;
  std::uint32_t stripe_bytes = 0;
  std::uint32_t shard_index = 0;
  std::uint64_t data_start = kDataStart;
};

inline void store16(std::byte* p, std::uint16_t v) {
  p[0] = static_cast<std::byte>(v & 0xffu);
  p[1] = static_cast<std::byte>((v >> 8) & 0xffu);
}

inline void store32(std::byte* p, std::uint32_t v) {
  p[0] = static_cast<std::byte>(v & 0xffu);
  p[1] = static_cast<std::byte>((v >> 8) & 0xffu);
  p[2] = static_cast<std::byte>((v >> 16) & 0xffu);
  p[3] = static_cast<std::byte>((v >> 24) & 0xffu);
}

inline void store64(std::byte* p, std::uint64_t v) {
  store32(p, static_cast<std::uint32_t>(v & 0xffffffffull));
  store32(p + 4, static_cast<std::uint32_t>(v >> 32));
}

inline std::uint16_t load16(const std::byte* p) {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(std::to_integer<unsigned>(p[0])) |
      (static_cast<std::uint16_t>(std::to_integer<unsigned>(p[1])) << 8));
}

inline std::uint32_t load32(const std::byte* p) {
  return static_cast<std::uint32_t>(std::to_integer<unsigned>(p[0])) |
         (static_cast<std::uint32_t>(std::to_integer<unsigned>(p[1])) << 8) |
         (static_cast<std::uint32_t>(std::to_integer<unsigned>(p[2])) << 16) |
         (static_cast<std::uint32_t>(std::to_integer<unsigned>(p[3])) << 24);
}

inline std::uint64_t load64(const std::byte* p) {
  return static_cast<std::uint64_t>(load32(p)) |
         (static_cast<std::uint64_t>(load32(p + 4)) << 32);
}

const std::array<std::uint32_t, 256>& crc32c_table() {
  static const std::array<std::uint32_t, 256> table = [] {
    std::array<std::uint32_t, 256> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
      std::uint32_t c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1u) ? (0x82F63B78u ^ (c >> 1)) : (c >> 1);
      }
      t[i] = c;
    }
    return t;
  }();
  return table;
}

std::uint32_t crc32c_software(const void* data, std::size_t len,
                              std::uint32_t initial = 0) {
  const auto* p = static_cast<const unsigned char*>(data);
  std::uint32_t c = ~initial;
  const auto& table = crc32c_table();
  for (std::size_t i = 0; i < len; ++i) {
    c = table[(c ^ p[i]) & 0xffu] ^ (c >> 8);
  }
  return ~c;
}

#if HRELOG_HAVE_X86_CRC32C
__attribute__((target("sse4.2"))) std::uint32_t crc32c_hardware(
    const void* data, std::size_t len, std::uint32_t initial) {
  const auto* p = static_cast<const unsigned char*>(data);
  std::uint64_t c = static_cast<std::uint32_t>(~initial);
  while (len >= 8) {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    c = _mm_crc32_u64(c, v);
    p += 8;
    len -= 8;
  }
  if (len >= 4) {
    std::uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    c = _mm_crc32_u32(static_cast<std::uint32_t>(c), v);
    p += 4;
    len -= 4;
  }
  while (len > 0) {
    c = _mm_crc32_u8(static_cast<std::uint32_t>(c), *p++);
    --len;
  }
  return static_cast<std::uint32_t>(~c);
}
#endif

std::uint32_t crc32c(const void* data, std::size_t len,
                     std::uint32_t initial = 0) {
#if HRELOG_HAVE_X86_CRC32C
  static const bool hardware = [] {
    __builtin_cpu_init();
    return __builtin_cpu_supports("sse4.2") != 0;
  }();
  if (hardware) {
    return crc32c_hardware(data, len, initial);
  }
#endif
  return crc32c_software(data, len, initial);
}

std::array<std::byte, kRecordHeaderSize> encode_record_header(
    std::uint64_t payload_len, std::uint64_t sequence,
    std::uint32_t payload_crc) {
  std::array<std::byte, kRecordHeaderSize> h{};
  store32(h.data(), kRecordMagic);
  store16(h.data() + 4, static_cast<std::uint16_t>(kFormatVersion));
  store16(h.data() + 6, 0);
  store32(h.data() + 8, static_cast<std::uint32_t>(kRecordHeaderSize));
  store32(h.data() + 12, payload_crc);
  store64(h.data() + 16, sequence);
  store64(h.data() + 24, payload_len);
  store32(h.data() + 32, 0);
  const std::uint32_t c = crc32c(h.data(), h.size());
  store32(h.data() + 36, c);
  return h;
}

bool decode_record_header(const std::byte* p, RecordHeader& out) {
  if (load32(p) != kRecordMagic) {
    return false;
  }
  if (load16(p + 4) != kFormatVersion) {
    return false;
  }
  if (load32(p + 8) != kRecordHeaderSize) {
    return false;
  }
  std::array<std::byte, kRecordHeaderSize> copy{};
  std::memcpy(copy.data(), p, copy.size());
  const std::uint32_t expected = load32(copy.data() + 36);
  store32(copy.data() + 36, 0);
  if (crc32c(copy.data(), copy.size()) != expected) {
    return false;
  }
  out.payload_crc = load32(p + 12);
  out.sequence = load64(p + 16);
  out.payload_len = load64(p + 24);
  return true;
}

std::array<std::byte, kSegmentHeaderSize> encode_segment_header(
    std::uint64_t segment_index, std::uint64_t logical_start,
    std::uint64_t segment_len, std::uint32_t shard_index,
    std::uint32_t data_shards, std::uint32_t chunk_len,
    std::uint32_t payload_crc) {
  std::array<std::byte, kSegmentHeaderSize> h{};
  store32(h.data(), kSegmentMagic);
  store16(h.data() + 4, static_cast<std::uint16_t>(kFormatVersion));
  store16(h.data() + 6, static_cast<std::uint16_t>(kSegmentHeaderSize));
  store64(h.data() + 8, segment_index);
  store64(h.data() + 16, logical_start);
  store64(h.data() + 24, segment_len);
  store32(h.data() + 32, shard_index);
  store32(h.data() + 36, data_shards);
  store32(h.data() + 40, chunk_len);
  store32(h.data() + 44, 0);
  store32(h.data() + 48, payload_crc);
  store64(h.data() + 56, 0);
  const std::uint32_t c = crc32c(h.data(), h.size());
  store32(h.data() + 52, c);
  return h;
}

bool decode_segment_header(const std::byte* p, SegmentHeader& out) {
  if (load32(p) != kSegmentMagic) {
    return false;
  }
  if (load16(p + 4) != kFormatVersion ||
      load16(p + 6) != kSegmentHeaderSize) {
    return false;
  }
  std::array<std::byte, kSegmentHeaderSize> copy{};
  std::memcpy(copy.data(), p, copy.size());
  const std::uint32_t expected = load32(copy.data() + 52);
  store32(copy.data() + 52, 0);
  if (crc32c(copy.data(), copy.size()) != expected) {
    return false;
  }
  out.segment_index = load64(p + 8);
  out.logical_start = load64(p + 16);
  out.segment_len = load64(p + 24);
  out.shard_index = load32(p + 32);
  out.data_shards = load32(p + 36);
  out.chunk_len = load32(p + 40);
  out.payload_crc = load32(p + 48);
  return true;
}

std::array<std::byte, kSuperblockSlotSize> encode_superblock(
    const Superblock& sb) {
  std::array<std::byte, kSuperblockSlotSize> out{};
  store64(out.data(), kSuperMagic);
  store32(out.data() + 8, kFormatVersion);
  store32(out.data() + 12, static_cast<std::uint32_t>(kSuperblockHeaderSize));
  store64(out.data() + 16, sb.generation);
  store64(out.data() + 24, sb.committed_payload_end);
  store64(out.data() + 32, sb.committed_frame_end);
  store64(out.data() + 40, sb.segment_count);
  store32(out.data() + 48, sb.data_shards);
  store32(out.data() + 52, sb.stripe_bytes);
  store32(out.data() + 56, sb.shard_index);
  store32(out.data() + 60, 0);
  store64(out.data() + 64, sb.data_start);
  const std::uint32_t c = crc32c(out.data(), 120);
  store32(out.data() + 120, c);
  return out;
}

bool decode_superblock(const std::byte* p, Superblock& out) {
  if (load64(p) != kSuperMagic) {
    return false;
  }
  if (load32(p + 8) != kFormatVersion ||
      load32(p + 12) != kSuperblockHeaderSize) {
    return false;
  }
  const std::uint32_t expected = load32(p + 120);
  if (crc32c(p, 120) != expected) {
    return false;
  }
  out.generation = load64(p + 16);
  out.committed_payload_end = load64(p + 24);
  out.committed_frame_end = load64(p + 32);
  out.segment_count = load64(p + 40);
  out.data_shards = load32(p + 48);
  out.stripe_bytes = load32(p + 52);
  out.shard_index = load32(p + 56);
  out.data_start = load64(p + 64);
  return true;
}

bool pread_exact(int fd, void* buf, std::size_t len, std::uint64_t off) {
  auto* p = static_cast<unsigned char*>(buf);
  while (len > 0) {
    const ssize_t n = ::pread(fd, p, len, static_cast<off_t>(off));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      return false;
    }
    p += n;
    len -= static_cast<std::size_t>(n);
    off += static_cast<std::uint64_t>(n);
  }
  return true;
}

void pwrite_exact(int fd, const void* buf, std::size_t len, std::uint64_t off,
                  const char* context) {
  const auto* p = static_cast<const unsigned char*>(buf);
  while (len > 0) {
    const ssize_t n = ::pwrite(fd, p, len, static_cast<off_t>(off));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw std::system_error(errno, std::generic_category(), context);
    }
    if (n == 0) {
      throw std::system_error(EIO, std::generic_category(), context);
    }
    p += n;
    len -= static_cast<std::size_t>(n);
    off += static_cast<std::uint64_t>(n);
  }
}

void pwritev_exact(int fd, const std::byte* header, std::size_t header_len,
                   const std::byte* payload, std::size_t payload_len,
                   std::uint64_t off, const char* context) {
  std::array<iovec, 2> iov{};
  iov[0].iov_base = const_cast<std::byte*>(header);
  iov[0].iov_len = header_len;
  iov[1].iov_base = const_cast<std::byte*>(payload);
  iov[1].iov_len = payload_len;
  int first = 0;
  int count = 2;
  while (first < count && iov[first].iov_len == 0) {
    ++first;
  }
  while (count > first && iov[count - 1].iov_len == 0) {
    --count;
  }
  if (first == count) {
    return;
  }
  while (first < count) {
    const ssize_t n = ::pwritev(fd, iov.data() + first,
                                count - first,
                                static_cast<off_t>(off));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw std::system_error(errno, std::generic_category(), context);
    }
    if (n == 0) {
      throw std::system_error(EIO, std::generic_category(), context);
    }
    std::size_t consumed = static_cast<std::size_t>(n);
    off += consumed;
    while (first < count && consumed >= iov[first].iov_len) {
      consumed -= iov[first].iov_len;
      ++first;
    }
    if (first < count && consumed > 0) {
      iov[first].iov_base =
          static_cast<std::byte*>(iov[first].iov_base) + consumed;
      iov[first].iov_len -= consumed;
    }
  }
}

void fd_sync(int fd, bool data_only) {
#if defined(__linux__)
  if (data_only && ::fdatasync(fd) == 0) {
    return;
  }
#endif
  if (::fsync(fd) != 0) {
    throw std::system_error(errno, std::generic_category(), "fsync");
  }
}

void sync_directory(const std::filesystem::path& dir) {
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    return;
  }
  ::fsync(fd);
  ::close(fd);
}

inline void xor_bytes(std::byte* dst, const std::byte* src, std::size_t n) {
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    std::uint64_t a;
    std::uint64_t b;
    std::memcpy(&a, dst + i, 8);
    std::memcpy(&b, src + i, 8);
    a ^= b;
    std::memcpy(dst + i, &a, 8);
  }
  for (; i < n; ++i) {
    dst[i] ^= src[i];
  }
}

// A segment's logical bytes are partitioned evenly across the data shards.
// Balancing (rather than using fixed B-byte slices) keeps parity at ~L/N even
// when the caller commits a very short segment.
std::uint64_t chunk_base(std::uint64_t segment_len, std::uint32_t shards) {
  return segment_len / shards;
}

std::uint32_t chunk_remainder(std::uint64_t segment_len,
                              std::uint32_t shards) {
  return static_cast<std::uint32_t>(segment_len % shards);
}

std::uint64_t chunk_start(std::uint64_t segment_len, std::uint32_t shard,
                          std::uint32_t shards) {
  const std::uint64_t base = chunk_base(segment_len, shards);
  const std::uint32_t rem = chunk_remainder(segment_len, shards);
  const std::uint64_t before =
      std::min<std::uint64_t>(shard, rem);
  return before * (base + 1) + (shard - before) * base;
}

std::uint32_t data_chunk_len(std::uint64_t segment_len, std::uint32_t shard,
                             std::uint32_t shards) {
  if (segment_len == 0) {
    return 0;
  }
  const std::uint64_t base = chunk_base(segment_len, shards);
  const std::uint32_t rem = chunk_remainder(segment_len, shards);
  return static_cast<std::uint32_t>(base + (shard < rem ? 1 : 0));
}

std::uint32_t parity_chunk_len(std::uint64_t segment_len,
                               std::uint32_t shards) {
  if (segment_len == 0) {
    return 0;
  }
  return data_chunk_len(segment_len, 0, shards);
}

struct ChunkPosition {
  std::uint32_t shard = 0;
  std::uint32_t offset = 0;
};

ChunkPosition locate_chunk(std::uint64_t segment_len, std::uint32_t shards,
                           std::uint64_t pos) {
  const std::uint64_t base = chunk_base(segment_len, shards);
  const std::uint32_t rem = chunk_remainder(segment_len, shards);
  if (base == 0) {
    return ChunkPosition{static_cast<std::uint32_t>(pos), 0};
  }
  const std::uint64_t first_span =
      static_cast<std::uint64_t>(rem) * (base + 1);
  if (pos < first_span) {
    return ChunkPosition{
        static_cast<std::uint32_t>(pos / (base + 1)),
        static_cast<std::uint32_t>(pos % (base + 1))};
  }
  const std::uint64_t q = pos - first_span;
  return ChunkPosition{rem + static_cast<std::uint32_t>(q / base),
                       static_cast<std::uint32_t>(q % base)};
}

struct FileStamp {
  bool valid = false;
  dev_t dev = 0;
  ino_t ino = 0;
  off_t size = 0;
  timespec mtime{};
};

bool same_stamp(const FileStamp& a, const FileStamp& b) {
  return a.valid && b.valid && a.dev == b.dev && a.ino == b.ino &&
         a.size == b.size && a.mtime.tv_sec == b.mtime.tv_sec &&
         a.mtime.tv_nsec == b.mtime.tv_nsec;
}

}  // namespace

struct Log::Impl {
  struct Segment {
    std::uint64_t logical_start = 0;
    std::uint64_t len = 0;
  };

  struct RecordEntry {
    std::uint64_t payload_offset = 0;
    std::uint64_t frame_offset = 0;
    std::uint64_t payload_len = 0;
    std::uint64_t sequence = 0;
  };

  struct CachedSegment {
    std::shared_ptr<const std::vector<std::byte>> data;
    std::list<std::uint64_t>::iterator lru;
  };

  Options opt;
  std::uint32_t n = 0;
  std::uint32_t parity = 0;
  std::uint32_t stripe = 0;
  std::uint64_t capacity = 0;
  std::filesystem::path directory;
  std::vector<std::filesystem::path> paths;
  std::vector<int> fds;
  std::vector<FileStamp> stamps;

  mutable std::shared_mutex mu;
  std::mutex io_mu;
  std::mutex repair_mu;
  std::mutex cache_mu;

  std::vector<Segment> segments;
  std::vector<std::uint64_t> frame_offsets;
  std::vector<std::uint64_t> next_off;

  std::vector<RecordEntry> records;
  std::vector<std::byte> pending;
  std::vector<std::byte> parity_buf;
  std::uint64_t flushed_frame_end = 0;
  std::uint64_t append_payload_end = 0;
  std::uint64_t committed_payload_end = 0;
  std::uint64_t committed_frame_end = 0;
  std::uint64_t committed_segment_count = 0;
  std::uint64_t next_sequence = 0;
  std::uint64_t generation = 0;
  bool dirty = false;
  bool failed = false;
  std::string failure;

  std::unordered_map<std::uint64_t, CachedSegment> cache;
  std::list<std::uint64_t> lru;
  std::size_t cache_bytes = 0;

  explicit Impl(const Options& options) : opt(options) {
    if (opt.data_shards == 0 || opt.data_shards > kMaxDataShards) {
      throw std::invalid_argument("data_shards must be in [1, 64]");
    }
    if (opt.stripe_bytes < 1024) {
      throw std::invalid_argument("stripe_bytes must be at least 1024");
    }
    if (opt.stripe_bytes > (64u << 20)) {
      throw std::invalid_argument("stripe_bytes must not exceed 64 MiB");
    }
    if (opt.directory.empty()) {
      throw std::invalid_argument("directory is required");
    }
    n = opt.data_shards;
    parity = n;
    stripe = opt.stripe_bytes;
    capacity = static_cast<std::uint64_t>(n) * stripe;
    if (capacity == 0 ||
        capacity > (std::numeric_limits<std::uint64_t>::max() / 4)) {
      throw std::invalid_argument("invalid shard geometry");
    }
    pending.reserve(static_cast<std::size_t>(
        std::min<std::uint64_t>(capacity * 2, 64ull << 20)));
    parity_buf.reserve(static_cast<std::size_t>(stripe));
    directory = opt.directory;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
      throw std::system_error(ec, "create_directories");
    }

    paths.resize(static_cast<std::size_t>(n) + 1);
    for (std::uint32_t j = 0; j < n; ++j) {
      std::ostringstream name;
      name << "shard-" << std::setw(2) << std::setfill('0') << j << ".log";
      paths[j] = directory / name.str();
    }
    paths[parity] = directory / "shard-parity.log";

    fds.assign(static_cast<std::size_t>(n) + 1, -1);
    stamps.resize(static_cast<std::size_t>(n) + 1);
    next_off.assign(static_cast<std::size_t>(n) + 1, kDataStart);

    for (std::uint32_t j = 0; j <= parity; ++j) {
      fds[j] = ::open(paths[j].c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
      if (fds[j] < 0) {
        throw std::system_error(errno, std::generic_category(),
                                "open " + paths[j].string());
      }
      update_stamp(j);
    }
    sync_directory(directory);

    std::vector<Superblock> candidates = read_superblocks();
    std::sort(candidates.begin(), candidates.end(),
              [](const Superblock& a, const Superblock& b) {
                return a.generation > b.generation;
              });
    candidates.erase(
        std::unique(candidates.begin(), candidates.end(),
                    [](const Superblock& a, const Superblock& b) {
                      return a.generation == b.generation;
                    }),
        candidates.end());

    if (candidates.empty()) {
      bool nonempty = false;
      for (int fd : fds) {
        struct stat st {};
        if (::fstat(fd, &st) == 0 &&
            st.st_size > static_cast<off_t>(kDataStart)) {
          nonempty = true;
          break;
        }
      }
      if (nonempty) {
        throw CorruptionError(
            "no valid replicated superblock; refusing to guess");
      }
      initialize_new();
    } else {
      bool opened = false;
      Superblock chosen;
      for (const Superblock& sb : candidates) {
        if (sb.data_shards != n || sb.stripe_bytes != stripe ||
            sb.data_start != kDataStart) {
          continue;
        }
        if (try_build_layout(sb)) {
          chosen = sb;
          opened = true;
          break;
        }
      }
      if (!opened) {
        throw CorruptionError(
            "no superblock is consistent with the on-disk segment layout");
      }
      generation = chosen.generation;
      committed_payload_end = chosen.committed_payload_end;
      committed_frame_end = chosen.committed_frame_end;
      committed_segment_count = chosen.segment_count;
      append_payload_end = committed_payload_end;
      flushed_frame_end = committed_frame_end;
      normalize_after_open();
      build_record_index();
    }
  }

  ~Impl() { close(); }

  void close() {
    std::lock_guard<std::mutex> io(io_mu);
    for (int& fd : fds) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }

  [[noreturn]] void throw_failed() const {
    throw CorruptionError(failure);
  }

  void fail(const std::string& why) {
    failed = true;
    failure = why;
  }

  std::vector<Superblock> read_superblocks() const {
    std::vector<Superblock> result;
    for (std::uint32_t j = 0; j <= parity; ++j) {
      for (std::size_t slot = 0; slot < kSuperblockSlots; ++slot) {
        std::array<std::byte, kSuperblockSlotSize> buf{};
        if (!pread_exact(fds[j], buf.data(), buf.size(),
                         static_cast<std::uint64_t>(slot) * kSuperblockSlotSize)) {
          continue;
        }
        Superblock sb;
        if (decode_superblock(buf.data(), sb)) {
          result.push_back(sb);
        }
      }
    }
    return result;
  }

  Superblock current_superblock(std::uint32_t shard_index) const {
    Superblock sb;
    sb.generation = generation;
    sb.committed_payload_end = committed_payload_end;
    sb.committed_frame_end = committed_frame_end;
    sb.segment_count = committed_segment_count;
    sb.data_shards = n;
    sb.stripe_bytes = stripe;
    sb.shard_index = shard_index;
    sb.data_start = kDataStart;
    return sb;
  }

  void write_superblock_slot(std::uint32_t shard, const Superblock& sb,
                             std::size_t slot) {
    Superblock copy = sb;
    copy.shard_index = shard;
    const auto buf = encode_superblock(copy);
    pwrite_exact(fds[shard], buf.data(), buf.size(),
                 static_cast<std::uint64_t>(slot) * kSuperblockSlotSize,
                 "write superblock");
    update_stamp(shard);
  }

  void initialize_new() {
    generation = 1;
    committed_payload_end = 0;
    committed_frame_end = 0;
    committed_segment_count = 0;
    append_payload_end = 0;
    flushed_frame_end = 0;
    segments.clear();
    frame_offsets.clear();
    records.clear();
    pending.clear();
    std::fill(next_off.begin(), next_off.end(), kDataStart);

    std::lock_guard<std::mutex> io(io_mu);
    for (std::uint32_t j = 0; j <= parity; ++j) {
      if (::ftruncate(fds[j], static_cast<off_t>(kDataStart)) != 0) {
        throw std::system_error(errno, std::generic_category(), "ftruncate");
      }
      const Superblock sb = current_superblock(j);
      write_superblock_slot(j, sb, 0);
      write_superblock_slot(j, sb, 1);
    }
    if (opt.fsync) {
      for (int fd : fds) {
        fd_sync(fd, true);
      }
    }
    sync_directory(directory);
  }

  bool try_build_layout(const Superblock& sb) {
    if (sb.segment_count > (1ull << 40)) {
      return false;
    }
    std::uint64_t max_segments = 0;
    for (int fd : fds) {
      struct stat st {};
      if (::fstat(fd, &st) == 0 &&
          st.st_size > static_cast<off_t>(kDataStart)) {
        max_segments = std::max<std::uint64_t>(
            max_segments,
            (static_cast<std::uint64_t>(st.st_size) - kDataStart) /
                kSegmentHeaderSize);
      }
    }
    if (sb.segment_count > max_segments + 1) {
      return false;
    }
    std::vector<Segment> new_segments;
    std::vector<std::uint64_t> new_offsets;
    std::vector<std::uint64_t> cur(static_cast<std::size_t>(n) + 1, kDataStart);
    new_segments.reserve(static_cast<std::size_t>(sb.segment_count));
    new_offsets.reserve(static_cast<std::size_t>(sb.segment_count) *
                        (static_cast<std::size_t>(n) + 1));

    std::uint64_t logical_start = 0;
    for (std::uint64_t s = 0; s < sb.segment_count; ++s) {
      std::map<std::uint64_t, std::size_t> votes;
      std::array<std::byte, kSegmentHeaderSize> hdr{};
      for (std::uint32_t j = 0; j <= parity; ++j) {
        if (!pread_exact(fds[j], hdr.data(), hdr.size(), cur[j])) {
          continue;
        }
        SegmentHeader h;
        if (!decode_segment_header(hdr.data(), h)) {
          continue;
        }
        if (h.segment_index != s || h.shard_index != j ||
            h.data_shards != n || h.logical_start != logical_start ||
            h.segment_len == 0 || h.segment_len > capacity) {
          continue;
        }
        const std::uint32_t expected =
            (j == parity)
                ? parity_chunk_len(h.segment_len, n)
                : data_chunk_len(h.segment_len, j, n);
        if (h.chunk_len != expected) {
          continue;
        }
        ++votes[h.segment_len];
      }
      if (votes.empty()) {
        return false;
      }
      std::uint64_t len = 0;
      std::size_t best = 0;
      for (const auto& [candidate, count] : votes) {
        if (count > best) {
          best = count;
          len = candidate;
        }
      }
      if (len == 0 || len > capacity) {
        return false;
      }
      for (std::uint32_t j = 0; j <= parity; ++j) {
        new_offsets.push_back(cur[j]);
        const std::uint32_t chunk_len =
            (j == parity) ? parity_chunk_len(len, n)
                          : data_chunk_len(len, j, n);
        cur[j] += kSegmentHeaderSize + chunk_len;
      }
      new_segments.push_back(Segment{logical_start, len});
      logical_start += len;
    }
    if (logical_start != sb.committed_frame_end) {
      return false;
    }
    segments = std::move(new_segments);
    frame_offsets = std::move(new_offsets);
    next_off = std::move(cur);
    return true;
  }

  void update_stamp(std::uint32_t shard) {
    FileStamp stamp;
    struct stat st {};
    if (fds[shard] >= 0 && ::fstat(fds[shard], &st) == 0) {
      stamp.valid = true;
      stamp.dev = st.st_dev;
      stamp.ino = st.st_ino;
      stamp.size = st.st_size;
      stamp.mtime = st.st_mtim;
    }
    stamps[shard] = stamp;
  }

  void normalize_after_open() {
    std::lock_guard<std::mutex> io(io_mu);
    for (std::uint32_t j = 0; j <= parity; ++j) {
      if (::ftruncate(fds[j], static_cast<off_t>(next_off[j])) != 0) {
        throw std::system_error(errno, std::generic_category(), "ftruncate");
      }
      const Superblock sb = current_superblock(j);
      write_superblock_slot(j, sb, 0);
      write_superblock_slot(j, sb, 1);
      update_stamp(j);
    }
    if (opt.fsync) {
      for (int fd : fds) {
        fd_sync(fd, true);
      }
    }
    sync_directory(directory);
  }

  void clear_cache_locked() {
    std::lock_guard<std::mutex> cache_lock(cache_mu);
    cache.clear();
    lru.clear();
    cache_bytes = 0;
  }

  void ensure_shard_writable(std::uint32_t shard) {
    struct stat path_st {};
    const bool path_exists = ::stat(paths[shard].c_str(), &path_st) == 0;
    if (fds[shard] >= 0) {
      struct stat fd_st {};
      if (::fstat(fds[shard], &fd_st) == 0 && path_exists &&
          fd_st.st_dev == path_st.st_dev && fd_st.st_ino == path_st.st_ino) {
        if (fd_st.st_size != static_cast<off_t>(next_off[shard])) {
          if (::ftruncate(fds[shard],
                          static_cast<off_t>(next_off[shard])) != 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "ftruncate");
          }
        }
        update_stamp(shard);
        return;
      }
      ::close(fds[shard]);
      fds[shard] = -1;
    }

    const int fd =
        ::open(paths[shard].c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
      throw std::system_error(errno, std::generic_category(),
                              "open " + paths[shard].string());
    }
    if (::ftruncate(fd, static_cast<off_t>(next_off[shard])) != 0) {
      const int saved = errno;
      ::close(fd);
      throw std::system_error(saved, std::generic_category(), "ftruncate");
    }
    fds[shard] = fd;
    const Superblock sb = current_superblock(shard);
    write_superblock_slot(shard, sb, 0);
    write_superblock_slot(shard, sb, 1);
    update_stamp(shard);
  }

  void refresh_shard_state() {
    std::lock_guard<std::mutex> io(io_mu);
    bool clear = false;
    for (std::uint32_t j = 0; j <= parity; ++j) {
      struct stat path_st {};
      const bool path_exists = ::stat(paths[j].c_str(), &path_st) == 0;
      if (!path_exists) {
        clear = true;
        ensure_shard_writable(j);
        continue;
      }
      struct stat fd_st {};
      if (fds[j] < 0 || ::fstat(fds[j], &fd_st) != 0 ||
          fd_st.st_dev != path_st.st_dev || fd_st.st_ino != path_st.st_ino) {
        clear = true;
        ensure_shard_writable(j);
        continue;
      }
      if (fd_st.st_size != static_cast<off_t>(next_off[j])) {
        clear = true;
        if (::ftruncate(fds[j], static_cast<off_t>(next_off[j])) != 0) {
          throw std::system_error(errno, std::generic_category(), "ftruncate");
        }
        update_stamp(j);
        continue;
      }
      FileStamp current;
      current.valid = true;
      current.dev = fd_st.st_dev;
      current.ino = fd_st.st_ino;
      current.size = fd_st.st_size;
      current.mtime = fd_st.st_mtim;
      if (!same_stamp(current, stamps[j])) {
        clear = true;
      }
      stamps[j] = current;
    }
    if (clear) {
      clear_cache_locked();
    }
  }

  void write_frame(std::uint32_t shard, std::uint64_t segment_index,
                   std::uint64_t logical_start, std::uint64_t segment_len,
                   const std::byte* payload, std::uint32_t chunk_len) {
    ensure_shard_writable(shard);
    const std::uint64_t off =
        frame_offsets[static_cast<std::size_t>(segment_index) *
                          (static_cast<std::size_t>(n) + 1) +
                      shard];
    const auto header =
        encode_segment_header(segment_index, logical_start, segment_len, shard,
                              n, chunk_len, crc32c(payload, chunk_len));
    pwritev_exact(fds[shard], header.data(), header.size(), payload, chunk_len,
                  off, "write frame");
    update_stamp(shard);
  }

  void write_segment(std::span<const std::byte> data) {
    const std::uint64_t len = data.size();
    if (len == 0 || len > capacity) {
      throw CorruptionError("internal: invalid segment length");
    }
    const std::uint64_t segment_index = segments.size();
    const std::uint64_t logical_start = flushed_frame_end;

    const std::uint32_t parity_len =
        parity_chunk_len(len, n);
    parity_buf.resize(parity_len);
    std::fill(parity_buf.begin(), parity_buf.end(), std::byte{0});
    std::array<std::uint32_t, kMaxDataShards> chunk_crcs{};
    for (std::uint32_t j = 0; j < n; ++j) {
      const std::uint32_t chunk_len = data_chunk_len(len, j, n);
      if (chunk_len > 0) {
        const std::byte* chunk = data.data() + chunk_start(len, j, n);
        xor_bytes(parity_buf.data(),
                  chunk, chunk_len);
        chunk_crcs[j] = crc32c(chunk, chunk_len);
      }
    }

    {
      std::lock_guard<std::mutex> io(io_mu);
      const auto write_one = [&](std::uint32_t j) {
        const std::uint32_t chunk_len =
            (j == parity) ? parity_len : data_chunk_len(len, j, n);
        const std::byte* chunk = nullptr;
        if (chunk_len > 0) {
          chunk = (j == parity)
                      ? parity_buf.data()
                      : data.data() + chunk_start(len, j, n);
        }
        const std::uint32_t chunk_crc =
            (j == parity) ? crc32c(parity_buf.data(), parity_len)
                          : chunk_crcs[j];
        const auto header = encode_segment_header(
            segment_index, logical_start, len, j, n, chunk_len, chunk_crc);
        pwritev_exact(fds[j], header.data(), header.size(), chunk, chunk_len,
                      next_off[j], j == parity ? "write parity shard"
                                               : "write data shard");
        next_off[j] += kSegmentHeaderSize + chunk_len;
        update_stamp(j);
      };

      // Writing the shards concurrently avoids the serialized per-file page
      // cache/allocator path, which otherwise dominates the 1 + 1/N byte
      // parity cost.  Small segments stay sequential to avoid thread churn.
      if (len >= (256u << 10)) {
        std::vector<std::thread> writers;
        writers.reserve(static_cast<std::size_t>(n) + 1);
        std::vector<std::exception_ptr> errors(
            static_cast<std::size_t>(n) + 1);
        try {
          for (std::uint32_t j = 0; j <= parity; ++j) {
            writers.emplace_back([&, j] {
              try {
                write_one(j);
              } catch (...) {
                errors[j] = std::current_exception();
              }
            });
          }
        } catch (...) {
          for (std::thread& writer : writers) {
            if (writer.joinable()) {
              writer.join();
            }
          }
          throw;
        }
        for (std::thread& writer : writers) {
          writer.join();
        }
        for (const std::exception_ptr& error : errors) {
          if (error) {
            std::rethrow_exception(error);
          }
        }
      } else {
        for (std::uint32_t j = 0; j <= parity; ++j) {
          write_one(j);
        }
      }
    }

    for (std::uint32_t j = 0; j <= parity; ++j) {
      frame_offsets.push_back(
          next_off[j] -
           (kSegmentHeaderSize +
           ((j == parity) ? parity_chunk_len(len, n)
                          : data_chunk_len(len, j, n))));
    }
    segments.push_back(Segment{logical_start, len});
    flushed_frame_end += len;
    dirty = true;
  }

  void flush_full_segments() {
    while (pending.size() >= capacity) {
      write_segment(std::span<const std::byte>(
          pending.data(), static_cast<std::size_t>(capacity)));
      pending.erase(pending.begin(),
                    pending.begin() + static_cast<std::ptrdiff_t>(capacity));
    }
  }

  void sync_all_fds(bool data_only) {
    std::vector<std::thread> writers;
    writers.reserve(static_cast<std::size_t>(n) + 1);
    std::vector<std::exception_ptr> errors(
        static_cast<std::size_t>(n) + 1);
    try {
      for (std::uint32_t j = 0; j <= parity; ++j) {
        writers.emplace_back([&, j] {
          try {
            fd_sync(fds[j], data_only);
          } catch (...) {
            errors[j] = std::current_exception();
          }
        });
      }
    } catch (...) {
      for (std::thread& writer : writers) {
        if (writer.joinable()) {
          writer.join();
        }
      }
      throw;
    }
    for (std::thread& writer : writers) {
      writer.join();
    }
    for (const std::exception_ptr& error : errors) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
  }

  void sync_locked() {
    flush_full_segments();
    if (!pending.empty()) {
      write_segment(pending);
      pending.clear();
    }
    // Even a no-op Sync notices a shard removed or replaced while the log was
    // open and recreates it from the replicated superblock/data.
    refresh_shard_state();
    if (!dirty && committed_payload_end == append_payload_end &&
        committed_segment_count == segments.size()) {
      return;
    }

    if (opt.fsync) {
      std::lock_guard<std::mutex> io(io_mu);
      sync_all_fds(true);
    }

    const std::uint64_t new_generation = generation + 1;
    const std::size_t slot = static_cast<std::size_t>(new_generation % 2);
    {
      std::lock_guard<std::mutex> io(io_mu);
      for (std::uint32_t j = 0; j <= parity; ++j) {
        ensure_shard_writable(j);
        Superblock sb = current_superblock(j);
        sb.generation = new_generation;
        sb.committed_payload_end = append_payload_end;
        sb.committed_frame_end = flushed_frame_end;
        sb.segment_count = segments.size();
        write_superblock_slot(j, sb, slot);
      }
      if (opt.fsync) {
        sync_all_fds(true);
      }
    }

    generation = new_generation;
    committed_payload_end = append_payload_end;
    committed_frame_end = flushed_frame_end;
    committed_segment_count = segments.size();
    dirty = false;
  }

  std::uint64_t append_locked(std::span<const std::byte> payload) {
    if (failed) {
      throw_failed();
    }
    const std::uint64_t payload_offset = append_payload_end;
    const std::uint64_t frame_offset = flushed_frame_end + pending.size();
    const std::uint64_t sequence = next_sequence++;
    // Chunk CRCs in segment headers cover every logical byte, including this
    // record header and payload, so a second whole-record CRC would only add
    // a full extra pass over the written data.
    const auto header = encode_record_header(payload.size(), sequence, 0);
    pending.insert(pending.end(), header.begin(), header.end());

    std::size_t done = 0;
    while (done < payload.size()) {
      const std::size_t piece = std::min<std::size_t>(
          payload.size() - done, static_cast<std::size_t>(capacity));
      pending.insert(pending.end(), payload.data() + done,
                     payload.data() + done + piece);
      done += piece;
      flush_full_segments();
    }
    flush_full_segments();
    records.push_back(
        RecordEntry{payload_offset, frame_offset, payload.size(), sequence});
    append_payload_end += payload.size();
    dirty = true;
    return payload_offset;
  }

  std::shared_ptr<const std::vector<std::byte>> segment_data(
      std::uint64_t segment_index) {
    {
      std::lock_guard<std::mutex> cache_lock(cache_mu);
      auto it = cache.find(segment_index);
      if (it != cache.end()) {
        lru.splice(lru.begin(), lru, it->second.lru);
        return it->second.data;
      }
    }

    std::lock_guard<std::mutex> repair_lock(repair_mu);
    {
      std::lock_guard<std::mutex> cache_lock(cache_mu);
      auto it = cache.find(segment_index);
      if (it != cache.end()) {
        lru.splice(lru.begin(), lru, it->second.lru);
        return it->second.data;
      }
    }

    auto data = std::make_shared<std::vector<std::byte>>();
    {
      std::lock_guard<std::mutex> io(io_mu);
      data = recover_segment(segment_index);
    }

    if (opt.segment_cache_bytes > 0) {
      std::lock_guard<std::mutex> cache_lock(cache_mu);
      auto it = cache.find(segment_index);
      if (it != cache.end()) {
        lru.splice(lru.begin(), lru, it->second.lru);
        return it->second.data;
      }
      lru.push_front(segment_index);
      cache.emplace(segment_index,
                    CachedSegment{data, lru.begin()});
      cache_bytes += data->size();
      while (cache_bytes > opt.segment_cache_bytes && !lru.empty()) {
        const std::uint64_t victim = lru.back();
        auto victim_it = cache.find(victim);
        if (victim_it == cache.end()) {
          lru.pop_back();
          continue;
        }
        cache_bytes -= victim_it->second.data->size();
        lru.pop_back();
        cache.erase(victim_it);
      }
    }
    return data;
  }

  struct Frame {
    bool valid = false;
    std::vector<std::byte> payload;
  };

  Frame read_frame(std::uint32_t shard, std::uint64_t segment_index,
                   std::uint32_t expected_len) {
    Frame result;
    const std::uint64_t off =
        frame_offsets[static_cast<std::size_t>(segment_index) *
                          (static_cast<std::size_t>(n) + 1) +
                      shard];
    std::array<std::byte, kSegmentHeaderSize> hdr{};
    if (!pread_exact(fds[shard], hdr.data(), hdr.size(), off)) {
      return result;
    }
    SegmentHeader h;
    if (!decode_segment_header(hdr.data(), h)) {
      return result;
    }
    const Segment& seg = segments[segment_index];
    if (h.segment_index != segment_index || h.shard_index != shard ||
        h.data_shards != n || h.logical_start != seg.logical_start ||
        h.segment_len != seg.len || h.chunk_len != expected_len) {
      return result;
    }
    result.payload.resize(expected_len);
    if (expected_len > 0 &&
        !pread_exact(fds[shard], result.payload.data(), expected_len,
                     off + kSegmentHeaderSize)) {
      result.payload.clear();
      return result;
    }
    if (crc32c(result.payload.data(), result.payload.size()) != h.payload_crc) {
      result.payload.clear();
      return result;
    }
    result.valid = true;
    return result;
  }

  std::shared_ptr<std::vector<std::byte>> recover_segment(
      std::uint64_t segment_index) {
    const Segment& seg = segments[segment_index];
    const std::uint64_t len = seg.len;
    std::vector<Frame> frames(static_cast<std::size_t>(n) + 1);
    for (std::uint32_t j = 0; j <= parity; ++j) {
      const std::uint32_t expected =
          (j == parity) ? parity_chunk_len(len, n)
                        : data_chunk_len(len, j, n);
      frames[j] = read_frame(j, segment_index, expected);
    }

    std::uint32_t bad_data = 0;
    std::uint32_t bad_shard = 0;
    for (std::uint32_t j = 0; j < n; ++j) {
      const std::uint32_t expected = data_chunk_len(len, j, n);
      if (expected > 0 && !frames[j].valid) {
        ++bad_data;
        bad_shard = j;
      }
    }

    const std::uint32_t parity_len = parity_chunk_len(len, n);
    if (bad_data == 0) {
      std::vector<std::byte> expected_parity(parity_len, std::byte{0});
      for (std::uint32_t j = 0; j < n; ++j) {
        const std::uint32_t chunk_len = data_chunk_len(len, j, n);
        if (chunk_len > 0) {
          xor_bytes(expected_parity.data(), frames[j].payload.data(),
                    chunk_len);
        }
      }
      if (!frames[parity].valid ||
          frames[parity].payload != expected_parity) {
        write_frame(parity, segment_index, seg.logical_start, len,
                    expected_parity.data(), parity_len);
        frames[parity].valid = true;
        frames[parity].payload = expected_parity;
      }
      for (std::uint32_t j = 0; j < n; ++j) {
        if (!frames[j].valid) {
          write_frame(j, segment_index, seg.logical_start, len, nullptr, 0);
          frames[j].valid = true;
        }
      }
    } else if (bad_data == 1 && frames[parity].valid) {
      const std::uint32_t missing_len =
          data_chunk_len(len, bad_shard, n);
      std::vector<std::byte> rebuilt(
          frames[parity].payload.begin(),
          frames[parity].payload.begin() + missing_len);
      for (std::uint32_t j = 0; j < n; ++j) {
        if (j == bad_shard || !frames[j].valid) {
          continue;
        }
        const std::uint32_t chunk_len = data_chunk_len(len, j, n);
        xor_bytes(rebuilt.data(), frames[j].payload.data(),
                  std::min<std::uint32_t>(chunk_len, missing_len));
      }
      write_frame(bad_shard, segment_index, seg.logical_start, len,
                  rebuilt.data(), missing_len);
      frames[bad_shard].valid = true;
      frames[bad_shard].payload = rebuilt;
      for (std::uint32_t j = 0; j < n; ++j) {
        if (!frames[j].valid) {
          write_frame(j, segment_index, seg.logical_start, len, nullptr, 0);
          frames[j].valid = true;
        }
      }
    } else {
      throw CorruptionError(
          "segment has more than one damaged data shard; XOR parity cannot "
          "repair it");
    }

    auto out = std::make_shared<std::vector<std::byte>>();
    out->reserve(static_cast<std::size_t>(len));
    for (std::uint32_t j = 0; j < n; ++j) {
      const std::uint32_t expected = data_chunk_len(len, j, n);
      if (!frames[j].valid || frames[j].payload.size() != expected) {
        throw CorruptionError("segment reconstruction left an invalid shard");
      }
      out->insert(out->end(), frames[j].payload.begin(),
                  frames[j].payload.end());
    }
    if (out->size() != len) {
      throw CorruptionError("segment reconstruction length mismatch");
    }
    return out;
  }

  void read_logical(std::uint64_t off, std::size_t len, std::byte* dst) {
    const std::uint64_t total = flushed_frame_end + pending.size();
    if (off > total || len > total - off) {
      throw std::out_of_range("logical read outside append range");
    }
    while (len > 0) {
      if (off >= flushed_frame_end) {
        const std::size_t pos =
            static_cast<std::size_t>(off - flushed_frame_end);
        std::memcpy(dst, pending.data() + pos, len);
        return;
      }
      auto it = std::upper_bound(
          segments.begin(), segments.end(), off,
          [](std::uint64_t value, const Segment& s) {
            return value < s.logical_start;
          });
      if (it == segments.begin()) {
        throw CorruptionError("internal segment index underflow");
      }
      --it;
      const std::uint64_t index =
          static_cast<std::uint64_t>(it - segments.begin());
      if (off < it->logical_start || off >= it->logical_start + it->len) {
        throw CorruptionError("logical offset is not covered by a segment");
      }
      const std::size_t pos =
          static_cast<std::size_t>(off - it->logical_start);
      const std::size_t ncopy = std::min<std::size_t>(
          len, static_cast<std::size_t>(it->len - pos));
      auto data = segment_data(index);
      std::memcpy(dst, data->data() + pos, ncopy);
      off += ncopy;
      dst += ncopy;
      len -= ncopy;
    }
  }

  // Best-effort header read used while rebuilding the record index.  It reads
  // only the chunk bytes containing the requested range.  If those bytes are
  // missing or the record header fails its CRC, the caller falls back to the
  // validating segment path, which also repairs the offending shard.
  bool read_logical_raw(std::uint64_t off, std::size_t len, std::byte* dst) {
    const std::uint64_t total = flushed_frame_end + pending.size();
    if (off > total || len > total - off) {
      return false;
    }
    while (len > 0) {
      if (off >= flushed_frame_end) {
        const std::size_t pos =
            static_cast<std::size_t>(off - flushed_frame_end);
        std::memcpy(dst, pending.data() + pos, len);
        return true;
      }
      auto it = std::upper_bound(
          segments.begin(), segments.end(), off,
          [](std::uint64_t value, const Segment& s) {
            return value < s.logical_start;
          });
      if (it == segments.begin()) {
        return false;
      }
      --it;
      const std::uint64_t index =
          static_cast<std::uint64_t>(it - segments.begin());
      if (off < it->logical_start || off >= it->logical_start + it->len) {
        return false;
      }
      const std::size_t pos =
          static_cast<std::size_t>(off - it->logical_start);

      {
        std::lock_guard<std::mutex> cache_lock(cache_mu);
        auto cached = cache.find(index);
        if (cached != cache.end()) {
          const std::size_t ncopy = std::min<std::size_t>(
              len, cached->second.data->size() - pos);
          std::memcpy(dst, cached->second.data->data() + pos, ncopy);
          off += ncopy;
          dst += ncopy;
          len -= ncopy;
          continue;
        }
      }

      const ChunkPosition location = locate_chunk(it->len, n, pos);
      const std::uint32_t shard = location.shard;
      const std::uint32_t chunk_off = location.offset;
      if (shard >= n) {
        return false;
      }
      const std::uint32_t chunk_len =
          data_chunk_len(it->len, shard, n);
      const std::size_t ncopy = std::min<std::size_t>(
          len, static_cast<std::size_t>(chunk_len - chunk_off));
      const std::uint64_t frame_off =
          frame_offsets[static_cast<std::size_t>(index) *
                            (static_cast<std::size_t>(n) + 1) +
                        shard];
      if (!pread_exact(fds[shard], dst, ncopy,
                       frame_off + kSegmentHeaderSize + chunk_off)) {
        return false;
      }
      off += ncopy;
      dst += ncopy;
      len -= ncopy;
    }
    return true;
  }

  void build_record_index() {
    records.clear();
    next_sequence = 0;
    std::uint64_t frame_off = 0;
    std::uint64_t payload_off = 0;
    std::array<std::byte, kRecordHeaderSize> hdr{};
    while (frame_off < committed_frame_end) {
      if (committed_frame_end - frame_off < kRecordHeaderSize) {
        throw CorruptionError("truncated record header at committed tail");
      }
      RecordHeader rh;
      bool header_ok =
          read_logical_raw(frame_off, hdr.size(), hdr.data()) &&
          decode_record_header(hdr.data(), rh);
      if (!header_ok) {
        read_logical(frame_off, hdr.size(), hdr.data());
        if (!decode_record_header(hdr.data(), rh)) {
          throw CorruptionError("invalid record header in committed data");
        }
      }
      const std::uint64_t record_size = kRecordHeaderSize + rh.payload_len;
      if (record_size > committed_frame_end - frame_off) {
        throw CorruptionError("record extends past committed data");
      }
      records.push_back(
          RecordEntry{payload_off, frame_off, rh.payload_len, rh.sequence});
      next_sequence = std::max(next_sequence, rh.sequence + 1);
      frame_off += record_size;
      payload_off += rh.payload_len;
    }
    if (payload_off != committed_payload_end) {
      throw CorruptionError("record index does not match committed size");
    }
  }

  std::vector<std::byte> read_record_payload(const RecordEntry& record) {
    std::vector<std::byte> payload(static_cast<std::size_t>(record.payload_len));
    if (record.payload_len == 0) {
      return payload;
    }
    read_logical(record.frame_offset + kRecordHeaderSize, payload.size(),
                 payload.data());
    return payload;
  }

  std::uint64_t append(std::span<const std::byte> payload) {
    std::unique_lock<std::shared_mutex> lock(mu);
    if (failed) {
      throw_failed();
    }
    try {
      const std::uint64_t off = append_locked(payload);
      if (opt.sync_on_append) {
        sync_locked();
      }
      return off;
    } catch (const std::exception& e) {
      fail(e.what());
      throw;
    } catch (...) {
      fail("append failed");
      throw;
    }
  }

  void sync() {
    std::unique_lock<std::shared_mutex> lock(mu);
    if (failed) {
      throw_failed();
    }
    try {
      sync_locked();
    } catch (const std::exception& e) {
      fail(e.what());
      throw;
    } catch (...) {
      fail("sync failed");
      throw;
    }
  }

  std::vector<std::byte> read(std::uint64_t offset, std::size_t length) {
    std::shared_lock<std::shared_mutex> lock(mu);
    if (failed) {
      throw_failed();
    }
    if (offset > append_payload_end) {
      throw std::out_of_range("read offset is beyond the end of the log");
    }
    const std::uint64_t available = append_payload_end - offset;
    length = static_cast<std::size_t>(
        std::min<std::uint64_t>(length, available));
    if (length == 0) {
      return {};
    }
    if (opt.verify_on_read) {
      refresh_shard_state();
    }

    auto it = std::lower_bound(
        records.begin(), records.end(), offset,
        [](const RecordEntry& record, std::uint64_t value) {
          return record.payload_offset + record.payload_len <= value;
        });

    std::vector<std::byte> out;
    out.reserve(length);
    std::uint64_t cursor = offset;
    std::size_t index = static_cast<std::size_t>(it - records.begin());
    while (out.size() < length && index < records.size()) {
      const RecordEntry& record = records[index++];
      if (record.payload_offset + record.payload_len <= cursor) {
        continue;
      }
      if (record.payload_len == 0) {
        continue;
      }
      if (cursor < record.payload_offset) {
        cursor = record.payload_offset;
      }
      const std::vector<std::byte> payload = read_record_payload(record);
      const std::uint64_t local = cursor - record.payload_offset;
      const std::uint64_t record_available =
          record.payload_len - local;
      const std::size_t take = static_cast<std::size_t>(
          std::min<std::uint64_t>(record_available, length - out.size()));
      out.insert(out.end(),
                 payload.begin() + static_cast<std::ptrdiff_t>(local),
                 payload.begin() + static_cast<std::ptrdiff_t>(local + take));
      cursor += take;
    }
    if (out.size() != length) {
      throw CorruptionError("record index is incomplete for read range");
    }
    return out;
  }

  std::vector<std::byte> read_record(std::uint64_t offset) {
    std::shared_lock<std::shared_mutex> lock(mu);
    if (failed) {
      throw_failed();
    }
    auto it = std::lower_bound(
        records.begin(), records.end(), offset,
        [](const RecordEntry& record, std::uint64_t value) {
          return record.payload_offset < value;
        });
    if (it == records.end() || it->payload_offset != offset) {
      throw std::out_of_range("no record starts at this offset");
    }
    if (opt.verify_on_read) {
      refresh_shard_state();
    }
    return read_record_payload(*it);
  }
};

Log::Log(const Options& options) : impl_(new Impl(options)) {}

Log::~Log() {
  if (impl_ != nullptr) {
    try {
      impl_->sync();
    } catch (...) {
    }
    delete impl_;
  }
}

std::uint64_t Log::Append(std::span<const std::byte> payload) {
  return impl_->append(payload);
}

std::uint64_t Log::Append(std::string_view payload) {
  if (payload.empty()) {
    return impl_->append({});
  }
  return impl_->append(std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(payload.data()), payload.size()));
}

std::uint64_t Log::AppendAndSync(std::span<const std::byte> payload) {
  const std::uint64_t offset = impl_->append(payload);
  impl_->sync();
  return offset;
}

std::uint64_t Log::AppendAndSync(std::string_view payload) {
  if (payload.empty()) {
    return AppendAndSync(std::span<const std::byte>{});
  }
  return AppendAndSync(std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(payload.data()), payload.size()));
}

void Log::Sync() { impl_->sync(); }

std::vector<std::byte> Log::Read(std::uint64_t offset, std::size_t length) {
  return impl_->read(offset, length);
}

std::vector<std::byte> Log::ReadRecord(std::uint64_t offset) {
  return impl_->read_record(offset);
}

std::uint64_t Log::Size() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mu);
  return impl_->append_payload_end;
}

std::uint64_t Log::CommittedSize() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mu);
  return impl_->committed_payload_end;
}

std::uint64_t Log::RecordCount() const {
  std::shared_lock<std::shared_mutex> lock(impl_->mu);
  return impl_->records.size();
}

std::uint32_t Log::DataShards() const { return impl_->n; }

std::uint32_t Log::StripeBytes() const { return impl_->stripe; }

}  // namespace hrelog
