#include "disk.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace ttlstore::detail {
namespace {

constexpr std::array<std::uint8_t, 8> kManifestMagic{'T', 'T', 'L', 'M', 'A', 'N', '0', '1'};
constexpr std::array<std::uint8_t, 8> kSegmentMagic{'T', 'T', 'L', 'S', 'E', 'G', '0', '1'};
constexpr std::array<std::uint8_t, 8> kWalMagic{'T', 'T', 'L', 'W', 'A', 'L', '0', '1'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint64_t kWalHeaderSize = 12;

[[nodiscard]] const std::array<std::uint32_t, 256>& crc_table() {
  static const auto table = [] {
    std::array<std::uint32_t, 256> values{};
    for (std::uint32_t i = 0; i < 256; ++i) {
      std::uint32_t c = i;
      for (int bit = 0; bit < 8; ++bit) {
        c = (c & 1U) != 0U ? 0xEDB88320U ^ (c >> 1U) : c >> 1U;
      }
      values[i] = c;
    }
    return values;
  }();
  return table;
}

[[nodiscard]] std::uint32_t crc32_update(std::uint32_t crc, const std::uint8_t* data,
                                         std::size_t size) {
  for (std::size_t i = 0; i < size; ++i) {
    crc = crc_table()[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8U);
  }
  return crc;
}

[[nodiscard]] std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
  return crc32_update(0xFFFFFFFFU, data, size) ^ 0xFFFFFFFFU;
}

void append_u8(std::vector<std::uint8_t>& out, std::uint8_t value) {
  out.push_back(value);
}

void append_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
  }
}

void append_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
  }
}

void append_i64(std::vector<std::uint8_t>& out, std::int64_t value) {
  append_u64(out, static_cast<std::uint64_t>(value));
}

void store_u32(std::uint8_t* out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out[shift / 8] = static_cast<std::uint8_t>((value >> shift) & 0xFFU);
  }
}

void store_u64(std::uint8_t* out, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    out[shift / 8] = static_cast<std::uint8_t>((value >> shift) & 0xFFU);
  }
}

void store_i64(std::uint8_t* out, std::int64_t value) {
  store_u64(out, static_cast<std::uint64_t>(value));
}

void append_bytes(std::vector<std::uint8_t>& out, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  out.insert(out.end(), bytes, bytes + size);
}

[[nodiscard]] std::uint32_t read_u32(const std::uint8_t* data) {
  return static_cast<std::uint32_t>(data[0]) |
         (static_cast<std::uint32_t>(data[1]) << 8U) |
         (static_cast<std::uint32_t>(data[2]) << 16U) |
         (static_cast<std::uint32_t>(data[3]) << 24U);
}

[[nodiscard]] std::uint64_t read_u64(const std::uint8_t* data) {
  std::uint64_t value = 0;
  for (int i = 7; i >= 0; --i) {
    value = (value << 8U) | data[i];
  }
  return value;
}

[[nodiscard]] std::int64_t read_i64(const std::uint8_t* data) {
  return static_cast<std::int64_t>(read_u64(data));
}

void write_all_fd(int fd, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  std::size_t written = 0;
  while (written < size) {
    const auto rc = ::write(fd, bytes + written, size - written);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw std::runtime_error(std::string("write failed: ") + std::strerror(errno));
    }
    if (rc == 0) {
      throw std::runtime_error("write returned zero");
    }
    written += static_cast<std::size_t>(rc);
  }
}

[[nodiscard]] std::vector<std::uint8_t> read_file(const std::filesystem::path& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("open for read failed: " + path.string() + ": " +
                             std::strerror(errno));
  }
  struct Closer {
    int fd;
    ~Closer() { ::close(fd); }
  } closer{fd};

  ::lseek(fd, 0, SEEK_END);
  const auto size = ::lseek(fd, 0, SEEK_CUR);
  if (size < 0) {
    throw std::runtime_error("lseek failed: " + path.string());
  }
  ::lseek(fd, 0, SEEK_SET);
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  std::size_t read = 0;
  while (read < bytes.size()) {
    const auto rc = ::read(fd, bytes.data() + read, bytes.size() - read);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw std::runtime_error("read failed: " + path.string());
    }
    if (rc == 0) {
      bytes.resize(read);
      break;
    }
    read += static_cast<std::size_t>(rc);
  }
  return bytes;
}

void serialize_stats(std::vector<std::uint8_t>& out, const SegmentStats& stats) {
  append_i64(out, stats.min_timestamp);
  append_i64(out, stats.max_timestamp);
  append_i64(out, stats.min_expire);
  append_i64(out, stats.max_expire);
  append_u64(out, stats.min_seq);
  append_u64(out, stats.max_seq);
  append_u64(out, static_cast<std::uint64_t>(stats.entry_count));
}

[[nodiscard]] SegmentStats deserialize_stats(const std::uint8_t* data) {
  SegmentStats stats;
  stats.min_timestamp = read_i64(data);
  stats.max_timestamp = read_i64(data + 8);
  stats.min_expire = read_i64(data + 16);
  stats.max_expire = read_i64(data + 24);
  stats.min_seq = read_u64(data + 32);
  stats.max_seq = read_u64(data + 40);
  stats.entry_count = static_cast<std::size_t>(read_u64(data + 48));
  return stats;
}

[[nodiscard]] bool same_stats(const SegmentStats& a, const SegmentStats& b) {
  return a.min_timestamp == b.min_timestamp && a.max_timestamp == b.max_timestamp &&
         a.min_expire == b.min_expire && a.max_expire == b.max_expire &&
         a.min_seq == b.min_seq && a.max_seq == b.max_seq && a.entry_count == b.entry_count;
}

[[nodiscard]] bool has_name_prefix(std::string_view name, std::string_view prefix) {
  return name.size() >= prefix.size() && name.substr(0, prefix.size()) == prefix;
}

[[nodiscard]] bool has_suffix(std::string_view name, std::string_view suffix) {
  return name.size() >= suffix.size() &&
         name.substr(name.size() - suffix.size()) == suffix;
}

}  // namespace

DiskBackend::DiskBackend(std::filesystem::path directory, bool sync_writes,
                         FailPointHook failpoint)
    : directory_(std::move(directory)),
      manifest_path_(directory_ / "manifest.dat"),
      wal_path_(directory_ / "wal.log"),
      sync_writes_(sync_writes),
      failpoint_(std::move(failpoint)) {}

DiskBackend::~DiskBackend() { close_wal(); }

void DiskBackend::maybe_fail(FailPoint point) const {
  if (failpoint_) {
    failpoint_(point);
  }
}

std::filesystem::path DiskBackend::segment_path(SegmentId id) const {
  return directory_ / ("seg-" + std::to_string(id) + ".dat");
}

RecoveredState DiskBackend::recover() {
  std::filesystem::create_directories(directory_);

  RecoveredState state;
  std::set<SegmentId> referenced;

  if (std::filesystem::exists(manifest_path_)) {
    auto bytes = read_file(manifest_path_);
    if (bytes.size() < 8 + 4 + 36 + 4) {
      throw std::runtime_error("manifest is truncated");
    }
    if (!std::equal(kManifestMagic.begin(), kManifestMagic.end(), bytes.begin())) {
      throw std::runtime_error("manifest magic mismatch");
    }
    const auto version = read_u32(bytes.data() + 8);
    if (version != kFormatVersion) {
      throw std::runtime_error("unsupported manifest version");
    }
    const auto payload_end = bytes.size() - 4;
    const auto expected_crc = read_u32(bytes.data() + payload_end);
    if (crc32(bytes.data(), payload_end) != expected_crc) {
      throw std::runtime_error("manifest checksum mismatch");
    }

    const std::uint8_t* p = bytes.data() + 12;
    state.had_manifest = true;
    state.manifest.generation = read_u64(p);
    state.manifest.last_seq = read_u64(p + 8);
    state.manifest.checkpoint_seq = read_u64(p + 16);
    state.manifest.next_id = read_u64(p + 24);
    const auto record_count = read_u32(p + 32);
    p += 36;

    for (std::uint32_t i = 0; i < record_count; ++i) {
      if (static_cast<std::size_t>(p - bytes.data()) + 67 > payload_end) {
        throw std::runtime_error("manifest record is truncated");
      }
      SegmentInfo info;
      info.id = read_u64(p);
      info.segment_class = static_cast<SegmentClass>(p[8]);
      info.state = static_cast<SegmentState>(p[9]);
      info.has_artifact = p[10] != 0;
      info.stats = deserialize_stats(p + 11);
      p += 11 + 56;

      referenced.insert(info.id);
      if (!info.has_artifact) {
        throw std::runtime_error("persisted segment is missing an artifact");
      }
      const auto path = segment_path(info.id);
      if (!std::filesystem::exists(path)) {
        throw std::runtime_error("segment artifact is missing: " + path.string());
      }
      auto bytes_seg = read_file(path);
      if (bytes_seg.size() < 8 + 4 + 8 + 8 + 4) {
        throw std::runtime_error("segment artifact is truncated");
      }
      if (!std::equal(kSegmentMagic.begin(), kSegmentMagic.end(), bytes_seg.begin())) {
        throw std::runtime_error("segment magic mismatch");
      }
      if (read_u32(bytes_seg.data() + 8) != kFormatVersion) {
        throw std::runtime_error("unsupported segment version");
      }
      if (read_u64(bytes_seg.data() + 12) != info.id) {
        throw std::runtime_error("segment id mismatch");
      }
      const auto count = static_cast<std::size_t>(read_u64(bytes_seg.data() + 20));
      const auto payload_end_seg = bytes_seg.size() - 4;
      if (read_u32(bytes_seg.data() + payload_end_seg) !=
          crc32(bytes_seg.data(), payload_end_seg)) {
        throw std::runtime_error("segment checksum mismatch");
      }
      std::vector<Entry> entries;
      entries.reserve(count);
      const std::uint8_t* q = bytes_seg.data() + 28;
      const std::uint8_t* const end = bytes_seg.data() + payload_end_seg;
      for (std::size_t j = 0; j < count; ++j) {
        if (q + 32 > end) {
          throw std::runtime_error("segment entry is truncated");
        }
        Entry entry;
        entry.seq = read_u64(q);
        entry.timestamp = read_i64(q + 8);
        entry.expire_at = read_i64(q + 16);
        const auto key_len = static_cast<std::size_t>(read_u32(q + 24));
        const auto value_len = static_cast<std::size_t>(read_u32(q + 28));
        q += 32;
        if (q + key_len + value_len > end) {
          throw std::runtime_error("segment payload is truncated");
        }
        entry.key.assign(reinterpret_cast<const char*>(q), key_len);
        q += key_len;
        entry.value.assign(reinterpret_cast<const char*>(q), value_len);
        q += value_len;
        entries.push_back(std::move(entry));
      }
      auto data = std::make_shared<SegmentData>(info.id, std::move(entries));
      if (!same_stats(info.stats, data->stats())) {
        throw std::runtime_error("segment metadata statistics mismatch");
      }
      info.stats = data->stats();
      state.manifest.records.push_back(info);
      state.segments.emplace(info.id, std::move(data));
    }
  }

  if (std::filesystem::exists(wal_path_)) {
    auto bytes = read_file(wal_path_);
    std::size_t valid_offset = 0;
    if (bytes.size() >= kWalHeaderSize &&
        std::equal(kWalMagic.begin(), kWalMagic.end(), bytes.begin()) &&
        read_u32(bytes.data() + 8) == kFormatVersion) {
      valid_offset = kWalHeaderSize;
      std::size_t offset = kWalHeaderSize;
      while (offset + 32 <= bytes.size()) {
        const auto* q = bytes.data() + offset;
        const auto key_len = static_cast<std::size_t>(read_u32(q + 24));
        const auto value_len = static_cast<std::size_t>(read_u32(q + 28));
        const std::size_t record_size = 32 + key_len + value_len + 4;
        if (record_size > bytes.size() - offset) {
          break;
        }
        const auto stored_crc = read_u32(q + 32 + key_len + value_len);
        if (stored_crc != crc32(q, 32 + key_len + value_len)) {
          break;
        }
        Entry entry;
        entry.seq = read_u64(q);
        entry.timestamp = read_i64(q + 8);
        entry.expire_at = read_i64(q + 16);
        entry.key.assign(reinterpret_cast<const char*>(q + 32), key_len);
        entry.value.assign(reinterpret_cast<const char*>(q + 32 + key_len), value_len);
        state.max_wal_seq = std::max(state.max_wal_seq, entry.seq);
        state.wal_records.push_back(std::move(entry));
        offset += record_size;
        valid_offset = offset;
      }
    }
    if (valid_offset < bytes.size()) {
      truncate_wal_at(valid_offset);
    }
  }

  cleanup_orphans(referenced);
  open_wal();
  return state;
}

void DiskBackend::open_wal() {
  close_wal();
  wal_fd_ = ::open(wal_path_.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (wal_fd_ < 0) {
    throw std::runtime_error("cannot open WAL: " + wal_path_.string() + ": " +
                             std::strerror(errno));
  }
  const auto size = std::filesystem::file_size(wal_path_);
  if (size < kWalHeaderSize) {
    std::vector<std::uint8_t> header;
    header.insert(header.end(), kWalMagic.begin(), kWalMagic.end());
    append_u32(header, kFormatVersion);
    write_all_fd(wal_fd_, header.data(), header.size());
    if (sync_writes_) {
      ::fsync(wal_fd_);
    }
    wal_end_ = kWalHeaderSize;
  } else {
    wal_end_ = size;
  }
  ::lseek(wal_fd_, 0, SEEK_END);
}

void DiskBackend::close_wal() {
  if (wal_fd_ >= 0) {
    ::close(wal_fd_);
    wal_fd_ = -1;
  }
}

void DiskBackend::truncate_wal_at(std::uint64_t offset) {
  const int fd = ::open(wal_path_.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("cannot open WAL for truncation: " + wal_path_.string());
  }
  struct Closer {
    int fd;
    ~Closer() { ::close(fd); }
  } closer{fd};
  if (::ftruncate(fd, static_cast<off_t>(offset)) != 0) {
    throw std::runtime_error("cannot truncate WAL: " + wal_path_.string());
  }
  if (sync_writes_) {
    ::fsync(fd);
  }
}

void DiskBackend::append_wal(const Entry& entry) {
  if (wal_fd_ < 0) {
    throw std::runtime_error("WAL is not open");
  }
  if (entry.key.size() > std::numeric_limits<std::uint32_t>::max() ||
      entry.value.size() > std::numeric_limits<std::uint32_t>::max()) {
    throw std::runtime_error("WAL entry is too large");
  }

  std::array<std::uint8_t, 32> header{};
  store_u64(header.data(), entry.seq);
  store_i64(header.data() + 8, entry.timestamp);
  store_i64(header.data() + 16, entry.expire_at);
  store_u32(header.data() + 24, static_cast<std::uint32_t>(entry.key.size()));
  store_u32(header.data() + 28, static_cast<std::uint32_t>(entry.value.size()));

  std::uint32_t crc = 0xFFFFFFFFU;
  crc = crc32_update(crc, header.data(), header.size());
  crc = crc32_update(crc, reinterpret_cast<const std::uint8_t*>(entry.key.data()),
                     entry.key.size());
  crc = crc32_update(crc, reinterpret_cast<const std::uint8_t*>(entry.value.data()),
                     entry.value.size());
  crc ^= 0xFFFFFFFFU;

  std::array<std::uint8_t, 4> crc_bytes{};
  store_u32(crc_bytes.data(), crc);
  write_all_fd(wal_fd_, header.data(), header.size());
  write_all_fd(wal_fd_, entry.key.data(), entry.key.size());
  write_all_fd(wal_fd_, entry.value.data(), entry.value.size());
  write_all_fd(wal_fd_, crc_bytes.data(), crc_bytes.size());
  if (sync_writes_) {
    ::fsync(wal_fd_);
  }
  wal_end_ += header.size() + entry.key.size() + entry.value.size() + crc_bytes.size();
}

void DiskBackend::checkpoint_wal() {
  if (wal_fd_ < 0) {
    return;
  }
  maybe_fail(FailPoint::BeforeWalCheckpoint);
  if (::ftruncate(wal_fd_, static_cast<off_t>(kWalHeaderSize)) != 0) {
    throw std::runtime_error("WAL checkpoint truncate failed");
  }
  ::lseek(wal_fd_, 0, SEEK_END);
  if (sync_writes_) {
    ::fsync(wal_fd_);
  }
  wal_end_ = kWalHeaderSize;
  maybe_fail(FailPoint::AfterWalCheckpoint);
}

void DiskBackend::write_file_durable(const std::filesystem::path& path,
                                     const std::vector<std::uint8_t>& bytes) const {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    throw std::runtime_error("cannot create " + path.string() + ": " +
                             std::strerror(errno));
  }
  struct Closer {
    int fd;
    ~Closer() { ::close(fd); }
  } closer{fd};
  write_all_fd(fd, bytes.data(), bytes.size());
  if (sync_writes_) {
    if (::fsync(fd) != 0) {
      throw std::runtime_error("fsync failed: " + path.string());
    }
  }
}

void DiskBackend::write_segment(const SegmentData& segment) {
  std::vector<std::uint8_t> bytes;
  const auto& entries = segment.entries();
  std::size_t payload_size = 0;
  for (const auto& entry : entries) {
    payload_size += 32 + entry.key.size() + entry.value.size();
  }
  bytes.reserve(28 + payload_size + 4);
  bytes.insert(bytes.end(), kSegmentMagic.begin(), kSegmentMagic.end());
  append_u32(bytes, kFormatVersion);
  append_u64(bytes, segment.id());
  append_u64(bytes, static_cast<std::uint64_t>(entries.size()));
  for (const auto& entry : entries) {
    append_u64(bytes, entry.seq);
    append_i64(bytes, entry.timestamp);
    append_i64(bytes, entry.expire_at);
    append_u32(bytes, static_cast<std::uint32_t>(entry.key.size()));
    append_u32(bytes, static_cast<std::uint32_t>(entry.value.size()));
    append_bytes(bytes, entry.key.data(), entry.key.size());
    append_bytes(bytes, entry.value.data(), entry.value.size());
  }
  const auto crc = crc32(bytes.data(), bytes.size());
  append_u32(bytes, crc);

  const auto temp_path = directory_ / ("seg-" + std::to_string(segment.id()) + ".tmp");
  write_file_durable(temp_path, bytes);
  maybe_fail(FailPoint::SegmentTempWritten);
  const auto final_path = segment_path(segment.id());
  if (::rename(temp_path.c_str(), final_path.c_str()) != 0) {
    throw std::runtime_error("cannot commit segment artifact " + final_path.string() + ": " +
                             std::strerror(errno));
  }
  sync_directory();
  maybe_fail(FailPoint::SegmentRenamed);
}

void DiskBackend::write_manifest(const ManifestData& manifest) {
  std::vector<std::uint8_t> bytes;
  bytes.reserve(12 + 36 + manifest.records.size() * 67 + 4);
  bytes.insert(bytes.end(), kManifestMagic.begin(), kManifestMagic.end());
  append_u32(bytes, kFormatVersion);
  append_u64(bytes, manifest.generation);
  append_u64(bytes, manifest.last_seq);
  append_u64(bytes, manifest.checkpoint_seq);
  append_u64(bytes, manifest.next_id);
  append_u32(bytes, static_cast<std::uint32_t>(manifest.records.size()));
  for (const auto& info : manifest.records) {
    append_u64(bytes, info.id);
    append_u8(bytes, static_cast<std::uint8_t>(info.segment_class));
    append_u8(bytes, static_cast<std::uint8_t>(info.state));
    append_u8(bytes, info.has_artifact ? 1 : 0);
    serialize_stats(bytes, info.stats);
  }
  const auto crc = crc32(bytes.data(), bytes.size());
  append_u32(bytes, crc);

  const auto temp_path = directory_ / "manifest.tmp";
  write_file_durable(temp_path, bytes);
  maybe_fail(FailPoint::BeforeManifestCommit);
  if (::rename(temp_path.c_str(), manifest_path_.c_str()) != 0) {
    throw std::runtime_error("cannot commit manifest: " + std::string(std::strerror(errno)));
  }
  sync_directory();
  maybe_fail(FailPoint::AfterManifestCommit);
}

void DiskBackend::remove_segment_artifact(SegmentId id) {
  maybe_fail(FailPoint::BeforeArtifactRemoval);
  const auto path = segment_path(id);
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    throw std::runtime_error("cannot remove " + path.string() + ": " +
                             std::strerror(errno));
  }
}

void DiskBackend::cleanup_orphans(const std::set<SegmentId>& referenced) {
  for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    const auto name = entry.path().filename().string();
    if (has_suffix(name, ".tmp")) {
      ::unlink(entry.path().c_str());
      continue;
    }
    if (!has_name_prefix(name, "seg-") || !has_suffix(name, ".dat")) {
      continue;
    }
    const auto id_text = name.substr(4, name.size() - 4 - 4);
    try {
      const auto id = static_cast<SegmentId>(std::stoull(id_text));
      if (referenced.find(id) == referenced.end()) {
        ::unlink(entry.path().c_str());
      }
    } catch (const std::exception&) {
      ::unlink(entry.path().c_str());
    }
  }
  sync_directory();
}

void DiskBackend::sync_directory() const {
  const int fd = ::open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    if (sync_writes_) {
      throw std::runtime_error("cannot open data directory for fsync");
    }
    return;
  }
  if (sync_writes_) {
    ::fsync(fd);
  }
  ::close(fd);
}

}  // namespace ttlstore::detail
