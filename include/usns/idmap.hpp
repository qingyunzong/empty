// Embeddable nested User Namespace mapping table and Idmapped Mount
// credential projection engine. Zero external dependencies, C++17.
#ifndef USNS_IDMAP_HPP
#define USNS_IDMAP_HPP

#include <algorithm>
#include <cstdint>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace usns {

// Kernel overflow uid/gid used whenever a mapping cannot be resolved.
constexpr uint32_t OVERFLOW_UID = 65534;
constexpr uint32_t OVERFLOW_GID = 65534;

// /proc/self/uid_map allows at most this many lines per namespace.
constexpr std::size_t MAX_MAP_ENTRIES = 340;

// One line of /proc/<pid>/uid_map:
//   ns_id (inside this ns)  lower_id (inside parent ns)  len
struct MapEntry {
    uint32_t ns_id;
    uint32_t lower_id;
    uint32_t len;
};

enum class WriteError {
    Ok = 0,
    EmptyMap,           // zero entries or a zero-length line
    TooManyEntries,     // more than MAX_MAP_ENTRIES lines
    RangeOverflow,      // ns_id + len or lower_id + len overflows uint32
    SourceOverlap,      // two ns_id ranges overlap
    TargetOverlap,      // two lower_id ranges overlap
    OutOfParentRange,   // lower_id range not mapped by the parent namespace
    SetgroupsRequired,  // unprivileged gid_map without setgroups=deny
    NotOwnId,           // unprivileged user mapping an id not its own
    AlreadyWritten,     // the map / setgroups file accepts a single write
};

inline const char* to_string(WriteError e) noexcept {
    switch (e) {
        case WriteError::Ok: return "Ok";
        case WriteError::EmptyMap: return "EmptyMap";
        case WriteError::TooManyEntries: return "TooManyEntries";
        case WriteError::RangeOverflow: return "RangeOverflow";
        case WriteError::SourceOverlap: return "SourceOverlap";
        case WriteError::TargetOverlap: return "TargetOverlap";
        case WriteError::OutOfParentRange: return "OutOfParentRange";
        case WriteError::SetgroupsRequired: return "SetgroupsRequired";
        case WriteError::NotOwnId: return "NotOwnId";
        case WriteError::AlreadyWritten: return "AlreadyWritten";
    }
    return "Unknown";
}

// A kernel-style kuid/kgid: validity is explicit so that an id of 65534 that
// is genuinely mapped stays distinguishable from an unmapped id folded to
// 65534.
template <uint32_t Overflow>
class NumericId {
public:
    NumericId() noexcept = default;

    static NumericId make(uint32_t value) noexcept {
        NumericId id;
        id.value_ = value;
        id.valid_ = true;
        return id;
    }
    static NumericId invalid() noexcept { return NumericId{}; }

    bool valid() const noexcept { return valid_; }
    uint32_t value() const noexcept { return value_; }

    // Display fold: an unmapped id renders as the kernel overflow id.
    uint32_t displayed() const noexcept { return valid_ ? value_ : Overflow; }

    friend bool operator==(NumericId a, NumericId b) noexcept {
        return a.valid_ == b.valid_ && (!a.valid_ || a.value_ == b.value_);
    }
    friend bool operator!=(NumericId a, NumericId b) noexcept {
        return !(a == b);
    }
    friend std::ostream& operator<<(std::ostream& os, NumericId id) {
        if (!id.valid_) {
            return os << "overflow(" << Overflow << ')';
        }
        return os << id.value_;
    }

private:
    uint32_t value_ = Overflow;
    bool valid_ = false;
};

using KUid = NumericId<OVERFLOW_UID>;
using KGid = NumericId<OVERFLOW_GID>;

class UserNamespace {
public:
    // Credentials of the process creating the namespace, expressed as ids in
    // the parent namespace. "privileged" means holding CAP_SETUID/CAP_SETGID
    // against the parent user namespace (the kernel write-once map rules).
    struct CreatorCreds {
        uint32_t euid;
        uint32_t egid;
        bool privileged;
        CreatorCreds() noexcept : euid(0), egid(0), privileged(true) {}
        CreatorCreds(uint32_t u, uint32_t g, bool priv) noexcept
            : euid(u), egid(g), privileged(priv) {}
    };

    // The root namespace is an implicit identity map covering the whole
    // 32-bit id space and has no parent.
    explicit UserNamespace(std::string name = "root")
        : name_(std::move(name)), parent_(nullptr), root_(true),
          uid_written_(true), gid_written_(true) {}

    UserNamespace(std::string name, UserNamespace* parent,
                  CreatorCreds creator = CreatorCreds{});

    UserNamespace(const UserNamespace&) = delete;
    UserNamespace& operator=(const UserNamespace&) = delete;

    const std::string& name() const noexcept { return name_; }
    UserNamespace* parent() const noexcept { return parent_; }
    bool is_root() const noexcept { return root_; }

    // Equivalent of writing "deny" to /proc/<pid>/setgroups.
    WriteError deny_setgroups() noexcept {
        if (setgroups_denied_) {
            return WriteError::AlreadyWritten;
        }
        setgroups_denied_ = true;
        return WriteError::Ok;
    }
    bool setgroups_denied() const noexcept { return setgroups_denied_; }

    bool uid_map_written() const noexcept { return uid_written_; }
    bool gid_map_written() const noexcept { return gid_written_; }

    WriteError write_uid_map(std::vector<MapEntry> entries);
    WriteError write_gid_map(std::vector<MapEntry> entries);

    // Local id (inside this namespace) -> kernel id (root namespace),
    // walking the parent chain. Invalid as soon as one level lacks a mapping.
    KUid make_kuid(uint32_t uid) const noexcept { return make_id<true>(uid); }
    KGid make_kgid(uint32_t gid) const noexcept { return make_id<false>(gid); }

    // Kernel id (root namespace) -> local id (inside this namespace).
    KUid from_kuid(KUid kuid) const noexcept { return from_id<true>(kuid); }
    KGid from_kgid(KGid kgid) const noexcept { return from_id<false>(kgid); }

    // Whether an id interval inside this namespace is fully covered by a
    // written map (the root ns implicitly covers the whole space).
    bool covers_uid(uint32_t id, uint32_t len) const noexcept {
        return root_ || covers(uid_by_ns_, id, len);
    }
    bool covers_gid(uint32_t id, uint32_t len) const noexcept {
        return root_ || covers(gid_by_ns_, id, len);
    }

private:
    struct StoredEntry {
        uint32_t ns_first;
        uint32_t lower_first;
        uint32_t len;
    };

    template <bool IsUid>
    NumericId<IsUid ? OVERFLOW_UID : OVERFLOW_GID>
    make_id(uint32_t local) const noexcept;

    template <bool IsUid>
    NumericId<IsUid ? OVERFLOW_UID : OVERFLOW_GID>
    from_id(NumericId<IsUid ? OVERFLOW_UID : OVERFLOW_GID> kernel)
        const noexcept;

    static const StoredEntry*
    find_ns(const std::vector<StoredEntry>& table, uint32_t id) noexcept;
    static const StoredEntry*
    find_lower(const std::vector<StoredEntry>& table, uint32_t id) noexcept;
    static bool covers(const std::vector<StoredEntry>& by_ns,
                       uint32_t first, uint32_t len) noexcept;

    WriteError write_map(bool is_gid, std::vector<MapEntry> entries);

    std::string name_;
    UserNamespace* parent_;
    bool root_;
    CreatorCreds creator_{};
    bool setgroups_denied_ = false;
    bool uid_written_ = false;
    bool gid_written_ = false;

    // Sorted interval arrays, kept in both lookup orders.
    std::vector<StoredEntry> uid_by_ns_;
    std::vector<StoredEntry> uid_by_lower_;
    std::vector<StoredEntry> gid_by_ns_;
    std::vector<StoredEntry> gid_by_lower_;
};

inline UserNamespace::UserNamespace(std::string name, UserNamespace* parent,
                                    CreatorCreds creator)
    : name_(std::move(name)), parent_(parent), root_(false),
      creator_(creator) {}

template <bool IsUid>
NumericId<IsUid ? OVERFLOW_UID : OVERFLOW_GID>
UserNamespace::make_id(uint32_t local) const noexcept {
    constexpr uint32_t overflow = IsUid ? OVERFLOW_UID : OVERFLOW_GID;
    using Out = NumericId<overflow>;

    const UserNamespace* ns = this;
    uint32_t current = local;
    while (!ns->root_) {
        const auto& table = IsUid ? ns->uid_by_ns_ : ns->gid_by_ns_;
        const StoredEntry* hit = find_ns(table, current);
        if (hit == nullptr) {
            return Out::invalid();
        }
        current = hit->lower_first + (current - hit->ns_first);
        ns = ns->parent_;
    }
    return Out::make(current);
}

template <bool IsUid>
NumericId<IsUid ? OVERFLOW_UID : OVERFLOW_GID>
UserNamespace::from_id(
    NumericId<IsUid ? OVERFLOW_UID : OVERFLOW_GID> kernel) const noexcept {
    constexpr uint32_t overflow = IsUid ? OVERFLOW_UID : OVERFLOW_GID;
    using Out = NumericId<overflow>;
    if (!kernel.valid()) {
        return Out::invalid();
    }

    std::vector<const UserNamespace*> chain;
    for (const UserNamespace* ns = this; !ns->root_;
         ns = ns->parent_) {
        chain.push_back(ns);
    }

    uint32_t current = kernel.value();
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const UserNamespace* ns = *it;
        const auto& table = IsUid ? ns->uid_by_lower_ : ns->gid_by_lower_;
        const StoredEntry* hit = find_lower(table, current);
        if (hit == nullptr) {
            return Out::invalid();
        }
        current = hit->ns_first + (current - hit->lower_first);
    }
    return Out::make(current);
}

inline const UserNamespace::StoredEntry*
UserNamespace::find_ns(const std::vector<StoredEntry>& table,
                       uint32_t id) noexcept {
    auto it = std::upper_bound(
        table.begin(), table.end(), id,
        [](uint32_t value, const StoredEntry& e) {
            return value < e.ns_first;
        });
    if (it == table.begin()) {
        return nullptr;
    }
    --it;
    if (id >= it->ns_first + it->len) {
        return nullptr;
    }
    return &*it;
}

inline const UserNamespace::StoredEntry*
UserNamespace::find_lower(const std::vector<StoredEntry>& table,
                          uint32_t id) noexcept {
    auto it = std::upper_bound(
        table.begin(), table.end(), id,
        [](uint32_t value, const StoredEntry& e) {
            return value < e.lower_first;
        });
    if (it == table.begin()) {
        return nullptr;
    }
    --it;
    if (id >= it->lower_first + it->len) {
        return nullptr;
    }
    return &*it;
}

inline bool UserNamespace::covers(const std::vector<StoredEntry>& by_ns,
                                  uint32_t first, uint32_t len) noexcept {
    if (len == 0) {
        return false;
    }
    const uint64_t end = static_cast<uint64_t>(first) + len;
        uint64_t cursor = first;
        for (const StoredEntry& e : by_ns) {
            if (static_cast<uint64_t>(e.ns_first) > cursor) {
                return false;
            }
            cursor = std::max<uint64_t>(
                cursor, static_cast<uint64_t>(e.ns_first) + e.len);
        if (cursor >= end) {
            return true;
        }
    }
    return false;
}

inline WriteError UserNamespace::write_uid_map(
    std::vector<MapEntry> entries) {
    return write_map(/*is_gid=*/false, std::move(entries));
}

inline WriteError UserNamespace::write_gid_map(
    std::vector<MapEntry> entries) {
    return write_map(/*is_gid=*/true, std::move(entries));
}

inline WriteError UserNamespace::write_map(
    bool is_gid, std::vector<MapEntry> entries) {
    if (is_gid ? gid_written_ : uid_written_) {
        return WriteError::AlreadyWritten;
    }
    if (entries.empty()) {
        return WriteError::EmptyMap;
    }
    if (entries.size() > MAX_MAP_ENTRIES) {
        return WriteError::TooManyEntries;
    }

    for (const MapEntry& e : entries) {
        if (e.len == 0) {
            return WriteError::EmptyMap;
        }
        // uint32 arithmetic must not wrap: end may be 2^32.
        if (static_cast<uint64_t>(e.ns_id) + e.len > UINT32_MAX + 1ULL ||
            static_cast<uint64_t>(e.lower_id) + e.len >
                UINT32_MAX + 1ULL) {
            return WriteError::RangeOverflow;
        }
    }

    std::vector<MapEntry> by_ns = entries;
    std::sort(by_ns.begin(), by_ns.end(),
              [](const MapEntry& a, const MapEntry& b) {
                  return a.ns_id < b.ns_id;
              });
    for (std::size_t i = 1; i < by_ns.size(); ++i) {
        if (by_ns[i].ns_id <
            by_ns[i - 1].ns_id + by_ns[i - 1].len) {
            return WriteError::SourceOverlap;
        }
    }

    std::vector<MapEntry> by_lower = entries;
    std::sort(by_lower.begin(), by_lower.end(),
              [](const MapEntry& a, const MapEntry& b) {
                  return a.lower_id < b.lower_id;
              });
    for (std::size_t i = 1; i < by_lower.size(); ++i) {
        if (by_lower[i].lower_id <
            by_lower[i - 1].lower_id + by_lower[i - 1].len) {
            return WriteError::TargetOverlap;
        }
    }

    // Every lower id must name an id the parent already exposes.
    for (const MapEntry& e : by_lower) {
        const bool covered = is_gid
            ? parent_->covers_gid(e.lower_id, e.len)
            : parent_->covers_uid(e.lower_id, e.len);
        if (!covered) {
            return WriteError::OutOfParentRange;
        }
    }

    // Kernel write-once permission rules for unprivileged creators.
    if (!creator_.privileged) {
        if (is_gid && !setgroups_denied_) {
            for (const MapEntry& e : entries) {
                const bool maps_own =
                    e.len == 1 && e.ns_id == creator_.euid &&
                    e.lower_id == creator_.egid;
                if (!maps_own) {
                    return WriteError::SetgroupsRequired;
                }
            }
        }
        for (const MapEntry& e : entries) {
            const uint32_t own = is_gid ? creator_.egid : creator_.euid;
            const bool maps_own =
                e.len == 1 && e.ns_id == creator_.euid &&
                e.lower_id == own;
            if (!maps_own) {
                return WriteError::NotOwnId;
            }
        }
    }

    auto& stored_ns = is_gid ? gid_by_ns_ : uid_by_ns_;
    auto& stored_lower = is_gid ? gid_by_lower_ : uid_by_lower_;
    stored_ns.reserve(by_ns.size());
    for (const MapEntry& e : by_ns) {
        stored_ns.push_back({e.ns_id, e.lower_id, e.len});
    }
    stored_lower.reserve(by_lower.size());
    for (const MapEntry& e : by_lower) {
        stored_lower.push_back({e.ns_id, e.lower_id, e.len});
    }
    if (is_gid) {
        gid_written_ = true;
    } else {
        uid_written_ = true;
    }
    return WriteError::Ok;
}

// ---------------------------------------------------------------------------
// Idmapped mounts (Linux 5.12+ semantics)
//
// An idmapped mount binds a mount user namespace and a filesystem user
// namespace. Kernel ids (kuids in the initial/root namespace) are the common
// intermediate representation, mirroring Linux i_uid_into_mnt():
//
//   inode kuid --(mount_userns.from_kuid)--> caller vfsuid
//   caller vfsuid --(mount_userns.make_kuid, fs_userns.from_kuid)--> inode
//
// A plain (non-idmapped) mount passes the same namespace on both sides and
// becomes an identity projection.
// ---------------------------------------------------------------------------
class IdmappedMount {
public:
    IdmappedMount(const UserNamespace* mount_userns,
                  const UserNamespace* fs_userns) noexcept
        : mount_userns_(mount_userns), fs_userns_(fs_userns) {}

    const UserNamespace* mount_userns() const noexcept {
        return mount_userns_;
    }
    const UserNamespace* fs_userns() const noexcept {
        return fs_userns_;
    }
    bool is_idmapped() const noexcept {
        return mount_userns_ != fs_userns_;
    }

    // inode uid stored in the filesystem -> vfsuid seen inside the mount.
    // Both ids are kernel (root-namespace) kuids; a namespace translates its
    // own view via from_kuid, which is identity in the root namespace.
    KUid i_uid_to_vfsuid(KUid inode_uid) const noexcept {
        return mount_userns_->from_kuid(inode_uid);
    }

    KGid i_gid_to_vfsgid(KGid inode_gid) const noexcept {
        return mount_userns_->from_kgid(inode_gid);
    }

    // vfsuid from a mount writer -> uid to persist on the inode.
    KUid vfsuid_to_i_uid(KUid vfsuid) const noexcept {
        if (!vfsuid.valid()) {
            return KUid::invalid();
        }
        // The caller's vfsuid is a local id in the mount namespace.
        return fs_userns_->from_kuid(mount_userns_->make_kuid(vfsuid.value()));
    }

    KGid vfsgid_to_i_gid(KGid vfsgid) const noexcept {
        if (!vfsgid.valid()) {
            return KGid::invalid();
        }
        return fs_userns_->from_kgid(mount_userns_->make_kgid(vfsgid.value()));
    }

private:
    const UserNamespace* mount_userns_;
    const UserNamespace* fs_userns_;
};

// POSIX access modes, matching MAY_READ/MAY_WRITE/MAY_EXEC.
enum AccessMode : unsigned {
    MAY_READ = 0x4,
    MAY_WRITE = 0x2,
    MAY_EXEC = 0x1,
};

// On-disk inode ownership and permission bits, expressed as kernel ids in the
// filesystem user namespace (the raw stored values).
struct InodeCred {
    KUid uid = KUid::invalid();
    KGid gid = KGid::invalid();
    uint16_t mode = 0;  // permission bits, e.g. 0640
};

// Process credentials expressed as kernel ids in the mount user namespace,
// plus the capabilities held against that namespace.
struct ProcCreds {
    KUid euid = KUid::invalid();
    KGid egid = KGid::invalid();
    std::vector<KGid> supplementary_gids;
    bool cap_dac_override = false;
    bool cap_dac_read_search = false;
};

namespace detail {

inline bool in_group(const ProcCreds& creds, uint32_t gid) noexcept {
    if (creds.egid.valid() && creds.egid.value() == gid) {
        return true;
    }
    for (const KGid& candidate : creds.supplementary_gids) {
        if (candidate.valid() && candidate.value() == gid) {
            return true;
        }
    }
    return false;
}

}  // namespace detail

// POSIX DAC arbitration for an access against an inode through an idmapped
// mount. Unmapped ids fold to 65534 on both sides before comparison.
inline bool may_access(const IdmappedMount& mount, const InodeCred& inode,
                       const ProcCreds& creds, unsigned request) noexcept {
    const KUid vfsuid = mount.i_uid_to_vfsuid(inode.uid);
    const KGid vfsgid = mount.i_gid_to_vfsgid(inode.gid);
    const uint32_t owner_uid = vfsuid.displayed();
    const uint32_t owner_gid = vfsgid.displayed();

    // Namespace-scoped capabilities decide before the permission bits.
    if (creds.cap_dac_override) {
        return true;
    }
    if (creds.cap_dac_read_search &&
        (request & ~(MAY_READ | MAY_EXEC)) == 0) {
        return true;
    }

    unsigned granted;
    if (creds.euid.valid() && creds.euid.value() == owner_uid) {
        granted = (inode.mode >> 6) & 0x7;  // owner rwx
    } else if (detail::in_group(creds, owner_gid)) {
        granted = (inode.mode >> 3) & 0x7;  // group rwx
    } else {
        granted = inode.mode & 0x7;         // other rwx
    }
    return (granted & request) == request;
}

// Project both inode ids at once (handy for stat-style callers).
inline std::pair<KUid, KGid> i_uidgid_to_vfs(
    const IdmappedMount& mount, const InodeCred& inode) noexcept {
    return {mount.i_uid_to_vfsuid(inode.uid),
            mount.i_gid_to_vfsgid(inode.gid)};
}

}  // namespace usns

#endif  // USNS_IDMAP_HPP
