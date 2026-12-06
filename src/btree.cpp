#include "bcfs/btree.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace bcfs {

namespace {

constexpr std::size_t kLeafMaxKeys = 12;
constexpr std::size_t kInternalMaxChildren = 12;

[[nodiscard]] bool same_scope(const BKey& a, const BKey& b) noexcept {
    return a.key.inode == b.key.inode && a.key.snapshot == b.key.snapshot;
}

[[nodiscard]] bool mergeable(const BKey& a, const BKey& b) noexcept {
    if (!same_scope(a, b) || a.flags != b.flags) return false;
    if (a.is_whiteout()) return true;  // adjacent holes always coalesce
    return a.key.offset_end == b.offset_start &&
           a.phys_addr + a.phys_len == b.phys_addr;
}

}  // namespace

struct BTree::Node {
    uint64_t id = 0;
    bool is_leaf = true;
    uint64_t next_leaf = 0;
    uint64_t last_journal_seq = 0;
    bool dirty = false;
    std::vector<BKey> entries;
    std::vector<ChildRef> children;

    explicit Node(uint64_t nid) : id(nid) {}

    [[nodiscard]] NodeImage to_image() const {
        NodeImage img;
        img.id = id;
        img.is_leaf = is_leaf;
        img.next_leaf = next_leaf;
        img.last_journal_seq = last_journal_seq;
        img.entries = entries;
        img.children = children;
        return img;
    }

    static std::unique_ptr<Node> from_image(const NodeImage& img) {
        auto node = std::make_unique<Node>(img.id);
        node->is_leaf = img.is_leaf;
        node->next_leaf = img.next_leaf;
        node->last_journal_seq = img.last_journal_seq;
        node->entries = img.entries;
        node->children = img.children;
        node->dirty = false;
        return node;
    }
};

BTree::BTree(INodeStore* store) : store_(store) {
    Node* leaf = fresh_leaf();
    root_id_ = leaf->id;
    parent_[root_id_] = 0;
}

BTree::BTree(INodeStore* store, uint64_t root_id)
    : store_(store), root_id_(root_id) {
    if (root_id == 0) {
        throw std::invalid_argument("BTree recovery requires a root id");
    }
    parent_[root_id_] = 0;
    // Learn the highest allocated node id so splits during replay never
    // collide with an existing persistent node.
    next_id_ = store_->highest_id() + 1;
    rebuild_parent_map();
}

BTree::~BTree() = default;

void BTree::rebuild_parent_map() {
    // Walk every reachable node from the persistent root so split/coalesce
    // operations during replay see correct ancestor links.
    std::vector<uint64_t> stack{root_id_};
    while (!stack.empty()) {
        uint64_t id = stack.back();
        stack.pop_back();
        Node* node = get_node(id);
        if (node->is_leaf) continue;
        for (const ChildRef& ref : node->children) {
            parent_[ref.id] = id;
            stack.push_back(ref.id);
        }
    }
}

BTree::Node* BTree::fresh_leaf() {
    auto node = std::make_unique<Node>(next_id_++);
    Node* raw = node.get();
    nodes_.emplace(raw->id, std::move(node));
    return raw;
}

BTree::Node* BTree::fresh_internal() {
    auto node = std::make_unique<Node>(next_id_++);
    node->is_leaf = false;
    Node* raw = node.get();
    nodes_.emplace(raw->id, std::move(node));
    return raw;
}

BTree::Node* BTree::get_node(uint64_t id) const {
    auto it = nodes_.find(id);
    if (it != nodes_.end()) return it->second.get();
    NodeImage img;
    if (!store_->load(id, img)) {
        // Lost image (a never-checkpointed node): fabricate an empty leaf
        // placeholder; journal replay below the watermark re-fills it.
        img.id = id;
        img.is_leaf = true;
        img.next_leaf = 0;
    }
    auto node = Node::from_image(img);
    Node* raw = node.get();
    nodes_.emplace(id, std::move(node));
    return raw;
}

BTree::Node* BTree::descend(const Key& key) {
    Node* node = get_node(root_id_);
    while (!node->is_leaf) {
        if (node->children.empty()) {
            Node* leaf = fresh_leaf();
            node->children.push_back(ChildRef{leaf->id, true, Key{}});
            node->dirty = true;
            parent_[leaf->id] = node->id;
        }
        std::size_t chosen = node->children.size() - 1;
        for (std::size_t i = 1; i < node->children.size(); ++i) {
            if (key < node->children[i].sep) {
                chosen = i - 1;
                break;
            }
        }
        ChildRef ref = node->children[chosen];
        Node* child = get_node(ref.id);
        if (child->is_leaf != ref.is_leaf) {
            child = fresh_leaf();
            node->children[chosen].id = child->id;
            node->children[chosen].is_leaf = true;
            node->dirty = true;
            parent_[child->id] = node->id;
        }
        parent_.emplace(child->id, node->id);
        node = child;
    }
    return node;
}

void BTree::bump_path(uint64_t leaf_id, uint64_t journal_seq) {
    uint64_t cur = leaf_id;
    while (cur != 0) {
        Node* node = get_node(cur);
        if (journal_seq > node->last_journal_seq) {
            node->last_journal_seq = journal_seq;
            node->dirty = true;
        }
        auto it = parent_.find(cur);
        cur = it == parent_.end() ? 0 : it->second;
    }
}

void BTree::split_leaf(Node* node) {
    Node* right = fresh_leaf();
    std::size_t mid = node->entries.size() / 2;
    right->entries.assign(node->entries.begin() +
                              static_cast<std::ptrdiff_t>(mid),
                          node->entries.end());
    node->entries.resize(mid);
    right->next_leaf = node->next_leaf;
    node->next_leaf = right->id;
    right->last_journal_seq = node->last_journal_seq;
    right->dirty = true;
    node->dirty = true;
    Key sep = right->entries.front().key;

    auto it = parent_.find(node->id);
    if (it == parent_.end() || it->second == 0) {
        Node* root = fresh_internal();
        root->children.push_back(ChildRef{node->id, true, Key{}});
        root->children.push_back(ChildRef{right->id, true, sep});
        root->last_journal_seq = node->last_journal_seq;
        root->dirty = true;
        parent_[node->id] = root->id;
        parent_[right->id] = root->id;
        root_id_ = root->id;
        parent_[root_id_] = 0;
        return;
    }
    Node* parent = get_node(it->second);
    parent_[right->id] = parent->id;
    auto pos = std::find_if(parent->children.begin(), parent->children.end(),
                            [&](const ChildRef& ref) {
                                return ref.id == node->id;
                            });
    parent->children.insert(pos + 1, ChildRef{right->id, true, sep});
    parent->dirty = true;
    if (parent->children.size() > kInternalMaxChildren) {
        split_internal(parent);
    }
}

void BTree::split_internal(Node* node) {
    Node* right = fresh_internal();
    right->is_leaf = false;
    std::size_t mid = node->children.size() / 2;
    Key up_sep = node->children[mid].sep;
    right->children.assign(node->children.begin() +
                               static_cast<std::ptrdiff_t>(mid),
                           node->children.end());
    node->children.resize(mid);
    right->last_journal_seq = node->last_journal_seq;
    right->dirty = true;
    node->dirty = true;
    for (const ChildRef& ref : right->children) {
        parent_[ref.id] = right->id;
    }

    auto it = parent_.find(node->id);
    if (it == parent_.end() || it->second == 0) {
        Node* root = fresh_internal();
        root->children.push_back(ChildRef{node->id, false, Key{}});
        root->children.push_back(ChildRef{right->id, false, up_sep});
        root->last_journal_seq = node->last_journal_seq;
        root->dirty = true;
        parent_[node->id] = root->id;
        parent_[right->id] = root->id;
        root_id_ = root->id;
        parent_[root_id_] = 0;
        return;
    }
    Node* parent = get_node(it->second);
    parent_[right->id] = parent->id;
    auto pos = std::find_if(parent->children.begin(), parent->children.end(),
                            [&](const ChildRef& ref) {
                                return ref.id == node->id;
                            });
    parent->children.insert(pos + 1, ChildRef{right->id, false, up_sep});
    parent->dirty = true;
    if (parent->children.size() > kInternalMaxChildren) {
        split_internal(parent);
    }
}

ApplyStats BTree::apply(uint64_t journal_seq, const MutationBatch& batch) {
    ApplyStats stats;
    if (journal_seq == 0 || batch.empty()) return stats;

    // Group mutations by target leaf so each leaf absorbs its whole
    // transaction atomically (avoids transient overfill from intra-batch
    // delete/upsert ordering).
    struct Pending {
        Node* leaf;
        const Mutation* mut;
    };
    std::vector<Pending> pending;
    pending.reserve(batch.size());
    for (const Mutation& mut : batch) {
        Node* leaf = descend(mut.bkey.key);
        // Node watermark guard: this node already absorbed everything up to
        // `journal_seq`, so the mutation is already durable.
        if (leaf->last_journal_seq >= journal_seq) {
            ++stats.mutations_skipped_watermark;
            continue;
        }
        pending.push_back(Pending{leaf, &mut});
    }

    // Apply per leaf in key order; splits only happen after the full set of
    // deletions and upserts for that leaf has been applied.
    std::vector<Node*> touched;
    for (Pending& p : pending) {
        const Mutation& mut = *p.mut;
        Node* leaf = p.leaf;
        if (mut.kind == Mutation::Kind::kUpsert) {
            BKey bkey = mut.bkey;
            bkey.journal_seq = journal_seq;
            auto it = std::lower_bound(
                leaf->entries.begin(), leaf->entries.end(), bkey.key,
                [](const BKey& existing, const Key& k) {
                    return existing.key < k;
                });
            if (it != leaf->entries.end() && it->key == bkey.key) {
                if (journal_seq < it->journal_seq) {
                    ++stats.mutations_skipped_newer;
                    continue;
                }
                *it = bkey;
            } else {
                leaf->entries.insert(it, bkey);
            }
            leaf->dirty = true;
            ++stats.mutations_applied;
        } else {
            auto it = std::lower_bound(
                leaf->entries.begin(), leaf->entries.end(), mut.bkey.key,
                [](const BKey& existing, const Key& k) {
                    return existing.key < k;
                });
            if (it != leaf->entries.end() && it->key == mut.bkey.key) {
                if (journal_seq < it->journal_seq) {
                    ++stats.mutations_skipped_newer;
                    continue;
                }
                leaf->entries.erase(it);
                leaf->dirty = true;
                ++stats.mutations_applied;
            }
        }
        if (std::find(touched.begin(), touched.end(), leaf) ==
            touched.end()) {
            touched.push_back(leaf);
        }
    }
    // Split only after every mutation of the transaction landed.
    for (Node* leaf : touched) {
        while (leaf->entries.size() > kLeafMaxKeys) {
            split_leaf(leaf);
        }
        bump_path(leaf->id, journal_seq);
    }
    return stats;
}

std::vector<BKey> BTree::scan_neighborhood(uint64_t inode, uint32_t snapshot,
                                           uint64_t lo,
                                           uint64_t hi) const {
    std::vector<BKey> out;
    // One lower_bound on the first key that can overlap ([lo] extents end at
    // lo + 1 or later), then a single forward scan over the leaf chain.
    Key probe{inode, lo == 0 ? 1 : lo, snapshot};
    Node* leaf = get_node(root_id_);
    while (!leaf->is_leaf) {
        std::size_t chosen = 0;
        for (std::size_t i = 1; i < leaf->children.size(); ++i) {
            if (!(probe < leaf->children[i].sep)) chosen = i;
        }
        leaf = get_node(leaf->children[chosen].id);
    }
    auto it = std::lower_bound(
        leaf->entries.begin(), leaf->entries.end(), probe,
        [](const BKey& existing, const Key& k) { return existing.key < k; });
    bool done = false;
    while (!done) {
        while (it == leaf->entries.end()) {
            if (leaf->next_leaf == 0) {
                done = true;
                break;
            }
            leaf = get_node(leaf->next_leaf);
            it = leaf->entries.begin();
        }
        if (done) break;
        const BKey& cur = *it;
        if (cur.key.inode != inode || cur.key.snapshot != snapshot) break;
        if (cur.offset_start >= hi) break;  // fully past the write interval
        out.push_back(cur);
        ++it;
    }
    return out;
}

MutationBatch BTree::build_interval_mutations(
    const std::vector<BKey>& overlaps, uint64_t inode, uint32_t snapshot,
    uint64_t lo, uint64_t hi, BKeyFlags flags, uint64_t phys_addr,
    uint64_t phys_len) {
    MutationBatch batch;
    // Build the truncation batch.  Each overlapping key falls into exactly one
    // of full-overwrite / left-trim / right-trim / middle-split / untouched.
    for (const BKey& old : overlaps) {
        bool keep_left = old.offset_start < lo;
        bool keep_right = old.key.offset_end > hi;
        if (!keep_left && !keep_right) {
            // Case 1: new extent fully covers the old key.
            batch.push_back(Mutation{Mutation::Kind::kDelete, old});
        } else if (keep_left && keep_right) {
            // Case 4: new extent punches through the middle -> two survivors.
            BKey left = old;
            left.key.offset_end = lo;
            BKey right = old;
            right.offset_start = hi;
            if (!old.is_whiteout()) {
                right.phys_addr =
                    old.phys_addr + (hi - old.offset_start);
                right.phys_len = old.key.offset_end - hi;
                left.phys_len = lo - old.offset_start;
            }
            batch.push_back(Mutation{Mutation::Kind::kDelete, old});
            batch.push_back(Mutation{Mutation::Kind::kUpsert, left});
            batch.push_back(Mutation{Mutation::Kind::kUpsert, right});
        } else if (keep_left) {
            // Case 2: trim the old key's right end.
            BKey left = old;
            left.key.offset_end = lo;
            if (!old.is_whiteout()) left.phys_len = lo - old.offset_start;
            batch.push_back(Mutation{Mutation::Kind::kDelete, old});
            batch.push_back(Mutation{Mutation::Kind::kUpsert, left});
        } else {
            // Case 3: trim the old key's left end.
            BKey right = old;
            right.offset_start = hi;
            if (!old.is_whiteout()) {
                uint64_t shift = hi - old.offset_start;
                right.phys_addr = old.phys_addr + shift;
                right.phys_len = old.key.offset_end - hi;
            }
            batch.push_back(Mutation{Mutation::Kind::kDelete, old});
            batch.push_back(Mutation{Mutation::Kind::kUpsert, right});
        }
    }

    // Case 5: the new record itself.  A whiteout bkey is the tombstone.
    BKey inserted;
    inserted.key = Key{inode, hi, snapshot};
    inserted.offset_start = lo;
    inserted.flags = flags;
    if (flags == BKeyFlags::kData) {
        inserted.phys_addr = phys_addr;
        inserted.phys_len = phys_len;
    }
    batch.push_back(Mutation{Mutation::Kind::kUpsert, inserted});
    return batch;
}

ApplyStats BTree::insert_extent(uint64_t journal_seq, uint64_t inode,
                                uint32_t snapshot, uint64_t lo, uint64_t hi,
                                uint64_t phys_addr, uint64_t phys_len) {
    if (journal_seq == 0 || hi <= lo) return ApplyStats{};
    MutationBatch batch = prepare_interval_write(
        inode, snapshot, lo, hi, BKeyFlags::kData, phys_addr, phys_len);
    return apply(journal_seq, batch);
}

MutationBatch BTree::append_merges(MutationBatch batch,
                                   const std::vector<BKey>& neighborhood) {
    if (neighborhood.size() < 2) return batch;
    // Fold the whole neighborhood into its final coalesced layout first;
    // emitting pairwise mutations would make later pairs reference keys
    // already superseded by an earlier merged upsert.
    std::vector<BKey> folded;
    for (const BKey& cur : neighborhood) {
        if (!folded.empty() && mergeable(folded.back(), cur)) {
            BKey merged = folded.back();
            merged.key.offset_end = cur.key.offset_end;
            if (!merged.is_whiteout()) {
                merged.phys_len = folded.back().phys_len + cur.phys_len;
            }
            folded.back() = merged;
        } else {
            folded.push_back(cur);
        }
    }
    if (folded.size() == neighborhood.size()) return batch;  // nothing merged

    // Every neighborhood key that disappeared in the folded layout is
    // deleted; every folded extent whose span changed is upserted.
    MutationBatch merge_batch;
    std::vector<bool> kept(neighborhood.size(), false);
    for (const BKey& f : folded) {
        for (std::size_t i = 0; i < neighborhood.size(); ++i) {
            if (neighborhood[i].key == f.key &&
                neighborhood[i].offset_start == f.offset_start) {
                kept[i] = true;
            }
        }
    }
    for (std::size_t i = 0; i < neighborhood.size(); ++i) {
        if (!kept[i]) {
            merge_batch.push_back(
                Mutation{Mutation::Kind::kDelete, neighborhood[i]});
        }
    }
    for (const BKey& f : folded) {
        bool existed =
            std::any_of(neighborhood.begin(), neighborhood.end(),
                        [&](const BKey& n) { return n == f; });
        if (!existed) {
            merge_batch.push_back(Mutation{Mutation::Kind::kUpsert, f});
        }
    }
    batch.insert(batch.end(), merge_batch.begin(), merge_batch.end());
    return batch;
}

std::vector<BKey> BTree::simulate_post_truncation(
    const std::vector<BKey>& overlaps, uint64_t inode, uint32_t snapshot,
    uint64_t lo, uint64_t hi, BKeyFlags flags, uint64_t phys_addr,
    uint64_t phys_len) {
    std::vector<BKey> post;
    for (const BKey& old : overlaps) {
        bool keep_left = old.offset_start < lo;
        bool keep_right = old.key.offset_end > hi;
        if (!keep_left && !keep_right) continue;  // fully overwritten
        if (keep_left) {
            BKey left = old;
            left.key.offset_end = lo;
            if (!old.is_whiteout()) left.phys_len = lo - old.offset_start;
            post.push_back(left);
        }
        if (keep_right) {
            BKey right = old;
            right.offset_start = hi;
            if (!old.is_whiteout()) {
                right.phys_addr =
                    old.phys_addr + (hi - old.offset_start);
                right.phys_len = old.key.offset_end - hi;
            }
            post.push_back(right);
        }
    }
    BKey inserted;
    inserted.key = Key{inode, hi, snapshot};
    inserted.offset_start = lo;
    inserted.flags = flags;
    if (flags == BKeyFlags::kData) {
        inserted.phys_addr = phys_addr;
        inserted.phys_len = phys_len;
    }
    post.push_back(inserted);
    std::sort(post.begin(), post.end(),
              [](const BKey& a, const BKey& b) { return a.key < b.key; });
    return post;
}

MutationBatch BTree::prepare_interval_write(uint64_t inode, uint32_t snapshot,
                                            uint64_t lo, uint64_t hi,
                                            BKeyFlags flags,
                                            uint64_t phys_addr,
                                            uint64_t phys_len) {
    // Widen the neighborhood by one extent on each side so contiguous
    // neighbors are visible to the coalescing pass.
    std::vector<BKey> all = enumerate(inode, snapshot);
    std::vector<BKey> overlaps;
    for (const BKey& b : all) {
        if (b.key.offset_end > lo && b.offset_start < hi) overlaps.push_back(b);
    }
    MutationBatch batch = build_interval_mutations(
        overlaps, inode, snapshot, lo, hi, flags, phys_addr, phys_len);
    std::vector<BKey> post = simulate_post_truncation(
        overlaps, inode, snapshot, lo, hi, flags, phys_addr, phys_len);

    // Add the untouched predecessor/successor extents (needed for merges).
    std::vector<BKey> neighborhood = post;
    for (const BKey& b : all) {
        bool inside = b.key.offset_end > lo && b.offset_start < hi;
        bool touches = b.key.offset_end == lo || b.offset_start == hi;
        if (!inside && touches) neighborhood.push_back(b);
    }
    std::sort(neighborhood.begin(), neighborhood.end(),
              [](const BKey& a, const BKey& b) { return a.key < b.key; });
    return append_merges(std::move(batch), neighborhood);
}

ApplyStats BTree::punch_whiteout(uint64_t journal_seq, uint64_t inode,
                                 uint32_t snapshot, uint64_t lo,
                                 uint64_t hi) {
    if (journal_seq == 0 || hi <= lo) return ApplyStats{};
    MutationBatch batch = prepare_interval_write(
        inode, snapshot, lo, hi, BKeyFlags::kWhiteout, 0, 0);
    return apply(journal_seq, batch);
}

std::vector<BKey> BTree::enumerate(uint64_t inode, uint32_t snapshot) const {
    Node* leaf = get_node(root_id_);
    while (!leaf->is_leaf) {
        leaf = get_node(leaf->children.front().id);
    }
    std::vector<BKey> out;
    const Node* cur = leaf;
    while (cur != nullptr) {
        for (const BKey& bkey : cur->entries) {
            if (bkey.key.inode == inode && bkey.key.snapshot == snapshot) {
                out.push_back(bkey);
            }
        }
        cur = cur->next_leaf == 0 ? nullptr : get_node(cur->next_leaf);
    }
    return out;
}

std::vector<BKey> BTree::enumerate_all() const {
    Node* leaf = get_node(root_id_);
    while (!leaf->is_leaf) {
        leaf = get_node(leaf->children.front().id);
    }
    std::vector<BKey> out;
    const Node* cur = leaf;
    while (cur != nullptr) {
        out.insert(out.end(), cur->entries.begin(), cur->entries.end());
        cur = cur->next_leaf == 0 ? nullptr : get_node(cur->next_leaf);
    }
    return out;
}

uint64_t BTree::node_watermark(uint64_t id) const {
    return get_node(id)->last_journal_seq;
}

void BTree::flush(uint64_t durable_journal_seq) {
    for (auto& [id, node] : nodes_) {
        (void)id;
        if (durable_journal_seq > node->last_journal_seq) {
            node->last_journal_seq = durable_journal_seq;
        }
        store_->store(node->to_image());
        node->dirty = false;
    }
    store_->set_root(root_id_);
}

}  // namespace bcfs
