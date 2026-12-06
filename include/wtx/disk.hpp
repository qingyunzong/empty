#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wtx {

// Simulated block device: stores serialized page images by address. The
// engine never touches real files; tests can therefore run fully in-memory
// while still exercising the write/read page lifecycle.
class DiskManager {
public:
  std::uint64_t write(const std::string& blob) {
    std::lock_guard<std::mutex> lk(mtx_);
    const std::uint64_t addr = next_++;
    blobs_.emplace(addr, blob);
    return addr;
  }

  std::string read(std::uint64_t addr) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = blobs_.find(addr);
    return it == blobs_.end() ? std::string() : it->second;
  }

  std::size_t page_count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return blobs_.size();
  }

private:
  mutable std::mutex mtx_;
  std::unordered_map<std::uint64_t, std::string> blobs_;
  std::uint64_t next_ = 1;
};

using KvList = std::vector<std::pair<std::string, std::string>>;

std::string serialize_kvs(const KvList& kvs);
void deserialize_kvs(const std::string& blob, KvList& out);
std::uint64_t kvs_image_bytes(const KvList& kvs);

} // namespace wtx
