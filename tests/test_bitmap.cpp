#include "test_framework.hpp"

#include "drbdal/bitmap.hpp"
#include "drbdal/types.hpp"

TEST_CASE(bitmap_mark_and_clear) {
    drbdal::OutOfSyncBitmap bitmap(256u);
    CHECK_TRUE(bitmap.allClean());
    bitmap.mark(65u);
    CHECK_TRUE(bitmap.isDirty(65u));
    CHECK_FALSE(bitmap.isDirty(64u));
    CHECK_EQ(bitmap.dirtyCount(), 1u);
    bitmap.clear(65u);
    CHECK_TRUE(bitmap.allClean());
}

TEST_CASE(bitmap_mark_extent_covers_1024_blocks) {
    const uint64_t block_count = 4u * drbdal::kExtentBlocks;
    drbdal::OutOfSyncBitmap bitmap(block_count);
    bitmap.markExtent(2u);
    CHECK_EQ(bitmap.dirtyCount(),
             static_cast<uint64_t>(drbdal::kExtentBlocks));
    CHECK_FALSE(bitmap.isDirty(2u * drbdal::kExtentBlocks - 1u));
    CHECK_TRUE(bitmap.isDirty(2u * drbdal::kExtentBlocks));
    CHECK_TRUE(bitmap.isDirty(3u * drbdal::kExtentBlocks - 1u));
    CHECK_FALSE(bitmap.isDirty(3u * drbdal::kExtentBlocks));
}

TEST_CASE(bitmap_range_clamps_at_device_end) {
    drbdal::OutOfSyncBitmap bitmap(100u);
    bitmap.markRange(90u, 50u);
    CHECK_EQ(bitmap.dirtyCount(), 10u);
}

TEST_CASE(bitmap_merge_ors_words) {
    drbdal::OutOfSyncBitmap a(128u);
    drbdal::OutOfSyncBitmap b(128u);
    a.mark(1u);
    b.mark(127u);
    a.merge(b);
    CHECK_EQ(a.dirtyCount(), 2u);
    CHECK_TRUE(a.isDirty(1u));
    CHECK_TRUE(a.isDirty(127u));
}
