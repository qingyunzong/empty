#ifndef DHT_DHT_HPP
#define DHT_DHT_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "dht/brick.hpp"
#include "dht/hash.hpp"
#include "dht/layout.hpp"

namespace dht {

// xattr name and staging suffix mirroring GlusterFS on-disk conventions.
inline constexpr const char* kLinktoXattrName =
    "trusted.glusterfs.dht.linkto";
inline constexpr const char* kRebalanceTmpSuffix =
    ".glusterfs-dht-migrate.tmp";

// Sticky zero-byte linkto placeholder: regular file bits + S_ISVTX + 0o444.
inline constexpr std::uint32_t kStickyLinktoMode = 01644U;

class DhtVolume;

namespace detail {
// Test-only seam, defined after DhtVolume. Injects a linkto on the hashed
// brick of a path, reproducing dangling / generation-drift race pointers.
void inject_linkto_for_test(::dht::DhtVolume& volume,
                            const std::string& path, SubvolId target,
                            std::uint64_t link_gen);
// Test-only seam: place an authoritative data object on an arbitrary brick,
// modelling payload that stayed cached after a fix-layout/rename race.
void inject_data_for_test(::dht::DhtVolume& volume, const std::string& path,
                          SubvolId brick, std::uint64_t generation);
// Test-only seam: force an arbitrary (possibly corrupt) layout into the
// volume so the runtime anomaly detector/self-heal path can be exercised.
void force_layout_for_test(::dht::DhtVolume& volume, const Layout& layout);
}  // namespace detail

// Resolved position of a logical path.
struct Location {
  // Brick holding the authoritative payload (kInvalidSubvol when absent).
  SubvolId cached = kInvalidSubvol;
  // Brick that owns the name hash under the current layout generation.
  SubvolId hashed = kInvalidSubvol;
  // Brick carrying the linkto that forwarded the lookup, if any.
  SubvolId via_linkto_on = kInvalidSubvol;
  // Number of linkto forwards performed (0 = direct hit).
  unsigned hops = 0U;
  bool found() const noexcept { return cached != kInvalidSubvol; }
  bool forwarded() const noexcept { return hops > 0U; }
};

enum class OpStatus {
  kOk,
  kNotFound,
  kExists,
  kBusy,        // concurrent mutation; rebalance must retry/resync
  kConflict,    // duplicate owner candidate; refused to avoid ghost data
  kNoop,        // file already placed on its hashed subvolume
  kLayoutError,
};

struct OpResult {
  OpStatus status = OpStatus::kOk;
  Location location{};
  std::uint64_t version = 0U;
  std::uint64_t size = 0U;
  // Number of stale/dangling linkto pointers reclaimed by this operation.
  std::size_t stale_links_removed = 0U;
};

struct ReadOutcome {
  OpStatus status = OpStatus::kNotFound;
  Location location{};
  std::optional<StoredObject> object;
};

struct RebalanceStats {
  std::size_t scanned = 0U;
  std::size_t migrated = 0U;
  std::size_t already_placed = 0U;
  std::size_t retried_busy = 0U;
  std::size_t conflicts = 0U;
  std::size_t stale_links_removed = 0U;
  std::size_t staging_purged = 0U;
  std::uint64_t layout_gen = 0U;
  unsigned passes = 0U;
};

// Embeddable in-memory DHT routing volume. Thread-safe: every public
// operation takes a per-path lock (so distinct paths run in parallel) and
// then a short metadata lock; brick payloads have their own monitor locks.
class DhtVolume {
 public:
  explicit DhtVolume(std::size_t initial_bricks);

  std::size_t brick_count() const;
  std::uint64_t layout_generation() const;
  Layout layout_snapshot() const;
  LayoutReport check_layout() const;

  // Force anomaly detection + self-healing of the directory layout.
  // Returns true when a broken layout was rebuilt.
  bool heal_layout_if_needed();

  // Online add-brick: install a freshly balanced full-ring layout with a
  // bumped generation. Payload bytes stay on their old (now cached) bricks.
  void add_bricks(std::size_t count);

  // Online remove-brick: shrinks the ring. Refuses while a doomed brick
  // still holds data (run rebalance first, as GlusterFS requires).
  void remove_bricks(std::size_t count);

  // Install an externally produced layout (e.g. a corrupted one for tests);
  // it is validated and rejected via kLayoutError when not a full ring.
  OpStatus install_layout(const Layout& layout);

  OpResult create(const std::string& path, FileAttrs attrs = {});
  OpResult unlink(const std::string& path);
  OpResult rename(const std::string& from, const std::string& to);
  OpResult append(const std::string& path, const std::string& chunk);
  ReadOutcome read(const std::string& path);

  // Lookup with linkto forwarding and lazy stale-link garbage collection.
  OpResult lookup(const std::string& path);

  // Migrate a single file to its hashed brick with version/offset guarded
  // staging; safe to run concurrently with writers (returns kBusy).
  OpResult migrate_file(const std::string& path);

  // Test/embedding seam fired after the staging copy and before the
  // atomic switch, while no namespace lock is held. A writer running here
  // makes the version/offset guard abort the migration with kBusy.
  using MigrationHook = std::function<void(const std::string& path)>;
  void set_migration_hook(MigrationHook hook);
  // Test seam: when true, migrate_file returns kBusy after staging the
  // payload and before the atomic switch, leaving a recoverable staging
  // object (simulating a crash between copy and commit).
  void set_crash_before_commit(bool enabled);

  // Full online rebalance: purge crash leftovers, then keep scanning until
  // every file lives on its hashed subvolume (bounded retry passes).
  RebalanceStats rebalance();

  // Crash recovery: remove half-staged migration objects from all bricks.
  std::size_t recover_staging();

  // Inspection helpers (tests / invariants).
  SubvolId hashed_subvol(const std::string& path) const;
  std::optional<SubvolId> cached_subvol(const std::string& path);
  std::size_t count_data_copies(const std::string& path);
  std::size_t total_data_objects();
  std::size_t total_linkto_objects();
  std::size_t total_staging_objects();

 private:
  struct Scan {
    Location location;
    std::size_t stale_removed = 0U;
  };

  friend void detail::inject_linkto_for_test(DhtVolume& volume,
                                             const std::string& path,
                                             SubvolId target,
                                             std::uint64_t link_gen);
  friend void detail::inject_data_for_test(DhtVolume& volume,
                                           const std::string& path,
                                           SubvolId brick,
                                           std::uint64_t generation);
  friend void detail::force_layout_for_test(DhtVolume& volume,
                                            const Layout& layout);

  std::mutex& path_lock(const std::string& path) const;
  Scan locate_locked(const std::string& path, std::uint32_t hash);
  void erase_all_links_locked(const std::string& path);
  std::uint64_t next_generation_locked(const std::string& path);
  std::vector<std::pair<std::string, SubvolId>> snapshot_mismatched_locked();

  mutable std::mutex path_registry_mutex_;
  mutable std::unordered_map<std::string, std::unique_ptr<std::mutex>>
      path_locks_;

  mutable std::mutex meta_mutex_;
  std::vector<std::unique_ptr<Brick>> bricks_;
  Layout layout_;
  std::unordered_map<std::string, std::uint64_t> path_generation_;
  std::uint64_t namespace_seq_ = 0U;
  MigrationHook migration_hook_;
  bool crash_before_commit_ = false;
};

// Thin driver around DhtVolume::rebalance so the migration component can be
// embedded/replaced independently of the routing namespace.
class Rebalancer {
 public:
  explicit Rebalancer(DhtVolume& volume) : volume_(volume) {}
  RebalanceStats run() { return volume_.rebalance(); }
  std::size_t recover() { return volume_.recover_staging(); }

 private:
  DhtVolume& volume_;
};

const char* to_string(OpStatus status);

}  // namespace dht

#endif  // DHT_DHT_HPP
