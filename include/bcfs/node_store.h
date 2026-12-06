// In-memory implementation of the persistent node image store.  Each image is
// encoded as a self-describing, CRC-protected blob, mirroring how a real
// on-disk btree node write works.  `simulate_lose_dirty` lets tests model a
// crash where only a subset of dirty nodes ever reached stable storage.
#ifndef BCFS_NODE_STORE_H
#define BCFS_NODE_STORE_H

#include <cstdint>
#include <string>
#include <unordered_map>

#include "bcfs/btree.h"

namespace bcfs {

struct StoredImage {
    std::string bytes;
    uint64_t last_journal_seq = 0;
};

[[nodiscard]] std::string encode_node_image(const NodeImage& image);
[[nodiscard]] bool decode_node_image(const std::string& bytes,
                                     NodeImage& out) noexcept;

class NodeStore : public INodeStore {
public:
    [[nodiscard]] bool load(uint64_t id, NodeImage& out) const override;
    void store(const NodeImage& image) override;
    [[nodiscard]] uint64_t root_id() const override { return root_id_; }
    void set_root(uint64_t id) override { root_id_ = id; }
    [[nodiscard]] uint64_t highest_id() const override { return highest_id_; }

    // Test helper: drop every stored image newer than `seq`, modeling a crash
    // before those node writes were flushed.  Returns the number removed.
    std::size_t simulate_crash(uint64_t seq);

    // Test helper: drop a deterministic pseudo-random subset of node images
    // (including possibly the root), modeling partial node flush ordering.
    std::size_t drop_random_images(uint64_t seed, unsigned keep_percent);

    // Test helper: corrupt one byte inside one image to exercise the CRC.
    void corrupt_image(uint64_t id);

    [[nodiscard]] std::size_t image_count() const { return images_.size(); }

private:
    uint64_t root_id_ = 0;
    uint64_t highest_id_ = 0;
    std::unordered_map<uint64_t, StoredImage> images_;
};

}  // namespace bcfs

#endif  // BCFS_NODE_STORE_H
