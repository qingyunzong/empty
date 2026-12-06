#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "hammer2/blockref.hpp"
#include "hammer2/diff.hpp"
#include "hammer2/freemap.hpp"
#include "hammer2/sha256.hpp"
#include "hammer2/superblock.hpp"
#include "hammer2/tree.hpp"
#include "hammer2/volume.hpp"

namespace {

int g_check_count = 0;
int g_failure_count = 0;

void check_condition(bool condition, const char* expression, const char* file, int line) {
    ++g_check_count;
    if (!condition) {
        ++g_failure_count;
        std::cerr << "CHECK FAILED " << file << ':' << line << " : " << expression << '\n';
    }
}

#define CHECK(condition) \
    ::check_condition(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

#define CHECK_EQ(left, right) CHECK((left) == (right))

#define CHECK_THROWS(expression)                                                                 \
    do {                                                                                         \
        bool threw = false;                                                                      \
        try {                                                                                    \
            (void)(expression);                                                                 \
        } catch (const std::exception&) {                                                        \
            threw = true;                                                                        \
        }                                                                                        \
        CHECK(threw);                                                                            \
    } while (false)

std::vector<hammer2::KeyValue> make_entries(std::size_t count) {
    std::vector<hammer2::KeyValue> entries;
    entries.reserve(count);
    for (std::uint64_t index = 0; index < static_cast<std::uint64_t>(count); ++index) {
        entries.emplace_back(index, index + 1U);
    }
    return entries;
}

void test_sha256_and_blockref_layout() {
    const hammer2::Sha256Digest empty_digest = hammer2::sha256(std::vector<std::uint8_t>{});
    CHECK(hammer2::to_hex(empty_digest) ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    const std::string abc = "abc";
    const hammer2::Sha256Digest abc_digest = hammer2::sha256(
        reinterpret_cast<const std::uint8_t*>(abc.data()), abc.size());
    CHECK(hammer2::to_hex(abc_digest) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    const hammer2::Sha256Digest digest = hammer2::sha256(std::vector<std::uint8_t>{1, 2, 3});
    hammer2::BlockRef ref = hammer2::BlockRef::make(
        0x123456789abcdef0ULL, 12, hammer2::BlockType::LeafNode, 42, digest);
    const std::array<std::uint8_t, hammer2::kBlockRefBytes> encoded = ref.encode();
    CHECK_EQ(encoded.size(), static_cast<std::size_t>(128));
    const hammer2::BlockRef decoded = hammer2::BlockRef::decode(encoded);
    CHECK(decoded == ref);
    CHECK(decoded.same_merkle_identity(ref));

    static_assert(sizeof(hammer2::BlockRef) == 128, "BlockRef must be exactly 128 bytes");
    CHECK_EQ(hammer2::block_size_from_radix(10), 1024U);
    CHECK_EQ(hammer2::block_size_from_radix(11), 2048U);
    CHECK_EQ(hammer2::block_size_from_radix(12), 4096U);
    CHECK_EQ(hammer2::block_size_from_radix(13), 8192U);
    CHECK_EQ(hammer2::block_size_from_radix(14), 16384U);
    CHECK_EQ(hammer2::block_size_from_radix(15), 32768U);
    CHECK_EQ(hammer2::block_size_from_radix(16), 65536U);
    CHECK_EQ(hammer2::granule_count_for_radix(10), 1U);
    CHECK_EQ(hammer2::granule_count_for_radix(14), 1U);
    CHECK_EQ(hammer2::granule_count_for_radix(15), 2U);
    CHECK_EQ(hammer2::granule_count_for_radix(16), 4U);
}

void test_freemap_hierarchical_allocation() {
    hammer2::MemoryBlockDevice device(16ULL * 1024ULL * 1024ULL);
    hammer2::Freemap freemap(device.capacity());

    CHECK_EQ(freemap.zone_count(), 3U);
    const hammer2::ZoneSummary first_zone = freemap.zone_summary(0);
    CHECK_EQ(first_zone.base_offset, hammer2::kStorageDataBase);
    CHECK_EQ(first_zone.granule_count, 256U);
    CHECK_EQ(first_zone.unalloc_granules, 256U);
    CHECK_EQ(first_zone.available_bytes, 4ULL * 1024ULL * 1024ULL);
    CHECK_EQ(first_zone.class_hint_radix, 16U);

    const hammer2::Allocation small = freemap.allocate(10, 1);
    CHECK_EQ(small.offset, hammer2::kStorageDataBase);
    CHECK_EQ(small.block_bytes, 1024U);
    CHECK_EQ(small.granules, 1U);
    CHECK_EQ(freemap.state_at_offset(small.offset), hammer2::GranuleState::Allocated);

    const hammer2::Allocation large_64k = freemap.allocate(16, 2);
    CHECK_EQ(large_64k.offset,
             hammer2::kStorageDataBase + 4ULL * hammer2::kGranuleSize);
    CHECK_EQ(large_64k.granules, 4U);
    CHECK_EQ(freemap.state_at_offset(large_64k.offset + 3ULL * hammer2::kGranuleSize),
             hammer2::GranuleState::Allocated);

    const hammer2::Allocation medium_32k = freemap.allocate(15, 3);
    CHECK_EQ(medium_32k.offset,
             hammer2::kStorageDataBase + 2ULL * hammer2::kGranuleSize);
    CHECK_EQ(medium_32k.granules, 2U);

    const hammer2::Allocation reserved = freemap.reserve(14, 4);
    CHECK_EQ(freemap.state_at_offset(reserved.offset), hammer2::GranuleState::Reserved);
    freemap.commit_reservation(reserved.offset);
    CHECK_EQ(freemap.state_at_offset(reserved.offset), hammer2::GranuleState::Allocated);

    CHECK_THROWS(freemap.allocate(9));
    CHECK_THROWS(freemap.allocate(17));
}

void test_delayed_free_rotation_and_batch_reclaim() {
    hammer2::MemoryBlockDevice device(8ULL * 1024ULL * 1024ULL);
    hammer2::Hammer2Volume volume(device);

    const hammer2::BlockRef root_zero = volume.format(make_entries(32));
    hammer2::Freemap& freemap = volume.freemap();
    CHECK_EQ(freemap.state_at_offset(root_zero.offset), hammer2::GranuleState::Allocated);

    const hammer2::PutResult first_update = volume.update(0, 12345ULL);
    CHECK_EQ(first_update.replaced.size(), 1U);
    const hammer2::SuperBlock first_checkpoint = volume.checkpoint();
    CHECK_EQ(first_checkpoint.sequence, 2U);
    CHECK_EQ(freemap.state_at_offset(root_zero.offset),
             hammer2::GranuleState::FreePending);
    CHECK_EQ(volume.last_reclaim().reclaimed_extents, 0ULL);
    CHECK_EQ(freemap.pending_extents().size(), 1U);

    hammer2::MerkleTree old_reader(volume.store(), freemap, 1);
    old_reader.set_root(root_zero);
    const std::optional<hammer2::Value> old_value = old_reader.get(0);
    CHECK(old_value.has_value());
    if (old_value.has_value()) {
        CHECK_EQ(*old_value, 1ULL);
    }

    const hammer2::Allocation guard = freemap.allocate(hammer2::kTreeNodeRadix, 900);
    CHECK(guard.offset != root_zero.offset);

    for (std::uint64_t key = 1; key <= 2; ++key) {
        volume.update(key, 1000ULL + key);
        volume.checkpoint();
        CHECK_EQ(freemap.state_at_offset(root_zero.offset),
                 hammer2::GranuleState::FreePending);
    }

    volume.update(3, 1003ULL);
    const hammer2::SuperBlock rotation_checkpoint = volume.checkpoint();
    CHECK_EQ(rotation_checkpoint.sequence, 5U);
    CHECK_EQ(rotation_checkpoint.slot, 0U);
    CHECK_EQ(freemap.state_at_offset(root_zero.offset), hammer2::GranuleState::Unalloc);

    bool root_zero_reclaimed = false;
    for (const hammer2::PendingExtent& extent : volume.last_reclaim().reclaimed) {
        if (extent.offset == root_zero.offset) {
            root_zero_reclaimed = true;
        }
    }
    CHECK(root_zero_reclaimed);
    CHECK_EQ(volume.last_reclaim().reclaimed_extents, 1ULL);

    const hammer2::Allocation reused = freemap.allocate(hammer2::kTreeNodeRadix, 9999);
    CHECK_EQ(reused.offset, root_zero.offset);

    const std::array<hammer2::SlotStatus, hammer2::kSuperBlockSlotCount> slots =
        volume.superblocks().scan();
    CHECK(slots[0].valid);
    CHECK_EQ(slots[0].block.sequence, 5U);
    CHECK(slots[0].block.root == volume.tree().root());
    CHECK_EQ(slots[1].block.sequence, 2U);
    CHECK_EQ(slots[2].block.sequence, 3U);
    CHECK_EQ(slots[3].block.sequence, 4U);
    CHECK_EQ(volume.superblocks().load_best().sequence, 5U);

    CHECK_EQ(*volume.tree().get(0), 12345ULL);
    CHECK_EQ(*volume.tree().get(1), 1001ULL);
    CHECK_EQ(*volume.tree().get(2), 1002ULL);
    CHECK_EQ(*volume.tree().get(3), 1003ULL);
}

void test_crash_rollback_does_not_overwrite_pending_block() {
    hammer2::MemoryBlockDevice device(8ULL * 1024ULL * 1024ULL);
    hammer2::Hammer2Volume volume(device);
    const hammer2::BlockRef old_root = volume.format(make_entries(16));

    volume.update(0, 777ULL);
    volume.checkpoint();
    hammer2::Freemap& freemap = volume.freemap();
    CHECK_EQ(freemap.state_at_offset(old_root.offset),
             hammer2::GranuleState::FreePending);

    for (std::uint32_t index = 0; index < 24; ++index) {
        const hammer2::Allocation filler =
            freemap.allocate(hammer2::kTreeNodeRadix, 1000U + index);
        CHECK(filler.offset != old_root.offset);
        CHECK_EQ(freemap.state_at_offset(filler.offset),
                 hammer2::GranuleState::Allocated);
    }

    device.corrupt(1ULL * hammer2::kSuperBlockSlotStride +
                       hammer2::kSuperBlockChecksumOffset,
                   hammer2::kSuperBlockChecksumSize, 0x5a);

    hammer2::SuperBlockRing recovered_ring(device);
    const hammer2::SuperBlock rolled_back = recovered_ring.load_best();
    CHECK_EQ(rolled_back.sequence, 1U);
    CHECK(rolled_back.root == old_root);

    hammer2::MerkleTree recovered_tree(volume.store(), freemap, 1);
    recovered_tree.set_root(rolled_back.root);
    const std::optional<hammer2::Value> value = recovered_tree.get(0);
    CHECK(value.has_value());
    if (value.has_value()) {
        CHECK_EQ(*value, 1ULL);
    }
    CHECK_EQ(freemap.state_at_offset(old_root.offset),
             hammer2::GranuleState::FreePending);

    const hammer2::Allocation after_rollback_allocation =
        freemap.allocate(hammer2::kTreeNodeRadix, 2000);
    CHECK(after_rollback_allocation.offset != old_root.offset);
}

struct FourSlotFixture {
    hammer2::MemoryBlockDevice device;
    hammer2::Hammer2Volume volume;
    std::vector<hammer2::BlockRef> roots;

    FourSlotFixture() : device(8ULL * 1024ULL * 1024ULL), volume(device) {
        roots.push_back(volume.format(make_entries(16)));
        for (std::uint64_t key = 1; key <= 3; ++key) {
            volume.update(key, 1000ULL + key);
            volume.checkpoint();
            roots.push_back(volume.tree().root());
        }
    }
};

void test_four_slot_superblock_corruption_fallback() {
    for (std::uint32_t corrupted_slot = 0; corrupted_slot < hammer2::kSuperBlockSlotCount;
         ++corrupted_slot) {
        FourSlotFixture fixture;
        const std::uint64_t corruption_offset =
            static_cast<std::uint64_t>(corrupted_slot) * hammer2::kSuperBlockSlotStride +
            (corrupted_slot == 3U ? 32U : hammer2::kSuperBlockChecksumOffset);
        const std::size_t corruption_length =
            corrupted_slot == 3U ? 128U : hammer2::kSuperBlockChecksumSize;
        fixture.device.corrupt(corruption_offset, corruption_length, 0xa5);

        hammer2::SuperBlockRing recovered_ring(fixture.device);
        const hammer2::SuperBlock best = recovered_ring.load_best();
        const std::uint32_t expected_slot = corrupted_slot == 3U ? 2U : 3U;
        const std::uint64_t expected_sequence = corrupted_slot == 3U ? 3U : 4U;
        CHECK_EQ(best.slot, expected_slot);
        CHECK_EQ(best.sequence, expected_sequence);
        CHECK(best.root == fixture.roots[expected_slot]);
        CHECK_EQ(recovered_ring.scan()[corrupted_slot].valid, false);
    }

    FourSlotFixture multi_corrupt;
    multi_corrupt.device.corrupt(0ULL * hammer2::kSuperBlockSlotStride +
                                     hammer2::kSuperBlockChecksumOffset,
                                 hammer2::kSuperBlockChecksumSize, 0x01);
    multi_corrupt.device.corrupt(1ULL * hammer2::kSuperBlockSlotStride + 32U, 128U, 0x02);
    multi_corrupt.device.corrupt(3ULL * hammer2::kSuperBlockSlotStride +
                                     hammer2::kSuperBlockChecksumOffset,
                                 hammer2::kSuperBlockChecksumSize, 0x03);

    hammer2::SuperBlockRing partial_ring(multi_corrupt.device);
    const hammer2::SuperBlock surviving = partial_ring.load_best();
    CHECK_EQ(surviving.slot, 2U);
    CHECK_EQ(surviving.sequence, 3U);
    CHECK(surviving.root == multi_corrupt.roots[2]);

    multi_corrupt.device.corrupt(2ULL * hammer2::kSuperBlockSlotStride +
                                     hammer2::kSuperBlockChecksumOffset,
                                 hammer2::kSuperBlockChecksumSize, 0xff);
    CHECK_THROWS(hammer2::SuperBlockRing(multi_corrupt.device).load_best());
}

void test_large_tree_incremental_diff_access_count() {
    constexpr std::size_t kLargeKeyCount = 100000;
    hammer2::MemoryBlockDevice device(128ULL * 1024ULL * 1024ULL);
    hammer2::Freemap freemap(device.capacity());
    hammer2::BlockStore store(device);
    hammer2::MerkleTree tree(store, freemap, 1);

    std::vector<hammer2::KeyValue> entries;
    entries.reserve(kLargeKeyCount);
    for (std::uint64_t index = 0; index < kLargeKeyCount; ++index) {
        entries.emplace_back(index, index * 3ULL + 1ULL);
    }

    const hammer2::BlockRef root_a = tree.build(std::move(entries));
    const std::size_t total_node_count = tree.collect_referenced_offsets(root_a).size();
    CHECK(total_node_count > 800U);
    store.reset_statistics();

    const hammer2::Key changed_key = static_cast<hammer2::Key>(kLargeKeyCount / 2U);
    const hammer2::Value new_value = 0x9e3779b97f4a7c15ULL;
    const hammer2::PutResult update = tree.put(changed_key, new_value);
    const hammer2::BlockRef root_b = tree.root();
    const std::size_t path_depth = tree.depth_for_key(changed_key);
    CHECK_EQ(update.replaced.size(), path_depth);

    hammer2::IncrementalDiffScanner scanner(store);
    const hammer2::DiffResult diff = scanner.diff(root_a, root_b);

    CHECK_EQ(diff.changed_keys.size(), 1U);
    CHECK_EQ(diff.changed_keys[0], changed_key);
    CHECK_EQ(diff.node_accesses, 6U);
    CHECK_EQ(scanner.node_accesses(), diff.node_accesses);
    CHECK_EQ(diff.node_accesses, 2ULL * static_cast<std::uint64_t>(path_depth));
    CHECK(diff.pruned_subtrees >= 60U);
    CHECK(diff.node_accesses < static_cast<std::uint64_t>(total_node_count) / 10U);

    std::vector<std::uint64_t> expected_released_offsets;
    expected_released_offsets.reserve(update.replaced.size());
    for (const hammer2::BlockRef& old_ref : update.replaced) {
        expected_released_offsets.push_back(old_ref.offset);
        CHECK_EQ(old_ref.mirror_tid, 1U);
    }
    std::sort(expected_released_offsets.begin(), expected_released_offsets.end());

    std::vector<std::uint64_t> actual_released_offsets;
    actual_released_offsets.reserve(diff.released_blocks.size());
    for (const hammer2::BlockRef& released : diff.released_blocks) {
        actual_released_offsets.push_back(released.offset);
        CHECK_EQ(released.mirror_tid, 1U);
    }
    std::sort(actual_released_offsets.begin(), actual_released_offsets.end());
    CHECK(actual_released_offsets == expected_released_offsets);

    CHECK_EQ(diff.added_blocks.size(), update.replaced.size());
    CHECK_EQ(diff.released_blocks.size(), update.replaced.size());
    bool contains_new_root = false;
    for (const hammer2::BlockRef& added : diff.added_blocks) {
        CHECK_EQ(added.mirror_tid, 2U);
        if (added.offset == root_b.offset) {
            contains_new_root = true;
        }
    }
    CHECK(contains_new_root);

    CHECK_EQ(tree.get(changed_key).value_or(0), new_value);
    CHECK_EQ(tree.get(changed_key - 1U).value_or(0), (changed_key - 1U) * 3ULL + 1ULL);
    CHECK_EQ(tree.get(changed_key + 1U).value_or(0), (changed_key + 1U) * 3ULL + 1ULL);

    std::cout << "  large tree nodes=" << total_node_count
              << ", path_depth=" << path_depth
              << ", diff_node_accesses=" << diff.node_accesses
              << ", pruned_subtrees=" << diff.pruned_subtrees << '\n';
}

void test_leaf_split_and_structural_diff() {
    hammer2::MemoryBlockDevice device(8ULL * 1024ULL * 1024ULL);
    hammer2::Freemap freemap(device.capacity());
    hammer2::BlockStore store(device);
    hammer2::MerkleTree tree(store, freemap, 1);

    std::vector<hammer2::KeyValue> entries;
    entries.reserve(hammer2::kLeafMaxEntries);
    for (std::uint64_t index = 0; index < hammer2::kLeafMaxEntries; ++index) {
        entries.emplace_back(index, index + 1U);
    }
    const hammer2::BlockRef root_a = tree.build(std::move(entries));

    constexpr hammer2::Key inserted_key = 100000;
    tree.put(inserted_key, 42U);
    const hammer2::BlockRef root_b = tree.root();
    CHECK_EQ(tree.depth_for_key(inserted_key), 2U);
    CHECK_EQ(tree.get(inserted_key).value_or(0), 42U);
    CHECK_EQ(tree.get(hammer2::kLeafMaxEntries - 1U).value_or(0),
             hammer2::kLeafMaxEntries);

    hammer2::IncrementalDiffScanner scanner(store);
    const hammer2::DiffResult diff = scanner.diff(root_a, root_b);
    CHECK(!diff.structurally_aligned);
    CHECK_EQ(diff.changed_keys.size(), 1U);
    CHECK_EQ(diff.changed_keys[0], inserted_key);
    CHECK_EQ(diff.added_blocks.size(), 3U);
    CHECK_EQ(diff.released_blocks.size(), 1U);
}

void test_repeated_insertions_exercise_splits_and_diff() {
    constexpr std::uint64_t kInsertCount = 5000;
    hammer2::MemoryBlockDevice device(256ULL * 1024ULL * 1024ULL);
    hammer2::Freemap freemap(device.capacity());
    hammer2::BlockStore store(device);
    hammer2::MerkleTree tree(store, freemap, 1);
    tree.build({});

    hammer2::BlockRef mid_root;
    for (std::uint64_t index = 0; index < kInsertCount; ++index) {
        tree.put(index, index * 2ULL + 1ULL);
        if (index == 1999U) {
            mid_root = tree.root();
        }
    }

    for (std::uint64_t index = 0; index < kInsertCount; ++index) {
        const std::optional<hammer2::Value> value = tree.get(index);
        CHECK(value.has_value());
        if (value.has_value()) {
            CHECK_EQ(*value, index * 2ULL + 1ULL);
        }
    }

    hammer2::IncrementalDiffScanner scanner(store);
    const hammer2::DiffResult diff = scanner.diff(mid_root, tree.root());
    CHECK_EQ(diff.changed_keys.size(), static_cast<std::size_t>(kInsertCount - 2000U));
    CHECK(diff.added_blocks.size() > 0U);
    CHECK(diff.released_blocks.size() > 0U);
    CHECK(diff.node_accesses > 0U);
}

struct TestCase {
    const char* name;
    void (*function)();
};

} // namespace

int main() {
    const std::vector<TestCase> tests = {
        {"sha256_and_128_byte_blockref", test_sha256_and_blockref_layout},
        {"freemap_hierarchical_radix_allocation", test_freemap_hierarchical_allocation},
        {"delayed_free_rotation_batch_reclaim", test_delayed_free_rotation_and_batch_reclaim},
        {"crash_rollback_pending_protection", test_crash_rollback_does_not_overwrite_pending_block},
        {"four_slot_superblock_corruption_fallback", test_four_slot_superblock_corruption_fallback},
        {"large_tree_mirror_tid_incremental_diff", test_large_tree_incremental_diff_access_count},
        {"leaf_split_structural_diff", test_leaf_split_and_structural_diff},
        {"repeated_insertions_split_stress", test_repeated_insertions_exercise_splits_and_diff},
    };

    for (const TestCase& test : tests) {
        std::cout << "[ RUN      ] " << test.name << '\n';
        try {
            test.function();
        } catch (const std::exception& error) {
            ++g_failure_count;
            std::cerr << "[ EXCEPTION ] " << test.name << ": " << error.what() << '\n';
        }
        std::cout << "[ DONE     ] " << test.name << '\n';
    }

    std::cout << "HAMMER2 tests: checks=" << g_check_count
              << ", failures=" << g_failure_count << '\n';
    return g_failure_count == 0 ? 0 : 1;
}
