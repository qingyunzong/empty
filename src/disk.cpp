#include "wtx/disk.hpp"

#include <cstring>

namespace wtx {

namespace {

void put_u32(std::string& out, std::uint32_t v) {
  char buf[4];
  std::memcpy(buf, &v, sizeof(buf));
  out.append(buf, sizeof(buf));
}

bool get_u32(const std::string& in, std::size_t* pos, std::uint32_t* v) {
  if (*pos + sizeof(std::uint32_t) > in.size()) {
    return false;
  }
  std::memcpy(v, in.data() + *pos, sizeof(std::uint32_t));
  *pos += sizeof(std::uint32_t);
  return true;
}

} // namespace

std::string serialize_kvs(const KvList& kvs) {
  std::string out;
  out.reserve(static_cast<std::size_t>(kvs_image_bytes(kvs)));
  put_u32(out, static_cast<std::uint32_t>(kvs.size()));
  for (const auto& kv : kvs) {
    put_u32(out, static_cast<std::uint32_t>(kv.first.size()));
    out.append(kv.first);
    put_u32(out, static_cast<std::uint32_t>(kv.second.size()));
    out.append(kv.second);
  }
  return out;
}

void deserialize_kvs(const std::string& blob, KvList& out) {
  out.clear();
  std::size_t pos = 0;
  std::uint32_t count = 0;
  if (!get_u32(blob, &pos, &count)) {
    return;
  }
  out.reserve(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint32_t klen = 0;
    std::uint32_t vlen = 0;
    if (!get_u32(blob, &pos, &klen) || pos + klen > blob.size()) {
      out.clear();
      return;
    }
    std::string key = blob.substr(pos, klen);
    pos += klen;
    if (!get_u32(blob, &pos, &vlen) || pos + vlen > blob.size()) {
      out.clear();
      return;
    }
    std::string val = blob.substr(pos, vlen);
    pos += vlen;
    out.emplace_back(std::move(key), std::move(val));
  }
}

std::uint64_t kvs_image_bytes(const KvList& kvs) {
  std::uint64_t total = sizeof(std::uint32_t);
  for (const auto& kv : kvs) {
    total += 2 * sizeof(std::uint32_t) +
             static_cast<std::uint64_t>(kv.first.size() + kv.second.size());
  }
  return total;
}

} // namespace wtx
