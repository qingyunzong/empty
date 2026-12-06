#include "bcfs/node_store.h"

#include <cstring>
#include <type_traits>

#include "bcfs/crc32.h"

namespace bcfs {

namespace {

template <typename T>
void put_u(std::string& out, T value) {
    static_assert(std::is_trivially_copyable_v<T>);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        out.push_back(static_cast<char>(
            (static_cast<uint64_t>(value) >> (8u * i)) & 0xffu));
    }
}

template <typename T>
[[nodiscard]] bool get_u(const std::string& in, std::size_t& pos, T& out) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (pos + sizeof(T) > in.size()) return false;
    uint64_t value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        value |= static_cast<uint64_t>(static_cast<uint8_t>(in[pos + i]))
                 << (8u * i);
    }
    pos += sizeof(T);
    out = static_cast<T>(value);
    return true;
}

}  // namespace

std::string encode_node_image(const NodeImage& image) {
    std::string body;
    put_u<uint64_t>(body, image.id);
    put_u<uint8_t>(body, image.is_leaf ? 1u : 0u);
    put_u<uint64_t>(body, image.next_leaf);
    put_u<uint64_t>(body, image.last_journal_seq);
    if (image.is_leaf) {
        put_u<uint32_t>(body, static_cast<uint32_t>(image.entries.size()));
        for (const BKey& b : image.entries) {
            put_u<uint64_t>(body, b.key.inode);
            put_u<uint64_t>(body, b.key.offset_end);
            put_u<uint32_t>(body, b.key.snapshot);
            put_u<uint64_t>(body, b.offset_start);
            put_u<uint64_t>(body, b.phys_addr);
            put_u<uint64_t>(body, b.phys_len);
            put_u<uint8_t>(body, static_cast<uint8_t>(b.flags));
            put_u<uint64_t>(body, b.journal_seq);
        }
    } else {
        put_u<uint32_t>(body, static_cast<uint32_t>(image.children.size()));
        for (const ChildRef& ref : image.children) {
            put_u<uint64_t>(body, ref.id);
            put_u<uint8_t>(body, ref.is_leaf ? 1u : 0u);
            put_u<uint64_t>(body, ref.sep.inode);
            put_u<uint64_t>(body, ref.sep.offset_end);
            put_u<uint32_t>(body, ref.sep.snapshot);
        }
    }

    std::string frame;
    constexpr uint32_t kMagic = 0x4e4f4445u;  // "NODE"
    put_u<uint32_t>(frame, kMagic);
    put_u<uint32_t>(frame, static_cast<uint32_t>(body.size()));
    put_u<uint32_t>(frame, crc32_ieee(body.data(), body.size()));
    frame += body;
    return frame;
}

bool decode_node_image(const std::string& bytes, NodeImage& out) noexcept {
    std::size_t pos = 0;
    uint32_t magic = 0;
    uint32_t len = 0;
    uint32_t crc = 0;
    if (!get_u(bytes, pos, magic) || !get_u(bytes, pos, len) ||
        !get_u(bytes, pos, crc)) {
        return false;
    }
    constexpr uint32_t kMagic = 0x4e4f4445u;
    if (magic != kMagic || pos + len != bytes.size()) return false;
    std::string body = bytes.substr(pos, len);
    if (crc32_ieee(body.data(), body.size()) != crc) return false;

    std::size_t p = 0;
    uint8_t leaf_flag = 0;
    if (!get_u(body, p, out.id) || !get_u(body, p, leaf_flag) ||
        !get_u(body, p, out.next_leaf) ||
        !get_u(body, p, out.last_journal_seq)) {
        return false;
    }
    out.is_leaf = leaf_flag != 0;
    uint32_t count = 0;
    if (!get_u(body, p, count)) return false;
    if (out.is_leaf) {
        out.entries.clear();
        for (uint32_t i = 0; i < count; ++i) {
            BKey b{};
            uint8_t flag = 0;
            if (!get_u(body, p, b.key.inode) ||
                !get_u(body, p, b.key.offset_end) ||
                !get_u(body, p, b.key.snapshot) ||
                !get_u(body, p, b.offset_start) ||
                !get_u(body, p, b.phys_addr) ||
                !get_u(body, p, b.phys_len) || !get_u(body, p, flag) ||
                !get_u(body, p, b.journal_seq)) {
                return false;
            }
            b.flags = flag != 0 ? BKeyFlags::kWhiteout : BKeyFlags::kData;
            if (b.offset_start > b.key.offset_end) return false;
            out.entries.push_back(b);
        }
    } else {
        out.children.clear();
        for (uint32_t i = 0; i < count; ++i) {
            ChildRef ref{};
            uint8_t leaf_flag2 = 0;
            if (!get_u(body, p, ref.id) || !get_u(body, p, leaf_flag2) ||
                !get_u(body, p, ref.sep.inode) ||
                !get_u(body, p, ref.sep.offset_end) ||
                !get_u(body, p, ref.sep.snapshot)) {
                return false;
            }
            ref.is_leaf = leaf_flag2 != 0;
            out.children.push_back(ref);
        }
    }
    return p == body.size();
}

bool NodeStore::load(uint64_t id, NodeImage& out) const {
    auto it = images_.find(id);
    if (it == images_.end()) return false;
    return decode_node_image(it->second.bytes, out);
}

void NodeStore::store(const NodeImage& image) {
    images_[image.id] = StoredImage{encode_node_image(image),
                                    image.last_journal_seq};
    highest_id_ = std::max(highest_id_, image.id);
}

std::size_t NodeStore::simulate_crash(uint64_t seq) {
    std::size_t removed = 0;
    for (auto it = images_.begin(); it != images_.end();) {
        if (it->second.last_journal_seq > seq) {
            it = images_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

std::size_t NodeStore::drop_random_images(uint64_t seed,
                                          unsigned keep_percent) {
    std::size_t removed = 0;
    uint64_t state = seed == 0 ? 0x9e3779b97f4a7c15ull : seed;
    for (auto it = images_.begin(); it != images_.end();) {
        // SplitMix64 step for a deterministic per-node decision.
        state += 0x9e3779b97f4a7c15ull;
        uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        z ^= z >> 31;
        unsigned value = static_cast<unsigned>(z % 100u);
        if (value >= keep_percent) {
            it = images_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

void NodeStore::corrupt_image(uint64_t id) {
    auto it = images_.find(id);
    if (it == images_.end() || it->second.bytes.empty()) return;
    it->second.bytes[it->second.bytes.size() / 2] =
        static_cast<char>(static_cast<uint8_t>(
                              it->second.bytes[it->second.bytes.size() / 2]) ^
                          0xa5u);
}

}  // namespace bcfs
