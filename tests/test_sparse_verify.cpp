#include "test_support.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace sparse_verify;
using namespace sparse_verify::test;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

void test_valid_mixed_image() {
    auto image = ImageBuilder(4096)
                     .raw_blocks(2, 42)
                     .fill(3, 0xDEADBEEFu)
                     .dont_care(5)
                     .raw_blocks(1, 7)
                     .build();
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(result.ok());
    CHECK(result.chunks_seen == 4);
    CHECK(result.blocks_seen == 11);
    CHECK(result.bytes_consumed == image.size());
    CHECK(result.info.block_sz == 4096);
}

void test_crc_round_trip() {
    auto image = ImageBuilder(4096)
                     .raw_blocks(3, 99)
                     .fill(2, 0x11223344u)
                     .dont_care(4)
                     .build();
    const std::uint32_t digest = ImageBuilder::expected_crc(image);
    image = ImageBuilder(4096)
                .raw_blocks(3, 99)
                .fill(2, 0x11223344u)
                .dont_care(4)
                .crc(digest)
                .build();
    VerifyOptions options;
    options.verify_crc = true;
    const VerifyResult result = verify_bytes(as_bytes(image), options);
    CHECK(result.ok());
    CHECK(result.crc_chunk_present);
    CHECK(result.computed_crc32 == digest);
    CHECK(result.expected_crc32 == digest);
}

void test_crc_corruption_detected() {
    auto image = ImageBuilder(4096).raw_blocks(2, 5).crc(0x12345678u).build();
    VerifyOptions options;
    options.verify_crc = true;
    const VerifyResult result = verify_bytes(as_bytes(image), options);
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kCrcMismatch));
}

void test_bad_magic() {
    auto image = ImageBuilder().raw_blocks(1).build();
    image[0] = static_cast<std::byte>(0x00);
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kBadMagic));
}

void test_truncated_file_header() {
    std::vector<std::byte> tiny(12, std::byte{0});
    const VerifyResult result = verify_bytes(as_bytes(tiny));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kTruncatedImage));
}

void test_raw_size_mismatch() {
    // Declares 2 blocks but lies about chunk_sz.
    auto image =
        ImageBuilder(4096)
            .raw_chunk(static_cast<std::uint16_t>(ChunkType::kRaw),
                       4096u, 2u)
            .build();
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kRawSizeMismatch));
}

void test_fill_size_contradiction() {
    auto image =
        ImageBuilder(4096)
            .raw_chunk(static_cast<std::uint16_t>(ChunkType::kFill),
                       8u, 3u)
            .build();
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kFillSizeMismatch));
}

void test_dontcare_cumulative_mismatch() {
    // Header totals are computed honestly; lie about total_blks afterwards.
    auto malformed = ImageBuilder(4096).dont_care(4).build();
    put_le32(malformed, 16, 999u);
    const VerifyResult result = verify_bytes(as_bytes(malformed));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kTotalBlocksMismatch));
}

void test_zero_total_blocks_with_real_chunks() {
    // Header claims zero output blocks while chunks actually produce data.
    auto image = ImageBuilder(4096).raw_blocks(2).build();
    put_le32(image, 16, 0u);
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kZeroTotalBlocks));
    CHECK(result.has(IssueCode::kTotalBlocksMismatch));
}

void test_crc_digest_wrong_width() {
    auto image =
        ImageBuilder(4096)
            .raw_chunk(static_cast<std::uint16_t>(ChunkType::kCrc32),
                       8u, 0u)
            .build();
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kCrcDigestNotFourBytes));
}

void test_crc_total_sz_nonzero() {
    auto image =
        ImageBuilder(4096)
            .raw_chunk(static_cast<std::uint16_t>(ChunkType::kCrc32),
                       4u, 7u)
            .build();
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kCrcSizeMismatch));
}

void test_payload_out_of_bounds() {
    auto image = ImageBuilder(4096)
                     .raw_blocks(2)
                     .build();
    image.resize(image.size() - 64);
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kPayloadOutOfBounds) ||
          result.has(IssueCode::kTruncatedImage));
}

void test_chunk_header_truncated() {
    auto image = ImageBuilder(4096).raw_blocks(1).build();
    image.resize(kFileHeaderSize + 6);
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kTruncatedChunkHeader));
}

void test_unknown_chunk_type() {
    auto image = ImageBuilder(4096).raw_chunk(0xCAFEu, 0u, 1u).build();
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kUnknownChunkType));
}

void test_trailing_bytes() {
    std::vector<std::byte> tail(32, std::byte{0xAA});
    auto image = ImageBuilder(4096).raw_blocks(1).bytes(tail).build();
    const VerifyResult strict = verify_bytes(as_bytes(image));
    CHECK(!strict.ok());
    CHECK(strict.has(IssueCode::kTrailingBytes));

    VerifyOptions lenient;
    lenient.reject_trailing_bytes = false;
    const VerifyResult relaxed = verify_bytes(as_bytes(image), lenient);
    CHECK(relaxed.ok());
}

void test_block_size_rules() {
    auto bad_align = ImageBuilder(4097).raw_blocks(1).build();
    CHECK(verify_bytes(as_bytes(bad_align))
              .has(IssueCode::kBlockSizeNotMultipleOf4));

    auto zero_bs = ImageBuilder(1).build();
    put_le32(zero_bs, 12, 0u);
    const VerifyResult result = verify_bytes(as_bytes(zero_bs));
    CHECK(result.has(IssueCode::kBlockSizeTooSmall));
}

void test_header_size_too_small() {
    auto image = ImageBuilder(4096)
                     .set_header_sizes(24, 12)
                     .raw_blocks(1)
                     .build();
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(result.has(IssueCode::kFileHeaderTooSmall));
    CHECK(!result.ok());
}

void test_chunk_count_mismatch() {
    auto image = ImageBuilder(4096).raw_blocks(1).build();
    put_le32(image, 20, 5u);  // lie about total_chunks
    const VerifyResult result = verify_bytes(as_bytes(image));
    CHECK(!result.ok());
    CHECK(result.has(IssueCode::kChunkCountMismatch) ||
          result.has(IssueCode::kTruncatedChunkHeader));
}

void test_visitor_order_and_records() {
    auto image = ImageBuilder(4096)
                     .raw_blocks(2, 1)
                     .fill(1, 0xABABABABu)
                     .dont_care(3)
                     .build();
    std::vector<ChunkRecord> records;
    const VerifyResult result =
        verify_bytes(as_bytes(image), {},
                     [&](const ChunkRecord& record) {
                         records.push_back(record);
                     });
    CHECK(result.ok());
    CHECK(records.size() == 3);
    CHECK(records[0].type == ChunkType::kRaw);
    CHECK(records[0].actual_payload_sz == 8192u);
    CHECK(records[0].output_block == 0u);
    CHECK(records[1].type == ChunkType::kFill);
    CHECK(records[1].output_block == 2u);
    CHECK(records[2].type == ChunkType::kDontCare);
    CHECK(records[2].output_block == 3u);
}

void test_memory_budget_bounded() {
    auto image = ImageBuilder(4096).raw_blocks(16, 11).build();
    VerifyOptions options;
    options.max_buffer_bytes = 64u * 1024u;
    const VerifyResult result = verify_bytes(as_bytes(image), options);
    CHECK(result.ok());
    CHECK(result.buffer_bytes_used <= options.max_buffer_bytes);
}

void test_concurrent_verification() {
    const auto image = ImageBuilder(4096)
                           .raw_blocks(4, 13)
                           .fill(2, 0x01020304u)
                           .dont_care(2)
                           .build();
    constexpr int kThreads = 8;
    std::atomic<int> successes{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < kThreads; ++t) {
        pool.emplace_back([&] {
            for (int iteration = 0; iteration < 50; ++iteration) {
                const VerifyResult result = verify_bytes(as_bytes(image));
                if (result.ok() && result.chunks_seen == 3) {
                    ++successes;
                }
            }
        });
    }
    for (std::thread& thread : pool) {
        thread.join();
    }
    CHECK(successes.load() == kThreads * 50);
}

void test_file_reader_round_trip() {
    auto image = ImageBuilder(4096)
                     .raw_blocks(2, 21)
                     .dont_care(1)
                     .build();
    const auto path =
        std::filesystem::temp_directory_path() / "sparse_verify_test.img";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(image.data()),
                  static_cast<std::streamsize>(image.size()));
    }
    FileReader reader(path.string().c_str());
    CHECK(reader.size() == image.size());
    const VerifyResult result = verify(reader);
    CHECK(result.ok());
    CHECK(result.blocks_seen == 3);
    std::filesystem::remove(path);
}

void test_issue_cap_enforced() {
    // Non-fatal warnings (zero total blocks + zero chunk count) still respect
    // the retained-issue cap and append a single suppression marker.
    auto image = ImageBuilder(4096).build();
    VerifyOptions options;
    options.max_issues = 1;
    const VerifyResult result = verify_bytes(as_bytes(image), options);
    CHECK(result.issues.size() == 2);
    CHECK(result.has(IssueCode::kIssueLimitReached));
}

}  // namespace

int main() {
    test_valid_mixed_image();
    test_crc_round_trip();
    test_crc_corruption_detected();
    test_bad_magic();
    test_truncated_file_header();
    test_raw_size_mismatch();
    test_fill_size_contradiction();
    test_dontcare_cumulative_mismatch();
    test_zero_total_blocks_with_real_chunks();
    test_crc_digest_wrong_width();
    test_crc_total_sz_nonzero();
    test_payload_out_of_bounds();
    test_chunk_header_truncated();
    test_unknown_chunk_type();
    test_trailing_bytes();
    test_block_size_rules();
    test_header_size_too_small();
    test_chunk_count_mismatch();
    test_visitor_order_and_records();
    test_memory_budget_bounded();
    test_concurrent_verification();
    test_file_reader_round_trip();
    test_issue_cap_enforced();

    if (g_failures == 0) {
        std::puts("all sparse_verify tests passed");
        return 0;
    }
    std::printf("%d test(s) failed\n", g_failures);
    return 1;
}
