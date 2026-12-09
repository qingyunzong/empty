#include "lve/meta_journal.hpp"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstring>

#include "lve/codec.hpp"
#include "lve/crash_hooks.hpp"
#include "lve/crc32.hpp"
#include "lve/file_util.hpp"

namespace lve {

MetaJournal::MetaJournal(std::filesystem::path path) : path_(std::move(path)) {}

MetaJournal::~MetaJournal() {
  if (fd_ >= 0) {
    ::close(fd_);
  }
}

void MetaJournal::open() {
  file_util::ensure_directory(path_.parent_path());
  fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd_ < 0) {
    throw LveError("open journal failed: " + path_.string() + ": " + std::strerror(errno));
  }
  const std::vector<JournalEntry> existing = replay(path_);
  for (const JournalEntry& entry : existing) {
    sequence_ = std::max(sequence_, entry.sequence);
  }
}

void MetaJournal::sync() {
  if (fd_ >= 0) {
    file_util::fsync_fd(fd_);
  }
}

void MetaJournal::append(const JournalEntry& entry) {
  if (fd_ < 0) {
    throw LveError("journal is not open");
  }
  JournalEntry framed = entry;
  framed.sequence = ++sequence_;

  std::vector<std::byte> frame;
  frame.reserve(kFrameSize);
  codec::put_u32(frame, 0);  // length placeholder
  codec::put_u32(frame, static_cast<std::uint32_t>(framed.type));
  codec::put_u64(frame, framed.sequence);
  codec::put_u64(frame, framed.migration_id);
  codec::put_u64(frame, framed.segment_id);
  codec::put_u64(frame, framed.record_id);
  codec::put_u64(frame, framed.key);
  codec::put_u64(frame, framed.old_record_id);
  codec::put_u64(frame, framed.new_record_id);
  codec::put_u64(frame, framed.value);
  codec::put_u64(frame, framed.checksum);
  codec::write_u32_at(frame, 0, static_cast<std::uint32_t>(kFrameSize));
  const std::uint32_t crc = crc32_ieee(frame);
  codec::put_u32(frame, crc);

  LVE_CRASH_POINT("journal:before_append");
  file_util::write_all(fd_, frame);
  LVE_CRASH_POINT("journal:after_write");
  sync();
  LVE_CRASH_POINT("journal:after_fsync");
}

std::vector<JournalEntry> MetaJournal::replay(const std::filesystem::path& path,
                                              RecoveryReport* report) {
  std::vector<JournalEntry> entries;
  std::error_code error;
  if (!std::filesystem::exists(path, error)) {
    return entries;
  }
  const std::vector<std::byte> bytes = file_util::read_all(path);
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    if (bytes.size() - offset < 4) {
      if (report) {
        report->torn_tail_bytes += bytes.size() - offset;
      }
      break;
    }
    const std::uint32_t frame_length = codec::get_u32(bytes, offset);
    if (frame_length < kFrameSize || frame_length > 1U << 20) {
      if (report) {
        ++report->journal_corrupt_frames;
        report->torn_tail_bytes += bytes.size() - offset;
      }
      break;
    }
    if (bytes.size() - offset < frame_length) {
      if (report) {
        report->torn_tail_bytes += bytes.size() - offset;
      }
      break;
    }
    const std::span<const std::byte> frame(bytes.data() + offset, frame_length);
    const std::uint32_t stored_crc = codec::get_u32(frame, frame_length - 4);
    const std::uint32_t actual_crc = crc32_ieee(frame.subspan(0, frame_length - 4));
    if (stored_crc != actual_crc) {
      if (report) {
        ++report->journal_corrupt_frames;
        report->torn_tail_bytes += bytes.size() - offset;
      }
      break;
    }

    JournalEntry entry;
    entry.type = static_cast<JournalType>(codec::get_u32(frame, 4));
    entry.sequence = codec::get_u64(frame, 8);
    entry.migration_id = codec::get_u64(frame, 16);
    entry.segment_id = codec::get_u64(frame, 24);
    entry.record_id = codec::get_u64(frame, 32);
    entry.key = codec::get_u64(frame, 40);
    entry.old_record_id = codec::get_u64(frame, 48);
    entry.new_record_id = codec::get_u64(frame, 56);
    entry.value = codec::get_u64(frame, 64);
    entry.checksum = codec::get_u64(frame, 72);
    entries.push_back(entry);
    if (report) {
      ++report->journal_records;
    }
    offset += frame_length;
  }
  return entries;
}

}  // namespace lve
