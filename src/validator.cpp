#include "ubifs/ubifs.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ubifs {
namespace {

constexpr std::uint32_t kEcHeaderSize = 64;
constexpr std::uint32_t kEcCrcSpan = 60;
constexpr std::uint32_t kVidHeaderSize = 64;
constexpr std::uint32_t kVidCrcSpan = 48;
constexpr std::uint32_t kCommonHeaderSize = 24;
constexpr std::uint32_t kSuperblockSize = 4096;
constexpr std::uint32_t kMasterSize = 512;
constexpr std::uint32_t kIndexHeaderSize = 32;
constexpr std::uint32_t kBranchSize = 28;
constexpr std::uint32_t kLptNodeSize = 512;
constexpr std::uint32_t kCrcSeed = 0xFFFFFFFFU;
constexpr std::uint32_t kInvalid16 = 0xFFFFU;

constexpr std::uint8_t kInoNode = 0;
constexpr std::uint8_t kDataNode = 1;
constexpr std::uint8_t kDentNode = 2;
constexpr std::uint8_t kXentNode = 3;
constexpr std::uint8_t kTrunNode = 4;
constexpr std::uint8_t kPadNode = 5;
constexpr std::uint8_t kSbNode = 6;
constexpr std::uint8_t kMstNode = 7;
constexpr std::uint8_t kRefNode = 8;
constexpr std::uint8_t kIdxNode = 9;
constexpr std::uint8_t kCsNode = 10;
constexpr std::uint8_t kOrphNode = 11;

class Buffer {
public:
    Buffer(const std::uint8_t *data, std::size_t length) : data_(data), size_(length) {}

    bool has(std::size_t offset, std::size_t length) const noexcept {
        return offset <= size_ && length <= size_ - offset;
    }
    std::uint8_t u8(std::size_t offset) const noexcept { return data_[offset]; }
    std::uint16_t u16(std::size_t offset) const noexcept {
        return static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(data_[offset]) << 8U) |
            static_cast<std::uint16_t>(data_[offset + 1]));
    }
    std::uint32_t u32(std::size_t offset) const noexcept {
        return (static_cast<std::uint32_t>(data_[offset]) << 24U) |
               (static_cast<std::uint32_t>(data_[offset + 1]) << 16U) |
               (static_cast<std::uint32_t>(data_[offset + 2]) << 8U) |
               static_cast<std::uint32_t>(data_[offset + 3]);
    }
    std::uint64_t u64(std::size_t offset) const noexcept {
        return (static_cast<std::uint64_t>(u32(offset)) << 32U) |
               static_cast<std::uint64_t>(u32(offset + 4));
    }
    const std::uint8_t *ptr(std::size_t offset) const noexcept { return data_ + offset; }
    std::size_t size() const noexcept { return size_; }

private:
    const std::uint8_t *data_;
    std::size_t size_;
};

struct Key {
    std::uint32_t first = 0;
    std::uint32_t second = 0;

    static Key read(const std::uint8_t *bytes) {
        return Key{
            (static_cast<std::uint32_t>(bytes[0]) << 24U) |
                (static_cast<std::uint32_t>(bytes[1]) << 16U) |
                (static_cast<std::uint32_t>(bytes[2]) << 8U) |
                static_cast<std::uint32_t>(bytes[3]),
            (static_cast<std::uint32_t>(bytes[4]) << 24U) |
                (static_cast<std::uint32_t>(bytes[5]) << 16U) |
                (static_cast<std::uint32_t>(bytes[6]) << 8U) |
                static_cast<std::uint32_t>(bytes[7]),
        };
    }

    std::uint8_t type() const noexcept {
        return static_cast<std::uint8_t>(second >> 24U);
    }
    explicit operator bool() const noexcept { return first != 0 || second != 0; }
};

bool operator<(const Key &lhs, const Key &rhs) noexcept {
    if (lhs.first != rhs.first) {
        return lhs.first < rhs.first;
    }
    return lhs.second < rhs.second;
}

bool operator==(const Key &lhs, const Key &rhs) noexcept {
    return lhs.first == rhs.first && lhs.second == rhs.second;
}

bool operator!=(const Key &lhs, const Key &rhs) noexcept { return !(lhs == rhs); }

struct Branch {
    std::uint32_t lnum = 0;
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
    Key key;
};

struct NodeRecord {
    std::uint32_t lnum = 0;
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
    std::uint8_t type = 0;
    std::uint8_t group_type = 0;
    std::uint64_t sqnum = 0;
    Key key;
    std::uint16_t child_count = 0;
    std::uint16_t level = 0;
    std::vector<Branch> branches;
    std::uint8_t walk_state = 0;
};

struct Mapping {
    bool present = false;
    std::uint32_t peb = kInvalidLnum;
    std::uint64_t physical = 0;
    std::uint32_t data_size = 0;
    std::uint64_t sqnum = 0;
    UbiVidInfo vid;
};

struct Record {
    std::uint32_t volume_id = 0;
    std::uint32_t lnum = 0;
    Mapping mapping;
};

struct LptNodeInfo {
    bool valid = false;
    std::uint32_t lnum = 0;
    std::uint32_t offset = 0;
    std::uint8_t type = 0;
    std::uint16_t node_lnum = 0;
};

class Context {
public:
    Context(Source &source, const Geometry &geometry, const Options &options, Report &report)
        : source_(source), geometry_(geometry), options_(options), report_(report) {}

    Source &source_;
    Geometry geometry_;
    Options options_;
    Report &report_;
    std::vector<Mapping> mappings_;
    std::uint32_t leb_size_ = 0;
    std::uint32_t leb_count_ = 0;
    std::uint32_t main_start_ = 0;
    std::unordered_map<std::uint64_t, NodeRecord> records_;
    std::uint64_t diagnostic_errors_ = 0;
    std::uint64_t diagnostic_warnings_ = 0;

    std::optional<Mapping> mapping(std::uint32_t lnum) const {
        if (lnum >= mappings_.size() || !mappings_[lnum].present) {
            return std::nullopt;
        }
        return mappings_[lnum];
    }

    bool read_exact(std::uint64_t physical, std::uint32_t length, void *destination) {
        if (!source_.read(physical, length, destination)) {
            return false;
        }
        report_.stats.bytes_read += length;
        return true;
    }

    void diagnostic(Severity severity, ErrorCode code, std::uint64_t physical,
                    std::uint32_t lnum, std::uint32_t node_offset,
                    std::string detail, bool hard_limit = true) {
        if (hard_limit && severity == Severity::error) {
            const std::uint64_t cap =
                options_.max_errors == 0 ? 1 : static_cast<std::uint64_t>(options_.max_errors);
            if (diagnostic_errors_ >= cap) {
                return;
            }
            ++diagnostic_errors_;
        } else if (severity == Severity::warning) {
            const std::uint64_t cap =
                options_.max_errors == 0 ? 4 : static_cast<std::uint64_t>(options_.max_errors) * 4U;
            if (diagnostic_warnings_ >= cap) {
                return;
            }
            ++diagnostic_warnings_;
            ++report_.stats.warnings;
        }
        report_.diagnostics.push_back(Diagnostic{severity, code, physical, lnum, node_offset,
                                                 std::move(detail)});
    }

    void error(ErrorCode code, std::uint64_t physical, std::uint32_t lnum,
               std::uint32_t node_offset, std::string detail) {
        diagnostic(Severity::error, code, physical, lnum, node_offset, std::move(detail));
    }

    void warning(ErrorCode code, std::uint64_t physical, std::uint32_t lnum,
                 std::uint32_t node_offset, std::string detail) {
        diagnostic(Severity::warning, code, physical, lnum, node_offset, std::move(detail));
    }

    bool read_leb(std::uint32_t lnum, std::vector<std::uint8_t> &out) {
        const auto m = mapping(lnum);
        if (!m.has_value()) {
            out.clear();
            return false;
        }
        out.resize(leb_size_);
        if (!read_exact(m->physical, leb_size_, out.data())) {
            error(ErrorCode::io, m->physical, lnum, 0, "cannot read logical eraseblock");
            out.clear();
            return false;
        }
        return true;
    }
};

std::uint64_t location(std::uint32_t lnum, std::uint32_t offset) noexcept {
    return (static_cast<std::uint64_t>(lnum) << 32U) | offset;
}

std::uint32_t align8(std::uint32_t value) noexcept {
    return (value + 7U) & ~7U;
}

bool all_erased(const std::uint8_t *data, std::size_t length) noexcept {
    for (std::size_t i = 0; i < length; ++i) {
        if (data[i] != 0xFFU) {
            return false;
        }
    }
    return true;
}

bool all_zero_or_erased(const std::uint8_t *data, std::size_t length) noexcept {
    for (std::size_t i = 0; i < length; ++i) {
        if (data[i] != 0xFFU && data[i] != 0x00U) {
            return false;
        }
    }
    return true;
}

bool is_power_of_two(std::uint32_t value) noexcept {
    return value != 0 && (value & (value - 1U)) == 0;
}

bool valid_node_header(const Buffer &buf, std::uint32_t &length_out) {
    if (buf.size() < kCommonHeaderSize || buf.u32(0) != kNodeMagic) {
        return false;
    }
    const std::uint32_t length = buf.u32(20);
    if (length < kCommonHeaderSize || length > buf.size()) {
        return false;
    }
    length_out = length;
    return true;
}

bool node_crc_ok(const Buffer &buf, std::uint32_t length) {
    return crc32_ubi(kCrcSeed, buf.ptr(8), length - 8U) == buf.u32(4);
}

std::uint32_t min_node_size(std::uint8_t type) noexcept {
    switch (type) {
    case kInoNode: return 160;
    case kDataNode: return 52;
    case kDentNode: return 66;
    case kXentNode: return 66;
    case kTrunNode: return 64;
    case kPadNode: return 32;
    case kSbNode: return kSuperblockSize;
    case kMstNode: return kMasterSize;
    case kRefNode: return 64;
    case kIdxNode: return kIndexHeaderSize;
    case kCsNode: return 32;
    case kOrphNode: return 40;
    default: return kCommonHeaderSize;
    }
}

bool expected_key_type(std::uint8_t node_type, std::uint8_t key_type) noexcept {
    switch (node_type) {
    case kInoNode: return key_type == 0;
    case kDataNode: return key_type == 1;
    case kDentNode: return key_type == 2;
    case kXentNode: return key_type == 3;
    case kTrunNode: return key_type == 4;
    default: return true;
    }
}

bool parse_superblock(const Buffer &buf, Superblock &sb, std::string &why) {
    std::uint32_t length = 0;
    if (!valid_node_header(buf, length)) {
        why = "bad node header";
        return false;
    }
    if (buf.u8(16) != kSbNode) {
        why = "node is not a superblock";
        return false;
    }
    if (length != kSuperblockSize) {
        why = "superblock length is not 4096";
        return false;
    }
    if (!node_crc_ok(buf, length)) {
        why = "superblock CRC32 mismatch";
        return false;
    }

    sb.key_hash = buf.u8(26);
    sb.key_format = buf.u8(27);
    sb.flags = buf.u32(28);
    sb.min_io_size = buf.u32(32);
    sb.leb_size = buf.u32(36);
    sb.leb_count = buf.u32(40);
    sb.max_leb_count = buf.u32(44);
    sb.max_bud_bytes = buf.u64(48);
    sb.log_lebs = buf.u32(56);
    sb.lpt_lebs = buf.u32(60);
    sb.orph_lebs = buf.u32(64);
    sb.jhead_count = buf.u32(68);
    sb.fanout = buf.u32(72);
    sb.lsave_count = buf.u32(76);
    sb.format_version = buf.u32(80);
    sb.default_compression = buf.u16(84);
    sb.root_uid = buf.u32(88);
    sb.root_gid = buf.u32(92);
    sb.root_size = buf.u64(96);
    sb.time_granularity = buf.u32(104);

    if (sb.key_hash > 1 || sb.key_format > 1) {
        why = "unsupported key hash/format";
        return false;
    }
    if (sb.format_version != 4) {
        why = "unsupported UBIFS format version";
        return false;
    }
    if (sb.min_io_size < 8 || !is_power_of_two(sb.min_io_size)) {
        why = "invalid minimum I/O size";
        return false;
    }
    if (sb.leb_size < 4096 || sb.leb_size > (1U << 30U) ||
        (sb.leb_size % sb.min_io_size) != 0) {
        why = "invalid LEB size";
        return false;
    }
    if (sb.leb_count == 0 || sb.max_leb_count < sb.leb_count) {
        why = "invalid LEB count";
        return false;
    }
    if (sb.fanout < 2 || sb.fanout > 128 || !is_power_of_two(sb.fanout)) {
        why = "invalid index fanout";
        return false;
    }
    if (sb.log_lebs == 0 || sb.lpt_lebs == 0 || sb.orph_lebs == 0 ||
        sb.jhead_count == 0 || sb.jhead_count > sb.log_lebs) {
        why = "invalid fixed-area LEB counts";
        return false;
    }
    if (3ULL + sb.log_lebs + sb.lpt_lebs + sb.orph_lebs > sb.leb_count) {
        why = "fixed areas exceed LEB count";
        return false;
    }
    if (sb.default_compression > 3) {
        why = "unsupported default compression";
        return false;
    }
    return true;
}

bool parse_master(const Buffer &buf, Master &mst, std::string &why) {
    std::uint32_t length = 0;
    if (!valid_node_header(buf, length)) {
        why = "bad node header";
        return false;
    }
    if (buf.u8(16) != kMstNode) {
        why = "node is not a master node";
        return false;
    }
    if (length != kMasterSize) {
        why = "master node length is not 512";
        return false;
    }
    if (!node_crc_ok(buf, length)) {
        why = "master node CRC32 mismatch";
        return false;
    }

    mst.present = true;
    mst.valid = true;
    mst.highest_inum = buf.u64(24);
    mst.commit_number = buf.u64(32);
    mst.flags = buf.u32(40);
    mst.lpt_lnum = buf.u32(44);
    mst.lpt_offset = buf.u32(48);
    mst.index_head_lnum = buf.u32(52);
    mst.index_head_offset = buf.u32(56);
    mst.ltab_lnum = buf.u32(60);
    mst.ltab_offset = buf.u32(64);
    mst.lsave_lnum = buf.u32(68);
    mst.lsave_offset = buf.u32(72);
    mst.lscan_lnum = buf.u32(76);
    mst.empty_lebs = buf.u32(80);
    mst.taken_empty_lebs = buf.u32(84);
    mst.index_lebs = buf.u32(88);
    mst.total_free = buf.u32(92);
    mst.total_dirty = buf.u64(96);
    mst.total_used = buf.u64(104);
    mst.total_dead = buf.u64(112);
    mst.total_dark = buf.u64(120);
    return true;
}

struct EcHeader {
    UbiEcInfo info;
};

bool parse_ec(const Buffer &buf, EcHeader &ec, std::string &why) {
    if (buf.size() < kEcHeaderSize || buf.u32(0) != kUbiEcMagic) {
        why = "invalid EC magic";
        return false;
    }
    ec.info.version = buf.u8(4);
    ec.info.erase_counter = buf.u64(8);
    ec.info.vid_hdr_offset = buf.u32(16);
    ec.info.data_offset = buf.u32(20);
    ec.info.image_seq = buf.u32(24);
    if (ec.info.version != 1) {
        why = "unsupported EC version";
        return false;
    }
    if (crc32_ubi(kCrcSeed, buf.ptr(0), kEcCrcSpan) != buf.u32(60)) {
        why = "EC header CRC32 mismatch";
        return false;
    }
    return true;
}

bool parse_vid(const Buffer &buf, UbiVidInfo &vid, std::string &why) {
    if (buf.size() < kVidHeaderSize || buf.u32(0) != kUbiVidMagic) {
        why = "invalid VID magic";
        return false;
    }
    vid.version = buf.u8(4);
    vid.volume_type = buf.u8(5);
    vid.copy_flag = buf.u8(6) != 0;
    vid.compat = buf.u8(7);
    vid.volume_id = buf.u32(8);
    vid.lnum = buf.u32(12);
    vid.data_size = buf.u32(16);
    vid.used_ebs = buf.u32(20);
    vid.data_crc = buf.u32(24);
    vid.sqnum = buf.u64(28);
    if (vid.version != 1) {
        why = "unsupported VID version";
        return false;
    }
    if (vid.volume_type != 3 && vid.volume_type != 4) {
        why = "invalid UBI volume type";
        return false;
    }
    if (vid.compat != 0) {
        why = "unsupported UBI compatibility flags";
        return false;
    }
    if (crc32_ubi(kCrcSeed, buf.ptr(0), kVidCrcSpan) != buf.u32(48)) {
        why = "VID header CRC32 mismatch";
        return false;
    }
    return true;
}

bool parse_index(const Context &ctx, const Buffer &buf, NodeRecord &record, std::string &why) {
    if (buf.size() < kIndexHeaderSize) {
        why = "index node shorter than header";
        return false;
    }
    const std::uint16_t children = buf.u16(24);
    const std::uint16_t level = buf.u16(26);
    const std::uint64_t expected = static_cast<std::uint64_t>(kIndexHeaderSize) +
                                   static_cast<std::uint64_t>(children) * kBranchSize;
    if (expected > record.length) {
        why = "index child count exceeds node length";
        return false;
    }
    if (expected != record.length) {
        why = "index node length does not match child count";
        return false;
    }
    if (ctx.options_.max_tree_depth != 0 && level >= ctx.options_.max_tree_depth) {
        why = "index tree depth exceeds limit";
        return false;
    }

    record.child_count = children;
    record.level = level;
    record.branches.clear();
    record.branches.reserve(children);
    std::optional<Key> previous;
    for (std::uint16_t i = 0; i < children; ++i) {
        const std::size_t base = kIndexHeaderSize + static_cast<std::size_t>(i) * kBranchSize;
        Branch branch;
        branch.lnum = buf.u32(base);
        branch.offset = buf.u32(base + 4);
        branch.length = buf.u32(base + 8);
        branch.key = Key::read(buf.ptr(base + 12));
        if (branch.length != 0 && branch.length < kCommonHeaderSize) {
            why = "index branch length is too small";
            return false;
        }
        if (previous.has_value() && !(*previous < branch.key)) {
            why = "index branch keys are not strictly increasing";
            return false;
        }
        previous = branch.key;
        record.branches.push_back(branch);
    }
    return true;
}

bool validate_leaf_payload(const Context &ctx, const Buffer &buf, const NodeRecord &record,
                           std::string &why) {
    if (record.length < min_node_size(record.type)) {
        why = "leaf node is shorter than the minimum for its type";
        return false;
    }
    switch (record.type) {
    case kInoNode:
    case kDataNode:
    case kDentNode:
    case kXentNode:
    case kTrunNode: {
        if (buf.size() < 40) {
            why = "leaf node cannot hold its key";
            return false;
        }
        if (!expected_key_type(record.type, record.key.type())) {
            why = "leaf key type does not match node type";
            return false;
        }
        break;
    }
    default:
        break;
    }

    if (record.type == kDentNode || record.type == kXentNode) {
        if (buf.size() < 66) {
            why = "directory node shorter than name header";
            return false;
        }
        const std::uint16_t name_len = buf.u16(64);
        if (name_len > kMaxNameLen || 66ULL + name_len > record.length) {
            why = "directory entry name overruns node";
            return false;
        }
        for (std::uint16_t i = 0; i < name_len; ++i) {
            if (buf.u8(66 + i) == 0) {
                why = "directory entry name contains NUL";
                return false;
            }
        }
    } else if (record.type == kDataNode) {
        const std::uint32_t uncompressed_size = buf.u32(40);
        const std::uint16_t compression = buf.u16(44);
        const std::uint32_t payload = record.length - 52U;
        if (uncompressed_size > kBlockSize) {
            why = "data node uncompressed length exceeds block size";
            return false;
        }
        if (compression > 3) {
            why = "unsupported data compression type";
            return false;
        }
        if (compression == 0 && payload != uncompressed_size) {
            why = "uncompressed data length does not match payload";
            return false;
        }
        if (compression != 0 && uncompressed_size != 0 && payload == 0) {
            why = "compressed data node has no payload";
            return false;
        }
    } else if (record.type == kOrphNode) {
        if (record.length < 40) {
            why = "orphan node shorter than header";
            return false;
        }
        const std::uint32_t count = buf.u32(24);
        if (count > (record.length - 32U) / 8U) {
            why = "orphan inode count overruns node";
            return false;
        }
    }
    (void)ctx;
    return true;
}

bool key_valid_shape(Key key) noexcept {
    return key.type() <= 4;
}

class ValidatorImpl {
public:
    ValidatorImpl(Source &source, const Geometry &geometry, const Options &options, Report &report)
        : ctx_(source, geometry, options, report) {}

    void run() {
        report().geometry = ctx_.geometry_;
        if (!detect_format()) {
            return;
        }
        if (format_ == ImageFormat::ubi) {
            scan_ubi_headers();
        } else {
            setup_raw_ubifs();
        }
        if (ctx_.report_.has_errors()) {
            return;
        }
        if (!select_and_parse_superblock()) {
            return;
        }
        finalize_geometry();
        if (!parse_masters()) {
            return;
        }
        if (!validate_lpt()) {
            return;
        }
        scan_fixed_areas();
        if (ctx_.options_.scan_unreferenced_nodes) {
            scan_main_area();
        }
        walk_index_tree();
    }

private:
    Context ctx_;
    ImageFormat format_ = ImageFormat::auto_detect;
    std::array<std::uint8_t, kCommonHeaderSize> probe_{};
    std::array<std::uint8_t, kEcHeaderSize> ec_scratch_{};
    std::array<std::uint8_t, kVidHeaderSize> vid_scratch_{};
    std::array<std::uint8_t, kSuperblockSize> sb_scratch_{};
    std::array<std::uint8_t, kMasterSize> mst_scratch_{};
    Superblock sb_;
    Master masters_[2];
    Master chosen_master_;
    bool have_master_ = false;
    LptNodeInfo lpt_head_;
    LptNodeInfo ltab_head_;
    std::vector<Record> volume_records_;
    std::vector<std::uint32_t> volumes_;
    std::optional<Key> last_leaf_key_;
    std::uint64_t nodes_walked_ = 0;
    std::uint64_t tree_leaves_ = 0;

    Report &report() noexcept { return ctx_.report_; }

    bool read_probe(std::uint64_t offset) {
        return ctx_.read_exact(offset, kCommonHeaderSize, probe_.data());
    }

    bool detect_format() {
        if (ctx_.source_.size() < 8) {
            ctx_.error(ErrorCode::truncated, 0, kInvalidLnum, 0, "source is shorter than a node header");
            return false;
        }
        if (!read_probe(0)) {
            ctx_.error(ErrorCode::io, 0, kInvalidLnum, 0, "cannot read image header");
            return false;
        }
        const Buffer probe(probe_.data(), probe_.size());
        if (ctx_.options_.format == ImageFormat::ubi) {
            format_ = ImageFormat::ubi;
        } else if (ctx_.options_.format == ImageFormat::ubifs) {
            format_ = ImageFormat::ubifs;
        } else if (probe.u32(0) == kNodeMagic) {
            format_ = ImageFormat::ubifs;
        } else if (probe.u32(0) == kUbiEcMagic) {
            format_ = ImageFormat::ubi;
        } else {
            ctx_.error(ErrorCode::bad_magic, 0, kInvalidLnum, 0,
                       "image is neither raw UBI nor raw UBIFS");
            return false;
        }
        return true;
    }

    bool ec_at(std::uint64_t offset, UbiEcInfo &info) {
        if (offset > ctx_.source_.size() || kEcHeaderSize > ctx_.source_.size() - offset) {
            return false;
        }
        if (!ctx_.read_exact(offset, kEcHeaderSize, ec_scratch_.data())) {
            return false;
        }
        const Buffer buf(ec_scratch_.data(), ec_scratch_.size());
        if (buf.u32(0) != kUbiEcMagic) {
            return false;
        }
        EcHeader ec;
        std::string why;
        if (!parse_ec(buf, ec, why)) {
            return false;
        }
        info = ec.info;
        return true;
    }

    bool infer_peb_size(std::uint64_t &peb_size, UbiEcInfo &first) {
        if (!ec_at(0, first)) {
            ctx_.error(ErrorCode::bad_ec_header, 0, kInvalidLnum, 0,
                       "first PEB does not have a valid EC header");
            return false;
        }
        if (ctx_.geometry_.peb_size != 0) {
            peb_size = ctx_.geometry_.peb_size;
            return true;
        }
        if (ctx_.source_.size() <= 64U * 1024U * 1024U) {
            const std::uint64_t start = std::max<std::uint64_t>(
                16U * 1024U, static_cast<std::uint64_t>(first.data_offset) + kEcHeaderSize);
            for (std::uint64_t candidate = start; candidate + kEcHeaderSize <= ctx_.source_.size();
                 candidate += 4096U) {
                UbiEcInfo info;
                if (ec_at(candidate, info) &&
                    info.vid_hdr_offset == first.vid_hdr_offset &&
                    info.data_offset == first.data_offset &&
                    info.data_offset <= candidate) {
                    peb_size = candidate;
                    return true;
                }
            }
        }
        peb_size = ctx_.source_.size();
        if (peb_size < static_cast<std::uint64_t>(first.data_offset) + kCommonHeaderSize) {
            ctx_.error(ErrorCode::bad_geometry, 0, kInvalidLnum, 0,
                       "cannot infer the physical eraseblock size");
            return false;
        }
        ctx_.warning(ErrorCode::bad_geometry, 0, kInvalidLnum, 0,
                     "single or non-repeating PEB; using the source length as PEB size");
        return true;
    }

    void validate_ec(const UbiEcInfo &ec, std::uint64_t physical, std::uint32_t peb_size,
                     std::uint32_t expected_vid, std::uint32_t expected_data,
                     std::uint32_t first_image_seq) {
        if (ec.vid_hdr_offset < kEcHeaderSize || ec.vid_hdr_offset > peb_size - kVidHeaderSize) {
            ctx_.error(ErrorCode::bad_ec_header, physical, kInvalidLnum, 0,
                       "VID header offset is outside the PEB");
        }
        if (ec.data_offset < ec.vid_hdr_offset + kVidHeaderSize || ec.data_offset > peb_size ||
            ec.data_offset < kEcHeaderSize) {
            ctx_.error(ErrorCode::bad_ec_header, physical, kInvalidLnum, 0,
                       "data offset is outside the PEB");
        }
        if (ec.vid_hdr_offset != expected_vid || ec.data_offset != expected_data) {
            ctx_.error(ErrorCode::bad_ec_header, physical, kInvalidLnum, 0,
                       "inconsistent EC geometry between PEBs");
        }
        if (first_image_seq != 0 && ec.image_seq != first_image_seq) {
            ctx_.error(ErrorCode::bad_ec_header, physical, kInvalidLnum, 0,
                       "inconsistent UBI image sequence number");
        }
        if (ec.data_offset < ec.vid_hdr_offset + kVidHeaderSize) {
            ctx_.error(ErrorCode::bad_ec_header, physical, kInvalidLnum, 0,
                       "UBI data area overlaps the VID header");
        }
    }

    bool verify_static_crc(const Mapping &mapping, std::uint32_t leb_size) {
        if (!ctx_.options_.verify_static_data_crc) {
            return true;
        }
        const std::uint32_t bytes = std::min(mapping.data_size, leb_size);
        if (bytes == 0) {
            return true;
        }
        std::vector<std::uint8_t> payload(bytes);
        if (!ctx_.read_exact(mapping.physical, bytes, payload.data())) {
            ctx_.error(ErrorCode::io, mapping.physical, mapping.vid.lnum, 0,
                       "cannot read static volume data");
            return false;
        }
        const std::uint32_t crc = crc32_ubi(kCrcSeed, payload.data(), payload.size());
        report().stats.crc_bytes += bytes;
        if (crc != mapping.vid.data_crc) {
            ctx_.error(ErrorCode::bad_vid_header, mapping.physical, mapping.vid.lnum, 0,
                       "static volume data CRC32 mismatch");
            return false;
        }
        return true;
    }

    bool scan_ubi_headers() {
        UbiEcInfo first;
        std::uint64_t peb_size64 = 0;
        if (!infer_peb_size(peb_size64, first)) {
            return false;
        }
        if (peb_size64 < 16U * 1024U || peb_size64 > (1ULL << 32U)) {
            ctx_.error(ErrorCode::bad_geometry, 0, kInvalidLnum, 0, "implausible PEB size");
            return false;
        }
        const std::uint32_t peb_size = static_cast<std::uint32_t>(peb_size64);
        const std::uint32_t vid_offset = first.vid_hdr_offset;
        if (first.data_offset < vid_offset + kVidHeaderSize ||
            first.data_offset > peb_size) {
            ctx_.error(ErrorCode::bad_geometry, 0, kInvalidLnum, 0,
                       "invalid UBI data offset in first EC header");
            return false;
        }
        const std::uint32_t leb_size = peb_size - first.data_offset;
        if (leb_size < 4096) {
            ctx_.error(ErrorCode::bad_geometry, 0, kInvalidLnum, 0,
                       "logical eraseblock is too small");
            return false;
        }
        ctx_.geometry_.peb_size = peb_size;
        ctx_.geometry_.leb_size = leb_size;
        ctx_.geometry_.vid_hdr_offset = vid_offset;
        ctx_.geometry_.data_offset = first.data_offset;
        ctx_.leb_size_ = leb_size;
        report().geometry = ctx_.geometry_;

        const std::uint64_t peb_count = ctx_.source_.size() / peb_size;
        if (ctx_.source_.size() % peb_size != 0) {
            ctx_.warning(ErrorCode::truncated, peb_count * peb_size, kInvalidLnum, 0,
                         "image ends in a partial PEB");
        }
        report().stats.pebs = peb_count;

        std::uint32_t image_seq = 0;
        for (std::uint64_t i = 0; i < peb_count; ++i) {
            const std::uint64_t physical = i * peb_size;
            if (!ctx_.read_exact(physical, kEcHeaderSize, ec_scratch_.data())) {
                ctx_.error(ErrorCode::io, physical, kInvalidLnum, 0, "cannot read EC header");
                continue;
            }
            if (all_erased(ec_scratch_.data(), ec_scratch_.size())) {
                continue;
            }
            const Buffer ec_buf(ec_scratch_.data(), ec_scratch_.size());
            if (ec_buf.u32(0) != kUbiEcMagic) {
                ctx_.error(ErrorCode::bad_magic, physical, kInvalidLnum, 0,
                           "PEB has no valid EC magic");
                continue;
            }
            EcHeader ec;
            std::string why;
            if (!parse_ec(ec_buf, ec, why)) {
                ctx_.error(ErrorCode::bad_ec_header, physical, kInvalidLnum, 0, why);
                continue;
            }
            if (i == 0) {
                image_seq = ec.info.image_seq;
            }
            validate_ec(ec.info, physical, peb_size, vid_offset, first.data_offset, image_seq);

            if (!ctx_.read_exact(physical + vid_offset, kVidHeaderSize, vid_scratch_.data())) {
                ctx_.error(ErrorCode::io, physical + vid_offset, kInvalidLnum, 0,
                           "cannot read VID header");
                continue;
            }
            const Buffer vid_buf(vid_scratch_.data(), vid_scratch_.size());
            if (vid_buf.u32(0) != kUbiVidMagic) {
                if (!all_erased(vid_scratch_.data(), vid_scratch_.size())) {
                    ctx_.error(ErrorCode::bad_vid_header, physical + vid_offset, kInvalidLnum, 0,
                               "PEB has non-erased bytes but no valid VID magic");
                }
                continue;
            }
            UbiVidInfo vid;
            if (!parse_vid(vid_buf, vid, why)) {
                ctx_.error(ErrorCode::bad_vid_header, physical + vid_offset, kInvalidLnum, 0, why);
                continue;
            }
            if (vid.volume_id > 127) {
                ctx_.error(ErrorCode::bad_vid_header, physical + vid_offset, vid.lnum, 0,
                           "UBI volume ID exceeds the official limit");
                continue;
            }
            if (vid.lnum > 0x7FFFFFFFU) {
                ctx_.error(ErrorCode::bad_vid_header, physical + vid_offset, vid.lnum, 0,
                           "UBI logical eraseblock number is implausible");
                continue;
            }
            if (vid.data_size > leb_size) {
                ctx_.error(ErrorCode::bad_vid_header, physical + vid_offset, vid.lnum, 0,
                           "VID data size exceeds the LEB");
                continue;
            }
            if (vid.volume_type == 4 &&
                (vid.used_ebs == 0 || vid.used_ebs > 0x7FFFFFFFU || vid.lnum >= vid.used_ebs)) {
                ctx_.error(ErrorCode::bad_vid_header, physical + vid_offset, vid.lnum, 0,
                           "invalid used_ebs in static volume VID header");
                continue;
            }
            vid.physical_offset = physical + first.data_offset;
            Record record;
            record.volume_id = vid.volume_id;
            record.lnum = vid.lnum;
            record.mapping.present = true;
            record.mapping.peb = static_cast<std::uint32_t>(i);
            record.mapping.physical = vid.physical_offset;
            record.mapping.data_size = vid.data_size;
            record.mapping.sqnum = vid.sqnum;
            record.mapping.vid = vid;
            volume_records_.push_back(record);
            if (vid.volume_type == 4) {
                verify_static_crc(record.mapping, leb_size);
            }
        }

        if (volume_records_.empty()) {
            ctx_.error(ErrorCode::missing_volume, 0, kInvalidLnum, 0,
                       "no valid UBI volume mappings were found");
            return false;
        }
        select_volume_mappings();
        return true;
    }

    void select_volume_mappings() {
        std::sort(volume_records_.begin(), volume_records_.end(), [](const Record &a, const Record &b) {
            if (a.volume_id != b.volume_id) {
                return a.volume_id < b.volume_id;
            }
            if (a.lnum != b.lnum) {
                return a.lnum < b.lnum;
            }
            if (a.mapping.sqnum != b.mapping.sqnum) {
                return a.mapping.sqnum < b.mapping.sqnum;
            }
            return a.mapping.peb < b.mapping.peb;
        });

        std::unordered_map<std::uint32_t, std::vector<Mapping>> per_volume;
        std::size_t i = 0;
        while (i < volume_records_.size()) {
            std::size_t j = i + 1;
            while (j < volume_records_.size() &&
                   volume_records_[j].volume_id == volume_records_[i].volume_id &&
                   volume_records_[j].lnum == volume_records_[i].lnum) {
                ++j;
            }
            const Record &winner = volume_records_[j - 1];
            if (!per_volume.contains(winner.volume_id)) {
                per_volume[winner.volume_id] = {};
            }
            auto &target = per_volume[winner.volume_id];
            if (target.size() < static_cast<std::size_t>(winner.lnum) + 1U) {
                target.resize(static_cast<std::size_t>(winner.lnum) + 1U);
            }
            target[winner.lnum] = winner.mapping;

            if (j - i > 1 && volume_records_[j - 2].mapping.sqnum == winner.mapping.sqnum) {
                ctx_.error(ErrorCode::duplicate_mapping, winner.mapping.physical, winner.lnum, 0,
                           "two current PEBs claim the same volume and LEB with equal sqnum");
            }
            i = j;
        }

        for (auto &[id, mappings] : per_volume) {
            auto first = std::find_if(mappings.begin(), mappings.end(),
                                      [](const Mapping &m) { return m.present; });
            if (first == mappings.end()) {
                continue;
            }
            if (!mappings.empty() && mappings[0].present) {
                std::uint8_t magic_bytes[4]{};
                if (ctx_.read_exact(mappings[0].physical, 4, magic_bytes) &&
                    Buffer(magic_bytes, 4).u32(0) == kNodeMagic) {
                    volumes_.push_back(id);
                }
            }
        }
        if (volumes_.empty()) {
            ctx_.error(ErrorCode::missing_volume, 0, kInvalidLnum, 0,
                       "no UBI volume has a UBIFS superblock at LEB 0");
            return;
        }
        std::sort(volumes_.begin(), volumes_.end());
        pending_volume_maps_ = std::move(per_volume);
    }

    std::unordered_map<std::uint32_t, std::vector<Mapping>> pending_volume_maps_;

    bool setup_raw_ubifs() {
        ctx_.leb_size_ = ctx_.geometry_.leb_size;
        ctx_.leb_count_ = 0;
        ctx_.mappings_.clear();
        volume_records_.clear();
        return true;
    }

    bool parse_sb_at_mapping(const Mapping &mapping, Superblock &output, bool diagnose) {
        if (mapping.physical > ctx_.source_.size() ||
            kSuperblockSize > ctx_.source_.size() - mapping.physical) {
            if (diagnose) {
                ctx_.error(ErrorCode::truncated, mapping.physical, mapping.vid.lnum, 0,
                           "superblock is outside the image");
            }
            return false;
        }
        if (!ctx_.read_exact(mapping.physical, kSuperblockSize, sb_scratch_.data())) {
            if (diagnose) {
                ctx_.error(ErrorCode::io, mapping.physical, mapping.vid.lnum, 0,
                           "cannot read superblock");
            }
            return false;
        }
        const Buffer buf(sb_scratch_.data(), sb_scratch_.size());
        std::string why;
        if (!parse_superblock(buf, output, why)) {
            if (diagnose) {
                ctx_.error(ErrorCode::bad_superblock, mapping.physical, mapping.vid.lnum, 0, why);
            }
            return false;
        }
        return true;
    }

    bool select_and_parse_superblock() {
        if (format_ == ImageFormat::ubifs) {
            if (ctx_.source_.size() < 24) {
                ctx_.error(ErrorCode::truncated, 0, 0, 0, "raw UBIFS image is too short");
                return false;
            }
            Mapping m;
            m.present = true;
            m.physical = 0;
            m.vid.lnum = 0;
            const std::uint32_t initial = ctx_.geometry_.leb_size;
            if (initial != 0 && initial < kSuperblockSize) {
                ctx_.error(ErrorCode::bad_geometry, 0, 0, 0, "configured LEB size is too small");
                return false;
            }
            if (!parse_sb_at_mapping(m, sb_, true)) {
                return false;
            }
            if (initial != 0 && initial != sb_.leb_size) {
                ctx_.error(ErrorCode::bad_geometry, 0, 0, 0,
                           "configured LEB size disagrees with the superblock");
                return false;
            }
            ctx_.leb_size_ = sb_.leb_size;
            ctx_.leb_count_ = sb_.leb_count;
            report().volume_id = 0;
            return true;
        }

        std::optional<std::uint32_t> selected;
        if (ctx_.options_.volume_id != kInvalidLnum) {
            if (pending_volume_maps_.contains(ctx_.options_.volume_id)) {
                selected = ctx_.options_.volume_id;
            }
        } else if (!volumes_.empty()) {
            for (std::uint32_t id : volumes_) {
                const auto &mappings = pending_volume_maps_.at(id);
                if (mappings.empty() || !mappings[0].present) {
                    continue;
                }
                Superblock candidate;
                if (parse_sb_at_mapping(mappings[0], candidate, false)) {
                    selected = id;
                    break;
                }
            }
        }
        if (!selected.has_value()) {
            ctx_.error(ErrorCode::missing_volume, 0, kInvalidLnum, 0,
                       "requested UBIFS volume was not found");
            return false;
        }
        report().volume_id = *selected;
        const auto &mappings = pending_volume_maps_.at(*selected);
        if (mappings.empty() || !mappings[0].present) {
            ctx_.error(ErrorCode::missing_volume, mappings.empty() ? 0 : mappings[0].physical,
                       kInvalidLnum, 0, "selected volume has no LEB 0");
            return false;
        }
        if (!parse_sb_at_mapping(mappings[0], sb_, true)) {
            return false;
        }
        if (ctx_.geometry_.leb_size != 0 && ctx_.geometry_.leb_size != sb_.leb_size) {
            ctx_.error(ErrorCode::bad_geometry, mappings[0].physical, 0, 0,
                       "UBI LEB size disagrees with the UBIFS superblock");
            return false;
        }
        ctx_.leb_size_ = sb_.leb_size;
        ctx_.leb_count_ = sb_.leb_count;
        ctx_.mappings_.assign(sb_.leb_count, Mapping{});
        for (const auto &mapping : mappings) {
            if (!mapping.present) {
                continue;
            }
            if (mapping.vid.lnum >= sb_.leb_count) {
                ctx_.error(ErrorCode::offset_out_of_range, mapping.physical, mapping.vid.lnum, 0,
                           "mapped LEB lies beyond the superblock LEB count");
                continue;
            }
            ctx_.mappings_[mapping.vid.lnum] = mapping;
            ++report().stats.mapped_lebs;
        }
        return true;
    }

    void finalize_geometry() {
        if (format_ == ImageFormat::ubifs) {
            if (sb_.leb_size == 0) {
                return;
            }
            ctx_.mappings_.assign(sb_.leb_count, Mapping{});
            const std::uint64_t required =
                static_cast<std::uint64_t>(sb_.leb_count) * sb_.leb_size;
            if (ctx_.source_.size() < required) {
                ctx_.warning(ErrorCode::truncated, ctx_.source_.size(), kInvalidLnum, 0,
                             "raw UBIFS image is shorter than leb_count * leb_size");
            }
            for (std::uint32_t lnum = 0; lnum < sb_.leb_count; ++lnum) {
                const std::uint64_t physical = static_cast<std::uint64_t>(lnum) * sb_.leb_size;
                if (physical + sb_.leb_size > ctx_.source_.size()) {
                    break;
                }
                Mapping &mapping = ctx_.mappings_[lnum];
                mapping.present = true;
                mapping.physical = physical;
                mapping.data_size = sb_.leb_size;
                mapping.vid.lnum = lnum;
                mapping.vid.data_size = sb_.leb_size;
                ++report().stats.mapped_lebs;
            }
            if (ctx_.source_.size() > required) {
                ctx_.warning(ErrorCode::bad_geometry, required, kInvalidLnum, 0,
                             "bytes exist beyond the superblock LEB count");
            }
        }
        ctx_.main_start_ = 3U + sb_.log_lebs + sb_.lpt_lebs + sb_.orph_lebs;
        report().geometry.leb_size = sb_.leb_size;
        report().geometry.min_io_size = sb_.min_io_size;
        report().superblock = sb_;
        if (ctx_.leb_size_ != sb_.leb_size) {
            ctx_.error(ErrorCode::bad_geometry, 0, kInvalidLnum, 0,
                       "internal LEB geometry mismatch");
        }
    }

    bool master_at(std::uint32_t lnum, Master &mst, bool diagnose) {
        const auto mapping = ctx_.mapping(lnum);
        if (!mapping.has_value()) {
            if (diagnose) {
                ctx_.error(ErrorCode::missing_master, 0, lnum, 0,
                           "master node LEB is not mapped");
            }
            return false;
        }
        if (!ctx_.read_exact(mapping->physical, kMasterSize, mst_scratch_.data())) {
            if (diagnose) {
                ctx_.error(ErrorCode::io, mapping->physical, lnum, 0, "cannot read master node");
            }
            return false;
        }
        const Buffer buf(mst_scratch_.data(), mst_scratch_.size());
        std::string why;
        if (!parse_master(buf, mst, why)) {
            mst.present = true;
            mst.valid = false;
            if (diagnose) {
                ctx_.error(ErrorCode::bad_master, mapping->physical, lnum, 0, why);
            }
            return false;
        }
        return true;
    }

    bool valid_master_fields(const Master &mst) {
        if (mst.index_head_lnum >= sb_.leb_count ||
            mst.index_head_offset >= sb_.leb_size) {
            ctx_.error(ErrorCode::bad_master, 0, 1, 0,
                       "index head lies outside the volume");
            return false;
        }
        if (!ctx_.mapping(mst.index_head_lnum).has_value()) {
            ctx_.error(ErrorCode::bad_master, 0, mst.index_head_lnum, 0,
                       "index head LEB is not mapped");
            return false;
        }
        if (mst.index_head_lnum < ctx_.main_start_) {
            ctx_.error(ErrorCode::bad_master, 0, mst.index_head_lnum, 0,
                       "index head points into a fixed metadata area");
            return false;
        }
        if (mst.lpt_lnum >= sb_.leb_count || mst.lpt_offset >= sb_.leb_size ||
            mst.ltab_lnum >= sb_.leb_count || mst.ltab_offset >= sb_.leb_size) {
            ctx_.error(ErrorCode::bad_master, 0, mst.lpt_lnum, 0,
                       "LPT references lie outside the volume");
            return false;
        }
        if (!ctx_.mapping(mst.lpt_lnum).has_value() ||
            !ctx_.mapping(mst.ltab_lnum).has_value()) {
            ctx_.error(ErrorCode::bad_master, 0, mst.lpt_lnum, 0,
                       "LPT referenced LEB is not mapped");
            return false;
        }
        if (mst.lpt_lnum < 3U + sb_.log_lebs ||
            mst.lpt_lnum >= 3U + sb_.log_lebs + sb_.lpt_lebs ||
            mst.ltab_lnum < 3U + sb_.log_lebs ||
            mst.ltab_lnum >= 3U + sb_.log_lebs + sb_.lpt_lebs) {
            ctx_.error(ErrorCode::bad_master, 0, mst.lpt_lnum, 0,
                       "LPT reference lies outside the LPT area");
            return false;
        }
        if (mst.empty_lebs > sb_.leb_count || mst.taken_empty_lebs > sb_.leb_count ||
            mst.index_lebs > sb_.leb_count) {
            ctx_.error(ErrorCode::bad_master, 0, 1, 0,
                       "master LEB accounting exceeds leb_count");
            return false;
        }
        const std::uint64_t capacity =
            static_cast<std::uint64_t>(sb_.leb_count) * sb_.leb_size;
        if (mst.total_free > capacity || mst.total_dirty > capacity ||
            mst.total_used > capacity || mst.total_dead > capacity ||
            mst.total_dark > capacity) {
            ctx_.error(ErrorCode::bad_master, 0, 1, 0,
                       "master byte accounting exceeds volume capacity");
            return false;
        }
        return true;
    }

    bool parse_masters() {
        Master first;
        Master second;
        const bool first_ok = master_at(1, first, true);
        const bool second_ok = master_at(2, second, true);
        masters_[0] = first;
        masters_[1] = second;
        report().masters[0] = first;
        report().masters[1] = second;
        if (!first_ok && !second_ok) {
            ctx_.error(ErrorCode::missing_master, 0, 1, 0, "both master nodes are unusable");
            return false;
        }
        if ((!first_ok || !second_ok) && ctx_.options_.require_both_masters) {
            ctx_.error(ErrorCode::missing_master, 0, !first_ok ? 1 : 2, 0,
                       "one master node copy is missing or corrupt");
            return false;
        }
        if (first_ok && second_ok) {
            chosen_master_ = first.commit_number >= second.commit_number ? first : second;
        } else {
            chosen_master_ = first_ok ? first : second;
        }
        if (!valid_master_fields(chosen_master_)) {
            return false;
        }
        have_master_ = true;
        return true;
    }

    bool read_lpt_node(std::uint32_t lnum, std::uint32_t offset, LptNodeInfo &info,
                       bool diagnose) {
        const auto mapping = ctx_.mapping(lnum);
        if (!mapping.has_value()) {
            if (diagnose) {
                ctx_.error(ErrorCode::missing_lpt, 0, lnum, offset,
                           "LPT node LEB is not mapped");
            }
            return false;
        }
        if (offset > ctx_.leb_size_ || kLptNodeSize > ctx_.leb_size_ - offset) {
            if (diagnose) {
                ctx_.error(ErrorCode::bad_lpt, mapping->physical + offset, lnum, offset,
                           "LPT node lies outside its LEB");
            }
            return false;
        }
        const std::uint64_t physical = mapping->physical + offset;
        std::array<std::uint8_t, kLptNodeSize> raw{};
        if (!ctx_.read_exact(physical, kLptNodeSize, raw.data())) {
            if (diagnose) {
                ctx_.error(ErrorCode::io, physical, lnum, offset, "cannot read LPT node");
            }
            return false;
        }
        const Buffer buf(raw.data(), raw.size());
        if (buf.u32(0) != kNodeMagic) {
            if (diagnose) {
                ctx_.error(ErrorCode::bad_lpt, physical, lnum, offset,
                           "LPT node has invalid magic");
            }
            return false;
        }
        report().stats.crc_bytes += kLptNodeSize - 8U;
        if (crc32_ubi(kCrcSeed, buf.ptr(8), kLptNodeSize - 8U) != buf.u32(4)) {
            if (diagnose) {
                ctx_.error(ErrorCode::bad_crc, physical, lnum, offset,
                           "LPT node CRC32 mismatch");
            }
            return false;
        }
        const std::uint8_t type = buf.u8(10);
        if (type > 2) {
            if (diagnose) {
                ctx_.error(ErrorCode::bad_lpt, physical, lnum, offset,
                           "unknown LPT node type");
            }
            return false;
        }
        if (buf.u8(11) != 0) {
            if (diagnose) {
                ctx_.error(ErrorCode::bad_lpt, physical, lnum, offset,
                           "LPT node reserved byte is not zero");
            }
            return false;
        }
        const std::uint16_t node_lnum = buf.u16(8);
        if (type == 1 && node_lnum != kInvalid16 && node_lnum >= sb_.leb_count) {
            if (diagnose) {
                ctx_.error(ErrorCode::bad_lpt, physical, lnum, offset,
                           "LPT lprops node refers to an out-of-range LEB");
            }
            return false;
        }
        info.valid = true;
        info.lnum = lnum;
        info.offset = offset;
        info.type = type;
        info.node_lnum = node_lnum;
        ++report().stats.nodes_checked;
        return true;
    }

    bool validate_lpt() {
        if (!have_master_) {
            return false;
        }
        if (chosen_master_.lpt_lnum == kInvalidLnum ||
            chosen_master_.ltab_lnum == kInvalidLnum) {
            ctx_.error(ErrorCode::missing_lpt, 0, kInvalidLnum, 0,
                       "master has no LPT references");
            return false;
        }
        if (!read_lpt_node(chosen_master_.lpt_lnum, chosen_master_.lpt_offset, lpt_head_, true) ||
            !read_lpt_node(chosen_master_.ltab_lnum, chosen_master_.ltab_offset, ltab_head_, true)) {
            return false;
        }
        if (lpt_head_.type != 1) {
            ctx_.error(ErrorCode::bad_lpt, 0, lpt_head_.lnum, lpt_head_.offset,
                       "master LPT pointer does not reference an lprops leaf");
            return false;
        }
        if (ltab_head_.type != 0) {
            ctx_.error(ErrorCode::bad_lpt, 0, ltab_head_.lnum, ltab_head_.offset,
                       "master LTAB pointer does not reference an LTAB node");
            return false;
        }

        report().lpt.present = true;
        const std::uint32_t lpt_start = 3U + sb_.log_lebs;
        const std::uint32_t lpt_end = lpt_start + sb_.lpt_lebs;
        report().lpt.nodes_checked = 2;
        report().lpt.lprops_nodes = 1;
        report().lpt.ltab_nodes = 1;

        for (std::uint32_t lnum = lpt_start; lnum < lpt_end; ++lnum) {
            std::vector<std::uint8_t> data;
            if (!ctx_.read_leb(lnum, data)) {
                continue;
            }
            if (all_erased(data.data(), data.size())) {
                continue;
            }
            for (std::uint32_t offset = 0; offset + kLptNodeSize <= ctx_.leb_size_;
                 offset += kLptNodeSize) {
                const Buffer buf(data.data() + offset, kLptNodeSize);
                if (buf.u32(0) != kNodeMagic) {
                    continue;
                }
                LptNodeInfo info;
                if (read_lpt_node(lnum, offset, info, true)) {
                    if (info.type == 0) {
                        ++report().lpt.ltab_nodes;
                    } else if (info.type == 1) {
                        ++report().lpt.lprops_nodes;
                    }
                }
            }
        }
        if (report().lpt.lprops_nodes == 0 || report().lpt.ltab_nodes == 0) {
            ctx_.error(ErrorCode::missing_lpt, 0, kInvalidLnum, 0,
                       "LPT area does not contain both lprops and LTAB nodes");
            return false;
        }
        report().lpt.valid = true;
        return true;
    }

    enum class ScanPolicy : std::uint8_t { main_area, journal, orphan_area };

    bool parse_node_buffer(std::uint32_t lnum, std::uint32_t offset, Buffer buf,
                           ScanPolicy policy, NodeRecord &record, bool from_tree) {
        std::uint32_t length = 0;
        if (!valid_node_header(buf, length)) {
            ctx_.error(ErrorCode::bad_length, 0, lnum, offset,
                       "node header has invalid magic or length");
            return false;
        }
        const std::uint8_t type = buf.u8(16);
        if (type > kMaxNodeType) {
            ctx_.error(ErrorCode::bad_type, 0, lnum, offset, "unknown UBIFS node type");
            return false;
        }
        if (length < min_node_size(type)) {
            ctx_.error(ErrorCode::bad_length, 0, lnum, offset,
                       "node length is below the official minimum");
            return false;
        }
        report().stats.crc_bytes += length - 8U;
        const bool crc_ok = node_crc_ok(buf, length);
        if (!crc_ok) {
            if (policy == ScanPolicy::journal) {
                ctx_.warning(ErrorCode::incomplete_node, 0, lnum, offset,
                             "journal node CRC32 mismatch (recoverable journal tail)");
            } else {
                ctx_.error(ErrorCode::bad_crc, 0, lnum, offset,
                           "node CRC32 mismatch");
            }
            return false;
        }

        NodeRecord parsed;
        parsed.lnum = lnum;
        parsed.offset = offset;
        parsed.length = length;
        parsed.type = type;
        parsed.group_type = buf.u8(17);
        parsed.sqnum = buf.u64(8);
        if (buf.u8(18) != 0 || buf.u8(19) != 0) {
            ctx_.error(ErrorCode::bad_type, 0, lnum, offset,
                       "common node padding is not zero");
            return false;
        }

        if ((type >= kInoNode && type <= kTrunNode) || type == kRefNode) {
            parsed.key = Key::read(buf.ptr(24));
            if (!key_valid_shape(parsed.key)) {
                ctx_.error(ErrorCode::bad_key, 0, lnum, offset,
                           "key type lies outside the official range");
                return false;
            }
        }

        if (type == kIdxNode) {
            std::string why;
            if (!parse_index(ctx_, buf, parsed, why)) {
                ctx_.error(ErrorCode::bad_branch, 0, lnum, offset, why);
                return false;
            }
            ++report().stats.index_nodes;
        } else if (type <= kTrunNode) {
            std::string why;
            if (!validate_leaf_payload(ctx_, buf, parsed, why)) {
                ctx_.error(ErrorCode::bad_leaf_key, 0, lnum, offset, why);
                return false;
            }
            ++report().stats.leaf_nodes;
            if (type == kDataNode) {
                ++report().stats.data_nodes;
            }
        }

        ++report().stats.nodes_checked;
        if (ctx_.records_.size() >= ctx_.options_.max_nodes) {
            ctx_.error(ErrorCode::resource_limit, 0, lnum, offset,
                       "node metadata limit exceeded");
            node_limit_hit_ = true;
            return false;
        }
        if (ctx_.options_.retain_nodes) {
            NodeInfo info;
            info.lnum = parsed.lnum;
            info.offset = parsed.offset;
            info.length = parsed.length;
            info.type = parsed.type;
            info.sqnum = parsed.sqnum;
            if (buf.size() >= 40 && ((parsed.type >= kInoNode && parsed.type <= kTrunNode) ||
                                     parsed.type == kRefNode)) {
                std::memcpy(info.key, buf.ptr(24), 16);
            }
            report().nodes.push_back(info);
        }
        auto [it, inserted] = ctx_.records_.emplace(location(lnum, offset), std::move(parsed));
        if (!inserted) {
            ctx_.error(ErrorCode::bad_branch, 0, lnum, offset, "duplicate node location");
            return false;
        }
        (void)record;
        (void)from_tree;
        return true;
    }

    bool parse_node_fetched(std::uint32_t lnum, std::uint32_t offset, NodeRecord &out) {
        const std::uint64_t key = location(lnum, offset);
        auto it = ctx_.records_.find(key);
        if (it != ctx_.records_.end()) {
            out = it->second;
            return true;
        }
        const auto mapping = ctx_.mapping(lnum);
        if (!mapping.has_value() || offset >= ctx_.leb_size_ ||
            kCommonHeaderSize > ctx_.leb_size_ - offset) {
            ctx_.error(ErrorCode::offset_out_of_range, 0, lnum, offset,
                       "branch points outside a mapped LEB");
            return false;
        }
        std::uint8_t header[kCommonHeaderSize]{};
        const std::uint64_t physical = mapping->physical + offset;
        if (!ctx_.read_exact(physical, kCommonHeaderSize, header)) {
            ctx_.error(ErrorCode::io, physical, lnum, offset, "cannot read referenced node");
            return false;
        }
        const Buffer hb(header, sizeof(header));
        if (hb.u32(0) != kNodeMagic) {
            ctx_.error(ErrorCode::bad_magic, physical, lnum, offset,
                       "branch target does not begin with a UBIFS node");
            return false;
        }
        const std::uint32_t length = hb.u32(20);
        if (length < kCommonHeaderSize || length > ctx_.leb_size_ - offset) {
            ctx_.error(ErrorCode::bad_length, physical, lnum, offset,
                       "branch target node length overruns its LEB");
            return false;
        }
        std::vector<std::uint8_t> bytes(length);
        if (!ctx_.read_exact(physical, length, bytes.data())) {
            ctx_.error(ErrorCode::io, physical, lnum, offset, "cannot read referenced node");
            return false;
        }
        const Buffer buf(bytes.data(), bytes.size());
        if (!parse_node_buffer(lnum, offset, buf, ScanPolicy::main_area, out, true)) {
            return false;
        }
        return true;
    }

    void scan_leb(std::uint32_t lnum, ScanPolicy policy) {
        if (node_limit_hit_) {
            return;
        }
        std::vector<std::uint8_t> data;
        if (!ctx_.read_leb(lnum, data)) {
            return;
        }
        if (all_erased(data.data(), data.size())) {
            return;
        }
        bool seen_node = false;
        std::uint32_t pos = 0;
        while (pos + kCommonHeaderSize <= ctx_.leb_size_) {
            const Buffer probe(data.data() + pos, kCommonHeaderSize);
            if (probe.u32(0) != kNodeMagic) {
                if (all_erased(data.data() + pos, data.size() - pos)) {
                    break;
                }
                pos += 8;
                continue;
            }
            const std::uint32_t length = probe.u32(20);
            if (length < kCommonHeaderSize || length > ctx_.leb_size_ - pos) {
                const bool tail_erased =
                    all_erased(data.data() + pos + kCommonHeaderSize,
                               data.size() - pos - kCommonHeaderSize);
                if (policy == ScanPolicy::journal) {
                    ctx_.warning(ErrorCode::incomplete_node, 0, lnum, pos,
                                 "incomplete journal node length");
                } else {
                    ctx_.error(ErrorCode::incomplete_node, 0, lnum, pos,
                               tail_erased ? "incomplete node at end of LEB"
                                           : "node length overruns the LEB");
                }
                pos += 8;
                continue;
            }
            const Buffer node(data.data() + pos, length);
            NodeRecord record;
            if (parse_node_buffer(lnum, pos, node, policy, record, false)) {
                seen_node = true;
            } else {
                ++report().stats.nodes_skipped;
            }
            const std::uint32_t advance = align8(length);
            pos += advance < 8U ? 8U : advance;
            if (pos > ctx_.leb_size_) {
                break;
            }
        }
        if (!seen_node && !all_zero_or_erased(data.data(), data.size()) &&
            policy != ScanPolicy::journal) {
            ctx_.error(ErrorCode::bad_magic, 0, lnum, 0,
                       "occupied LEB contains no valid UBIFS nodes");
        }
    }

    void scan_fixed_areas() {
        const std::uint32_t log_start = 3;
        const std::uint32_t log_end = log_start + sb_.log_lebs;
        for (std::uint32_t lnum = log_start; lnum < log_end; ++lnum) {
            scan_leb(lnum, ScanPolicy::journal);
        }
        const std::uint32_t orphan_start = log_end + sb_.lpt_lebs;
        for (std::uint32_t lnum = orphan_start; lnum < ctx_.main_start_; ++lnum) {
            scan_leb(lnum, ScanPolicy::orphan_area);
        }
    }

    void scan_main_area() {
        for (std::uint32_t lnum = ctx_.main_start_; lnum < sb_.leb_count; ++lnum) {
            if (!ctx_.mapping(lnum).has_value()) {
                continue;
            }
            scan_leb(lnum, ScanPolicy::main_area);
            if (node_limit_hit_) {
                break;
            }
        }
    }

    bool child_level_ok(const NodeRecord &parent, const NodeRecord &child) {
        if (parent.level == 0) {
            return child.type <= kTrunNode || child.type == kRefNode;
        }
        return child.type == kIdxNode && child.level + 1U == parent.level;
    }

    bool walk_index(std::uint32_t lnum, std::uint32_t offset, bool root,
                    std::optional<Key> &first_key, std::optional<Key> &last_key) {
        if (++nodes_walked_ > ctx_.options_.max_nodes) {
            ctx_.error(ErrorCode::resource_limit, 0, lnum, offset,
                       "index traversal exceeded node limit");
            return false;
        }
        NodeRecord parent;
        if (!parse_node_fetched(lnum, offset, parent)) {
            return false;
        }
        if (parent.type != kIdxNode) {
            ctx_.error(ErrorCode::bad_branch, 0, lnum, offset,
                       "index tree entry is not an index node");
            return false;
        }
        if (parent.walk_state == 1) {
            ctx_.error(ErrorCode::branch_cycle, 0, lnum, offset,
                       "index branch creates a cycle");
            return false;
        }
        if (parent.walk_state == 2) {
            ctx_.error(ErrorCode::bad_branch, 0, lnum, offset,
                       "index branch target is shared or revisited");
            return false;
        }
        auto it = ctx_.records_.find(location(lnum, offset));
        if (it != ctx_.records_.end()) {
            it->second.walk_state = 1;
        }
        if (parent.child_count == 0) {
            ctx_.error(ErrorCode::bad_branch, 0, lnum, offset,
                       "index node has no branches");
            return false;
        }
        first_key.reset();
        last_key.reset();
        std::optional<Key> previous_branch_key;
        for (std::uint16_t i = 0; i < parent.child_count; ++i) {
            const Branch &branch = parent.branches[i];
            if (previous_branch_key.has_value() && !(*previous_branch_key < branch.key)) {
                ctx_.error(ErrorCode::key_order, 0, lnum, offset,
                           "index branch keys are not strictly increasing");
                return false;
            }
            previous_branch_key = branch.key;
            if (!key_valid_shape(branch.key)) {
                ctx_.error(ErrorCode::bad_key, 0, lnum, offset,
                           "index branch key type lies outside the official range");
                return false;
            }
            if (branch.lnum >= sb_.leb_count) {
                ctx_.error(ErrorCode::offset_out_of_range, 0, lnum, offset,
                           "index branch LEB is outside the volume");
                return false;
            }
            if (branch.offset >= ctx_.leb_size_ ||
                (branch.offset & 7U) != 0 || kCommonHeaderSize > ctx_.leb_size_ - branch.offset) {
                ctx_.error(ErrorCode::offset_out_of_range, 0, lnum, offset,
                           "index branch offset is invalid");
                return false;
            }
            if (branch.lnum == lnum && branch.offset == offset) {
                ctx_.error(ErrorCode::self_reference, 0, lnum, offset,
                           "index branch references its own node");
                return false;
            }
            if (branch.lnum < ctx_.main_start_) {
                ctx_.error(ErrorCode::bad_branch, 0, lnum, offset,
                           "index branch points into fixed metadata");
                return false;
            }
            if (!ctx_.mapping(branch.lnum).has_value()) {
                ctx_.error(ErrorCode::offset_out_of_range, 0, lnum, offset,
                           "index branch LEB is not mapped");
                return false;
            }
            if (branch.length != 0 && branch.length < kCommonHeaderSize) {
                ctx_.error(ErrorCode::bad_branch, 0, lnum, offset,
                           "index branch length is too small");
                return false;
            }
            if (branch.offset + (branch.length == 0 ? kCommonHeaderSize : branch.length) >
                ctx_.leb_size_) {
                ctx_.error(ErrorCode::offset_out_of_range, 0, lnum, offset,
                           "index branch length overruns the target LEB");
                return false;
            }

            NodeRecord child;
            if (!parse_node_fetched(branch.lnum, branch.offset, child)) {
                return false;
            }
            if (branch.length != 0 && child.length != branch.length) {
                ctx_.error(ErrorCode::bad_branch, 0, lnum, offset,
                           "index branch length disagrees with the target node");
                return false;
            }
            if (!child_level_ok(parent, child)) {
                ctx_.error(ErrorCode::bad_branch, 0, lnum, offset,
                           "index branch target has an invalid level or type");
                return false;
            }
            if (child.type == kIdxNode) {
                if (child.branches.empty() || child.branches.front().key != branch.key) {
                    ctx_.error(ErrorCode::bad_key, 0, lnum, offset,
                               "index branch key is not the child's first key");
                    return false;
                }
            } else {
                if (child.key != branch.key || !expected_key_type(child.type, child.key.type())) {
                    ctx_.error(ErrorCode::bad_key, 0, lnum, offset,
                               "leaf key does not match the index branch key");
                    return false;
                }
            }

            std::optional<Key> child_first;
            std::optional<Key> child_last;
            if (child.type == kIdxNode) {
                if (!walk_index(branch.lnum, branch.offset, false, child_first, child_last)) {
                    return false;
                }
                if (!child_first.has_value() || *child_first != branch.key) {
                    ctx_.error(ErrorCode::bad_key, 0, lnum, offset,
                               "child subtree first key does not match branch key");
                    return false;
                }
            } else {
                child_first = child.key;
                child_last = child.key;
                if (last_leaf_key_.has_value() && !(*last_leaf_key_ < child.key)) {
                    ctx_.error(ErrorCode::key_order, 0, branch.lnum, branch.offset,
                               "leaf keys are not strictly increasing");
                    return false;
                }
                last_leaf_key_ = child.key;
                ++tree_leaves_;
            }
            if (!first_key.has_value()) {
                first_key = child_first;
            }
            if (previous_branch_key.has_value() && i > 0 && last_key.has_value() &&
                child_first.has_value() && !(*last_key < *child_first)) {
                ctx_.error(ErrorCode::key_order, 0, lnum, offset,
                           "index child ranges overlap");
                return false;
            }
            last_key = child_last;
        }
        if (!first_key.has_value()) {
            ctx_.error(ErrorCode::bad_key, 0, lnum, offset,
                       "index node does not lead to a leaf");
            return false;
        }
        auto state_it = ctx_.records_.find(location(lnum, offset));
        if (state_it != ctx_.records_.end()) {
            state_it->second.walk_state = 2;
        }
        (void)root;
        return true;
    }

    void walk_index_tree() {
        if (!have_master_) {
            return;
        }
        std::optional<Key> first;
        std::optional<Key> last;
        const std::uint32_t root_lnum = chosen_master_.index_head_lnum;
        const std::uint32_t root_offset = chosen_master_.index_head_offset;
        if (!walk_index(root_lnum, root_offset, true, first, last)) {
            return;
        }
        if (tree_leaves_ == 0) {
            ctx_.error(ErrorCode::bad_branch, 0, root_lnum, root_offset,
                       "index tree contains no leaf nodes");
        }
    }

    bool node_limit_hit_ = false;
};

} // namespace

Report validate(Source &source, const Geometry &geometry, const Options &options) {
    Report report;
    ValidatorImpl validator(source, geometry, options, report);
    validator.run();
    return report;
}

} // namespace ubifs
