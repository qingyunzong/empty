#include "hammer2/tree.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "hammer2/error.hpp"

namespace hammer2 {

namespace {

constexpr std::array<std::uint8_t, 4> kNodeMagic = {'H', '2', 'M', 'T'};

void append_magic(std::uint8_t* output) {
    std::memcpy(output, kNodeMagic.data(), kNodeMagic.size());
}

} // namespace

Node decode_node(const std::vector<std::uint8_t>& block) {
    if (block.size() < 32U) {
        throw ChecksumError("node block is shorter than its header");
    }
    if (std::memcmp(block.data(), kNodeMagic.data(), kNodeMagic.size()) != 0) {
        throw ChecksumError("node magic does not match HAMMER2 Merkle node");
    }

    const std::uint16_t version = BlockRef::read_le_u16(block.data() + 4);
    if (version != 1U) {
        throw ChecksumError("unsupported Merkle node version");
    }

    const auto kind_value = BlockRef::read_le_u16(block.data() + 6);
    if (kind_value != static_cast<std::uint16_t>(NodeKind::Leaf) &&
        kind_value != static_cast<std::uint16_t>(NodeKind::Internal)) {
        throw ChecksumError("unknown Merkle node kind");
    }

    const std::uint32_t count = BlockRef::read_le_u32(block.data() + 8);
    Node node;
    node.kind = static_cast<NodeKind>(kind_value);
    node.tid = BlockRef::read_le_u64(block.data() + 16);

    std::size_t offset = 32U;
    if (node.kind == NodeKind::Leaf) {
        if (count > kLeafMaxEntries) {
            throw ChecksumError("leaf node exceeds its fixed capacity");
        }
        const std::size_t expected = 32U + static_cast<std::size_t>(count) * 16U;
        if (block.size() < expected) {
            throw ChecksumError("truncated leaf node");
        }

        node.keys.resize(count);
        node.values.resize(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            node.keys[index] = BlockRef::read_le_u64(block.data() + offset);
            offset += 8U;
            node.values[index] = BlockRef::read_le_u64(block.data() + offset);
            offset += 8U;
        }
        return node;
    }

    if (count > kInternalMaxKeys) {
        throw ChecksumError("internal node exceeds its fixed capacity");
    }
    const std::size_t expected =
        32U + 128U + static_cast<std::size_t>(count) * (8U + 128U);
    if (block.size() < expected) {
        throw ChecksumError("truncated internal node");
    }

    node.keys.resize(count);
    node.children.resize(static_cast<std::size_t>(count) + 1U);
    std::array<std::uint8_t, kBlockRefBytes> ref_bytes{};
    std::memcpy(ref_bytes.data(), block.data() + offset, kBlockRefBytes);
    node.children[0] = BlockRef::decode(ref_bytes);
    offset += kBlockRefBytes;

    for (std::uint32_t index = 0; index < count; ++index) {
        node.keys[index] = BlockRef::read_le_u64(block.data() + offset);
        offset += 8U;
        std::memcpy(ref_bytes.data(), block.data() + offset, kBlockRefBytes);
        node.children[static_cast<std::size_t>(index) + 1U] = BlockRef::decode(ref_bytes);
        offset += kBlockRefBytes;
    }
    return node;
}

std::vector<std::uint8_t> encode_node(const Node& node) {
    std::size_t payload_size = 0;
    if (node.kind == NodeKind::Leaf) {
        if (node.keys.size() != node.values.size()) {
            throw Hammer2Error("leaf key/value counts differ");
        }
        if (node.keys.size() > kLeafMaxEntries) {
            throw Hammer2Error("leaf node exceeds its fixed capacity");
        }
        payload_size = 32U + node.keys.size() * 16U;
    } else {
        if (node.keys.size() > kInternalMaxKeys) {
            throw Hammer2Error("internal node exceeds its fixed capacity");
        }
        if (node.children.size() != node.keys.size() + 1U) {
            throw Hammer2Error("internal node child count does not match separator count");
        }
        payload_size = 32U + kBlockRefBytes + node.keys.size() * (8U + kBlockRefBytes);
    }

    std::vector<std::uint8_t> bytes(payload_size, 0);
    append_magic(bytes.data());
    BlockRef::write_le_u16(bytes.data() + 4, 1U);
    BlockRef::write_le_u16(bytes.data() + 6, static_cast<std::uint16_t>(node.kind));
    BlockRef::write_le_u32(bytes.data() + 8, static_cast<std::uint32_t>(
        node.kind == NodeKind::Leaf ? node.keys.size() : node.keys.size()));
    BlockRef::write_le_u32(bytes.data() + 12, 0U);
    BlockRef::write_le_u64(bytes.data() + 16, node.tid);
    BlockRef::write_le_u64(bytes.data() + 24, 0U);

    std::size_t offset = 32U;
    if (node.kind == NodeKind::Leaf) {
        for (std::size_t index = 0; index < node.keys.size(); ++index) {
            BlockRef::write_le_u64(bytes.data() + offset, node.keys[index]);
            offset += 8U;
            BlockRef::write_le_u64(bytes.data() + offset, node.values[index]);
            offset += 8U;
        }
        return bytes;
    }

    const auto first_child = node.children[0].encode();
    std::memcpy(bytes.data() + offset, first_child.data(), kBlockRefBytes);
    offset += kBlockRefBytes;

    for (std::size_t index = 0; index < node.keys.size(); ++index) {
        BlockRef::write_le_u64(bytes.data() + offset, node.keys[index]);
        offset += 8U;
        const auto child = node.children[index + 1U].encode();
        std::memcpy(bytes.data() + offset, child.data(), kBlockRefBytes);
        offset += kBlockRefBytes;
    }
    return bytes;
}

Node load_verified_node(const BlockStore& store, const BlockRef& ref) {
    const std::vector<std::uint8_t> block = store.read_block(ref);
    const Sha256Digest digest = sha256(block);
    if (!constant_time_equal(digest, ref.hash)) {
        throw ChecksumError("HAMMER2 Merkle block hash verification failed");
    }

    Node node = decode_node(block);
    const BlockType expected_type =
        node.kind == NodeKind::Leaf ? BlockType::LeafNode : BlockType::TreeNode;
    if (ref.type != expected_type || ref.radix != kTreeNodeRadix) {
        throw ChecksumError("BlockRef type or radix does not match Merkle node");
    }
    return node;
}

MerkleTree::MerkleTree(BlockStore& store, Freemap& freemap, std::uint64_t initial_tid)
    : store_(store), freemap_(freemap), tid_(initial_tid) {}

BlockRef MerkleTree::build(std::vector<KeyValue> entries) {
    std::sort(entries.begin(), entries.end(),
              [](const KeyValue& left, const KeyValue& right) { return left.first < right.first; });
    entries.erase(std::unique(entries.begin(), entries.end(),
                              [](const KeyValue& left, const KeyValue& right) {
                                  return left.first == right.first;
                              }),
                  entries.end());
    root_ = build_range(entries, 0, entries.size());
    return root_;
}

PutResult MerkleTree::put(Key key, Value value) {
    ++tid_;
    std::vector<BlockRef> replaced;
    RecursiveUpdate result = update_recursive(root_, key, value, tid_, replaced);

    PutResult output;
    output.tid = tid_;
    output.replaced = std::move(replaced);

    if (!result.split) {
        output.root = result.primary;
    } else {
        Node new_root;
        new_root.kind = NodeKind::Internal;
        new_root.tid = tid_;
        new_root.keys.push_back(result.separator);
        new_root.children.push_back(result.primary);
        new_root.children.push_back(result.secondary);
        output.root = write_node(new_root, tid_);
    }

    root_ = output.root;
    return output;
}

std::optional<Value> MerkleTree::get(Key key) const {
    BlockRef ref = root_;
    while (true) {
        const Node node = load_node(ref);
        if (node.kind == NodeKind::Leaf) {
            const auto it = std::lower_bound(node.keys.begin(), node.keys.end(), key);
            if (it != node.keys.end() && *it == key) {
                const std::size_t index = static_cast<std::size_t>(it - node.keys.begin());
                return node.values[index];
            }
            return std::nullopt;
        }

        const auto child_it = std::upper_bound(node.keys.begin(), node.keys.end(), key);
        const std::size_t child_index = static_cast<std::size_t>(child_it - node.keys.begin());
        ref = node.children[child_index];
    }
}

std::size_t MerkleTree::depth_for_key(Key key) const {
    std::size_t depth = 1;
    BlockRef ref = root_;
    while (true) {
        const Node node = load_node(ref);
        if (node.kind == NodeKind::Leaf) {
            return depth;
        }
        const auto child_it = std::upper_bound(node.keys.begin(), node.keys.end(), key);
        const std::size_t child_index = static_cast<std::size_t>(child_it - node.keys.begin());
        ref = node.children[child_index];
        ++depth;
    }
}

std::vector<std::uint64_t> MerkleTree::collect_referenced_offsets(const BlockRef& root) const {
    std::vector<std::uint64_t> offsets;
    std::vector<BlockRef> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const BlockRef ref = stack.back();
        stack.pop_back();
        const Node node = load_node(ref);
        offsets.push_back(ref.offset);
        if (node.kind == NodeKind::Internal) {
            for (const BlockRef& child : node.children) {
                stack.push_back(child);
            }
        }
    }
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    return offsets;
}

std::vector<KeyValue> MerkleTree::collect_leaf_entries(const BlockRef& root) const {
    std::vector<KeyValue> entries;
    std::vector<BlockRef> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const BlockRef ref = stack.back();
        stack.pop_back();
        const Node node = load_node(ref);
        if (node.kind == NodeKind::Leaf) {
            for (std::size_t index = 0; index < node.keys.size(); ++index) {
                entries.emplace_back(node.keys[index], node.values[index]);
            }
        } else {
            for (const BlockRef& child : node.children) {
                stack.push_back(child);
            }
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const KeyValue& left, const KeyValue& right) { return left.first < right.first; });
    return entries;
}

Node MerkleTree::load_node(const BlockRef& ref) const {
    return load_verified_node(store_, ref);
}

BlockRef MerkleTree::write_node(Node& node, std::uint64_t tid) {
    node.tid = tid;
    const std::vector<std::uint8_t> payload = encode_node(node);
    const std::uint32_t block_bytes = block_size_from_radix(kTreeNodeRadix);
    if (payload.size() > block_bytes) {
        throw Hammer2Error("serialized Merkle node does not fit its 16 KiB block");
    }

    const Allocation allocation = freemap_.allocate(kTreeNodeRadix, tid);
    std::vector<std::uint8_t> block(block_bytes, 0);
    std::copy(payload.begin(), payload.end(), block.begin());
    const Sha256Digest digest = sha256(block);
    const BlockType type =
        node.kind == NodeKind::Leaf ? BlockType::LeafNode : BlockType::TreeNode;
    BlockRef ref = BlockRef::make(allocation.offset, kTreeNodeRadix, type, tid, digest);
    store_.write_block_at(ref, block);
    node.ref = ref;
    return ref;
}

BlockRef MerkleTree::build_range(const std::vector<KeyValue>& entries,
                                 std::size_t begin,
                                 std::size_t end) {
    const std::size_t count = end - begin;
    if (count <= kLeafMaxEntries) {
        Node leaf;
        leaf.kind = NodeKind::Leaf;
        leaf.keys.reserve(count);
        leaf.values.reserve(count);
        for (std::size_t index = begin; index < end; ++index) {
            leaf.keys.push_back(entries[index].first);
            leaf.values.push_back(entries[index].second);
        }
        return write_node(leaf, tid_);
    }

    const std::uint32_t desired_children = static_cast<std::uint32_t>(
        (count + kLeafMaxEntries - 1U) / kLeafMaxEntries);
    const std::uint32_t child_count =
        std::min<std::uint32_t>(kInternalMaxKeys + 1U, desired_children);

    std::vector<std::size_t> boundaries(static_cast<std::size_t>(child_count) + 1U);
    for (std::uint32_t child = 0; child <= child_count; ++child) {
        boundaries[child] = begin + (count * static_cast<std::size_t>(child)) /
                                       static_cast<std::size_t>(child_count);
    }
    boundaries[child_count] = end;

    Node internal;
    internal.kind = NodeKind::Internal;
    internal.children.reserve(child_count);
    internal.keys.reserve(child_count - 1U);
    for (std::uint32_t child = 0; child < child_count; ++child) {
        const BlockRef child_ref =
            build_range(entries, boundaries[child], boundaries[child + 1U]);
        internal.children.push_back(child_ref);
        if (child > 0) {
            internal.keys.push_back(entries[boundaries[child]].first);
        }
    }
    return write_node(internal, tid_);
}

MerkleTree::RecursiveUpdate MerkleTree::update_recursive(
    const BlockRef& ref,
    Key key,
    Value value,
    std::uint64_t tid,
    std::vector<BlockRef>& replaced) {
    Node node = load_node(ref);
    replaced.push_back(ref);

    if (node.kind == NodeKind::Leaf) {
        const auto it = std::lower_bound(node.keys.begin(), node.keys.end(), key);
        const std::size_t position = static_cast<std::size_t>(it - node.keys.begin());
        if (position < node.keys.size() && node.keys[position] == key) {
            node.values[position] = value;
        } else {
            if (node.keys.size() < kLeafMaxEntries) {
                node.keys.insert(it, key);
                node.values.insert(node.values.begin() + static_cast<std::ptrdiff_t>(position),
                                   value);
            } else {
                node.keys.insert(node.keys.begin() + static_cast<std::ptrdiff_t>(position), key);
                node.values.insert(node.values.begin() + static_cast<std::ptrdiff_t>(position),
                                   value);
                return split_leaf(std::move(node), tid);
            }
        }

        const BlockRef new_ref = write_node(node, tid);
        return RecursiveUpdate{new_ref, false, 0, BlockRef{}};
    }

    const auto child_it = std::upper_bound(node.keys.begin(), node.keys.end(), key);
    const std::size_t child_index = static_cast<std::size_t>(child_it - node.keys.begin());
    RecursiveUpdate child_update =
        update_recursive(node.children[child_index], key, value, tid, replaced);
    node.children[child_index] = child_update.primary;

    if (!child_update.split) {
        const BlockRef new_ref = write_node(node, tid);
        return RecursiveUpdate{new_ref, false, 0, BlockRef{}};
    }

    node.keys.insert(node.keys.begin() + static_cast<std::ptrdiff_t>(child_index),
                     child_update.separator);
    node.children.insert(node.children.begin() + static_cast<std::ptrdiff_t>(child_index + 1U),
                         child_update.secondary);

    if (node.keys.size() <= kInternalMaxKeys) {
        const BlockRef new_ref = write_node(node, tid);
        return RecursiveUpdate{new_ref, false, 0, BlockRef{}};
    }
    return split_internal(std::move(node), tid);
}

MerkleTree::RecursiveUpdate MerkleTree::split_leaf(Node leaf, std::uint64_t tid) {
    if (leaf.keys.size() != kLeafMaxEntries + 1U) {
        throw Hammer2Error("leaf split expected exactly one inserted entry beyond capacity");
    }

    const std::size_t middle = leaf.keys.size() / 2U;
    Node left;
    left.kind = NodeKind::Leaf;
    left.tid = tid;
    left.keys.assign(leaf.keys.begin(), leaf.keys.begin() + static_cast<std::ptrdiff_t>(middle));
    left.values.assign(leaf.values.begin(),
                       leaf.values.begin() + static_cast<std::ptrdiff_t>(middle));

    Node right;
    right.kind = NodeKind::Leaf;
    right.tid = tid;
    right.keys.assign(leaf.keys.begin() + static_cast<std::ptrdiff_t>(middle), leaf.keys.end());
    right.values.assign(leaf.values.begin() + static_cast<std::ptrdiff_t>(middle),
                         leaf.values.end());

    const BlockRef left_ref = write_node(left, tid);
    const BlockRef right_ref = write_node(right, tid);
    return RecursiveUpdate{left_ref, true, right.keys.front(), right_ref};
}

MerkleTree::RecursiveUpdate MerkleTree::split_internal(Node internal, std::uint64_t tid) {
    if (internal.keys.size() != kInternalMaxKeys + 1U) {
        throw Hammer2Error("internal split expected one inserted separator beyond capacity");
    }

    const std::size_t middle = internal.keys.size() / 2U;
    Node left;
    left.kind = NodeKind::Internal;
    left.tid = tid;
    left.keys.assign(internal.keys.begin(),
                     internal.keys.begin() + static_cast<std::ptrdiff_t>(middle));
    left.children.assign(
        internal.children.begin(),
        internal.children.begin() + static_cast<std::ptrdiff_t>(middle + 1U));

    Node right;
    right.kind = NodeKind::Internal;
    right.tid = tid;
    right.keys.assign(internal.keys.begin() + static_cast<std::ptrdiff_t>(middle + 1U),
                      internal.keys.end());
    right.children.assign(
        internal.children.begin() + static_cast<std::ptrdiff_t>(middle + 1U),
        internal.children.end());

    const BlockRef left_ref = write_node(left, tid);
    const BlockRef right_ref = write_node(right, tid);
    return RecursiveUpdate{left_ref, true, internal.keys[middle], right_ref};
}

} // namespace hammer2
