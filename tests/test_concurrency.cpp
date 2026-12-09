#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "mdverify/mdverify.hpp"
#include "test_framework.hpp"
#include "test_util.hpp"

using namespace mdv;
using namespace mdvtest;

// Many threads parse the same read-only images concurrently. Build with
// -fsanitize=thread (MDVERIFY_TSAN=ON) to prove the absence of data races.
MDV_TEST(concurrent_read_only_parsing_has_no_races) {
    Bytes sb_image = SuperblockBuilder{}
                         .set_role(0, 0)
                         .set_role(1, kRoleFaulty)
                         .finalize_checksum()
                         .take();
    Bytes v3 = build_v3_bitmap(20000, {1, 100, 19999});
    Bytes v4 = build_v4_bitmap(2000, {0, 512, 1999});

    constexpr int kThreads = 8;
    constexpr int kIterations = 200;
    std::atomic<int> matched{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int worker = 0; worker < kThreads; ++worker) {
        threads.emplace_back([&] {
            for (int iteration = 0; iteration < kIterations; ++iteration) {
                auto sb = parse_superblock_1(sb_image);
                auto log = parse_bad_block_log(sb_image, sb.value());
                auto bm3 = parse_bitmap(v3);
                auto bm4 = parse_bitmap(v4);
                if (sb.ok() && sb.value().checksum_verified &&
                    log.ok() && bm3.ok() && bm4.ok() &&
                    bm3.value().set_bits == 3 &&
                    bm4.value().set_bits == 3) {
                    matched.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    MDV_REQUIRE_EQ(matched.load(), kThreads * kIterations);
}

MDV_TEST(concurrent_full_verification_is_independent) {
    Bytes a = SuperblockBuilder{}
                  .set_role(0, 0)
                  .set_role(1, kRoleFaulty)
                  .finalize_checksum()
                  .take();
    Bytes b_buf = SuperblockBuilder{}
                      .set_role(0, 0)
                      .set_role(1, kRoleFaulty)
                      .finalize_checksum()
                      .take();
    put_u32(b_buf, kSbDevNumber, 1);
    put_u32(b_buf, kSbCsum, 0);
    auto csum = compute_superblock_checksum(b_buf, 4);
    put_u32(b_buf, kSbCsum, csum.value());

    MemberView first{};
    first.name = "sda";
    first.superblock_image = a;
    MemberView second{};
    second.name = "sdb";
    second.superblock_image = b_buf;
    MemberView views[] = {first, second};

    constexpr int kThreads = 6;
    std::atomic<int> oks{0};
    std::vector<std::thread> threads;
    for (int worker = 0; worker < kThreads; ++worker) {
        threads.emplace_back([&] {
            for (int iteration = 0; iteration < 100; ++iteration) {
                ArrayReport report = verify_array(views);
                if (report.ok()) oks.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    MDV_REQUIRE_EQ(oks.load(), kThreads * 100);
}
