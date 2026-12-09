#include <cstdint>
#include <random>
#include <vector>

#include "mdverify/mdverify.hpp"
#include "test_framework.hpp"
#include "test_util.hpp"

using namespace mdv;
using namespace mdvtest;

// Throw thousands of arbitrary byte strings at every parser. Under the
// sanitizer build any out-of-bounds access / UB fails the test; here we only
// assert that the library returns Results or Issue records instead of aborting.
MDV_TEST(fuzz_random_never_crashes_parsers) {
    for (std::uint32_t seed = 1; seed <= 4000; ++seed) {
        const std::size_t length = (seed * 37u) % 8192;
        Bytes data = fuzz_case(seed, length);

        auto sb = parse_superblock_1(data);
        if (sb.ok()) {
            auto log = parse_bad_block_log(data, sb.value());
            if (log.ok()) {
                for (const auto& range : log.value().ranges) {
                    auto issues = validate_bad_block_range(range, 0);
                    (void)issues;
                }
            }
        }
        auto bm = parse_bitmap(data);
        if (bm.ok()) {
            MDV_REQUIRE(bm.value().set_bits <= bm.value().total_bits);
        }
    }
}

// Start from a valid superblock and mutate single/multiple bytes.
MDV_TEST(fuzz_mutated_valid_superblocks_never_crash) {
    Bytes valid = SuperblockBuilder{}
                      .set_role(0, 0)
                      .set_role(1, kRoleFaulty)
                      .finalize_checksum()
                      .take();
    for (std::uint32_t seed = 1; seed <= 2000; ++seed) {
        Bytes mutated = valid;
        std::mt19937 rng(seed);
        const int mutations = 1 + static_cast<int>(rng() % 8);
        std::uniform_int_distribution<std::size_t> pos(0, mutated.size() - 1);
        std::uniform_int_distribution<int> val(0, 255);
        for (int i = 0; i < mutations; ++i) {
            mutated[pos(rng)] = static_cast<std::uint8_t>(val(rng));
        }
        auto sb = parse_superblock_1(mutated);
        if (sb.ok()) {
            auto log = parse_bad_block_log(mutated, sb.value());
            (void)log;
        }
    }
}

// Hostile header field combinations: max_dev / numentries / sync_size spikes.
MDV_TEST(fuzz_hostile_index_spikes_are_bounded) {
    SuperblockParseOptions options;
    options.max_role_slots = 8;
    for (std::uint32_t spike :
         {0xffffffffu, 0x80000000u, 65535u, 9u, 1000000u}) {
        Bytes image = SuperblockBuilder{}.take();
        put_u32(image, kSbMaxDev, spike);
        auto sb = parse_superblock_1(image, options);
        MDV_REQUIRE(sb.ok());
        MDV_REQUIRE(sb.value().roles.size() <= 8u);
    }

    for (std::uint64_t sync :
         {0xffffffffffffffffULL, 1ULL << 40, 500000000ULL}) {
        Bytes bm = build_v3_bitmap(64, {});
        put_u64(bm, kBmSyncSize, sync);
        BitmapParseOptions bm_options;
        bm_options.collect_indices = false;
        bm_options.max_bits = 1024;
        auto parsed = parse_bitmap(bm, bm_options);
        MDV_REQUIRE(parsed.ok());
        MDV_REQUIRE(parsed.value().total_bits <= 1024u);
    }
}
