#ifndef DHT_BRICK_HPP
#define DHT_BRICK_HPP

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "dht/layout.hpp"

namespace dht {

// POSIX-ish file attributes migrated alongside the payload bytes.
struct FileAttrs {
  std::uint32_t mode = 0U;
  std::uint32_t uid = 0U;
  std::uint32_t gid = 0U;
  std::uint64_t mtime_ms = 0U;
};

enum class ObjectKind {
  // Regular file holding the authoritative payload (a cached copy).
  kData,
  // Zero-byte sticky placeholder carrying trusted.glusterfs.dht.linkto.
  kLinkto,
  // Half-staged rebalance payload, keyed "<path>" + kRebalanceTmpSuffix.
  kStaging,
};

struct StoredObject {
  ObjectKind kind = ObjectKind::kData;
  std::string payload;
  FileAttrs attrs{};
  // For kLinkto: the brick the lookup must be forwarded to.
  SubvolId link_target = kInvalidSubvol;
  // For kLinkto: namespace sequence captured when the pointer was created.
  // A pointer whose generation lags the current file generation is stale.
  std::uint64_t link_gen = 0U;
  // Monotonic per-file version bumped on every payload mutation; used by the
  // rebalancer to abort/resync against concurrent append writers.
  std::uint64_t version = 0U;
};

// Simulated single brick node. All methods are internally synchronized and
// const-callable (the monitor pattern) so the routing layer can hold const
// brick references while still healing stale entries.
class Brick {
 public:
  explicit Brick(SubvolId id);

  SubvolId id() const noexcept { return id_; }

  bool put_data(const std::string& path, std::string payload,
                FileAttrs attrs, std::uint64_t version) const;
  bool put_linkto(const std::string& path, SubvolId target,
                  std::uint64_t link_gen, FileAttrs sticky_attrs) const;
  bool put_staging(const std::string& key, StoredObject object) const;

  std::optional<StoredObject> get(const std::string& path) const;
  bool exists(const std::string& path) const;
  bool erase(const std::string& path) const;

  // Append bytes under the brick lock; returns the new size/version, or
  // std::nullopt when the path is missing / not a data object.
  struct AppendResult {
    std::uint64_t size = 0U;
    std::uint64_t version = 0U;
  };
  std::optional<AppendResult> append(const std::string& path,
                                     const std::string& chunk) const;

  // Rename within the same brick; fails if the destination already exists.
  bool local_rename(const std::string& from, const std::string& to) const;

  std::vector<std::pair<std::string, StoredObject>> list_data() const;
  std::size_t object_count() const;
  std::size_t staging_count() const;
  std::size_t purge_staging() const;

 private:
  SubvolId id_;
  mutable std::mutex mutex_;
  mutable std::unordered_map<std::string, StoredObject> objects_;
};

}  // namespace dht

#endif  // DHT_BRICK_HPP
