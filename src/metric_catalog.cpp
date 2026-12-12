#include "metric_catalog.hpp"

#include <algorithm>
#include <mutex>
#include <vector>

#include "codec.hpp"
#include "crc32.hpp"
#include "format.hpp"

namespace metric_downsample {

MetricCatalog::MetricCatalog(const std::filesystem::path& log_path) {
  std::filesystem::create_directories(log_path.parent_path());
  log_fd_.reset(file_util::open_file(
      log_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644));
  recover();
}

std::uint64_t MetricCatalog::get_or_create_id(std::string_view name) {
  {
    std::shared_lock lock(mutex_);
    auto found = by_name_.find(name);
    if (found != by_name_.end()) {
      return found->second;
    }
  }

  std::unique_lock lock(mutex_);
  auto found = by_name_.find(name);
  if (found != by_name_.end()) {
    return found->second;
  }

  const std::uint64_t metric_id = next_id_++;
  append_metric(metric_id, name);
  by_name_.emplace(std::string(name), metric_id);
  by_id_.emplace(metric_id, std::string(name));
  return metric_id;
}

bool MetricCatalog::try_get_id(std::string_view name,
                               std::uint64_t& metric_id) const {
  std::shared_lock lock(mutex_);
  auto found = by_name_.find(name);
  if (found == by_name_.end()) return false;
  metric_id = found->second;
  return true;
}

std::size_t MetricCatalog::size() const {
  std::shared_lock lock(mutex_);
  return by_name_.size();
}

void MetricCatalog::sync() { file_util::fsync_fd(log_fd_.get()); }

void MetricCatalog::recover() {
  const std::uint64_t file_size = file_util::file_size(log_fd_.get());
  std::uint64_t offset = 0;

  while (offset < file_size) {
    format::FrameHeader header{};
    if (!file_util::pread_exact(log_fd_.get(), &header, sizeof(header),
                                offset)) {
      break;
    }
    if (header.magic != format::kMetaMagic ||
        header.payload_size > (1U << 20)) {
      break;
    }

    const std::uint64_t payload_offset = offset + sizeof(header);
    std::vector<std::uint8_t> payload(header.payload_size);
    if (header.payload_size != 0 &&
        !file_util::pread_exact(log_fd_.get(), payload.data(),
                                 payload.size(), payload_offset)) {
      break;
    }

    const std::uint32_t actual_crc =
        crc32::compute(payload.data(), payload.size());
    if (actual_crc != header.payload_crc32) {
      break;
    }

    codec::Reader reader(payload);
    std::uint64_t metric_id = 0;
    std::string name;
    if (!reader.read_u64(metric_id) || !reader.read_string(name) ||
        !reader.eof() || name.empty()) {
      break;
    }

    by_name_.emplace(name, metric_id);
    by_id_.emplace(metric_id, name);
    next_id_ = std::max(next_id_, metric_id + 1);
    offset = payload_offset + header.payload_size;
  }

  if (offset != file_size) {
    file_util::truncate_file(log_fd_.get(), offset);
  }
  log_end_offset_ = offset;
}

void MetricCatalog::append_metric(std::uint64_t metric_id,
                                  std::string_view name) {
  codec::Writer writer;
  writer.put_u64(metric_id);
  writer.put_string(name);
  std::vector<std::uint8_t> payload = writer.take();

  format::FrameHeader header{};
  header.magic = format::kMetaMagic;
  header.payload_size = static_cast<std::uint32_t>(payload.size());
  header.payload_crc32 = crc32::compute(payload.data(), payload.size());
  header.flags = 0;

  std::vector<std::uint8_t> frame;
  frame.reserve(sizeof(header) + payload.size());
  const auto* header_bytes = reinterpret_cast<const std::uint8_t*>(&header);
  frame.insert(frame.end(), header_bytes, header_bytes + sizeof(header));
  frame.insert(frame.end(), payload.begin(), payload.end());

  file_util::pwrite_all(log_fd_.get(), frame.data(), frame.size(),
                        log_end_offset_);
  log_end_offset_ += frame.size();
}

}  // namespace metric_downsample
