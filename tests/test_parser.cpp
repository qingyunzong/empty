#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "f2fs_readonly/parser.h"
#include "test_image.h"

namespace {

int failures = 0;

#define CHECK(condition)                                                      \
    do {                                                                      \
        if (!(condition)) {                                                   \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,    \
                         __LINE__, #condition);                               \
            ++failures;                                                       \
        }                                                                     \
    } while (false)

void test_valid_image_selects_newest_slot() {
    auto reader = f2fsro_test::make_valid_image();
    f2fsro::Parser parser;
    const auto first_code = parser.parse(reader);
    if (first_code != f2fsro::ErrorCode::Ok) {
        std::fprintf(stderr, "valid image error: %d %s block=%u index=%u %s\n",
                     static_cast<int>(first_code),
                     f2fsro::error_message(first_code), parser.error().block,
                     parser.error().index, parser.error().detail.c_str());
    }
    CHECK(first_code == f2fsro::ErrorCode::Ok);
    CHECK(parser.image().selected_checkpoint == 1);
    CHECK(parser.image().checkpoint_version == 11);
    CHECK(parser.nat().size() == 600);
    CHECK(parser.sit().size() == 5);
    CHECK(parser.find_nat(3) != nullptr);
    CHECK(parser.find_nat(3)->block_address == parser.image().main_base / 4096u);
    CHECK(parser.find_nat(3)->journal_override);
    CHECK(parser.find_sit(0) != nullptr);
    CHECK(parser.find_sit(0)->valid_block_count == 1);
}

void test_fallback_to_older_valid_checkpoint() {
    f2fsro_test::ImageOptions options;
    options.second_valid = false;
    auto reader = f2fsro_test::make_valid_image(options);
    f2fsro::Parser parser;
    CHECK(parser.parse(reader) == f2fsro::ErrorCode::Ok);
    CHECK(parser.image().selected_checkpoint == 0);
    CHECK(parser.image().checkpoint_version == 10);
}

void test_no_valid_checkpoint() {
    f2fsro_test::ImageOptions options;
    options.first_valid = false;
    options.second_valid = false;
    auto reader = f2fsro_test::make_valid_image(options);
    f2fsro::Parser parser;
    CHECK(parser.parse(reader) == f2fsro::ErrorCode::NoValidCheckpoint);
    CHECK(parser.error().code == f2fsro::ErrorCode::NoValidCheckpoint);
}

void test_truncation_never_reads_past_end() {
    auto full = f2fsro_test::make_valid_image();
    for (const uint64_t cut : {uint64_t{1024}, uint64_t{4095}, uint64_t{8192},
                               uint64_t{4096 * 3u}}) {
        std::vector<std::byte> short_bytes(full.bytes().begin(),
                                           full.bytes().begin() +
                                               long(cut < full.bytes().size()
                                                        ? cut
                                                        : full.bytes().size()));
        f2fsro_test::VectorReader reader(std::move(short_bytes));
        f2fsro::Parser parser;
        const auto code = parser.parse(reader);
        CHECK(code == f2fsro::ErrorCode::TruncatedImage ||
              code == f2fsro::ErrorCode::InvalidSuperblock ||
              code == f2fsro::ErrorCode::ReaderError);
    }
}

void test_nat_reserved_address_is_rejected() {
    auto reader = f2fsro_test::make_valid_image();
    auto& image = reader.bytes();
    const auto geometry = f2fsro_test::make_geometry(4096, 2, 600);
    const size_t journal_block =
        size_t{f2fsro_test::CP_BASE + f2fsro_test::CP_SLOT_STRIDE + 2u} *
        f2fsro_test::BLOCK_SIZE;
    const size_t addresses = journal_block + 4u +
                             f2fsro_test::NAT_JOURNAL_ENTRIES * 4u;
    f2fsro_test::put32(image.data() + addresses + 4, 2);
    (void)geometry;

    f2fsro::Parser parser;
    CHECK(parser.parse(reader) == f2fsro::ErrorCode::InvalidNat);
}

void test_nid_self_loop_is_rejected() {
    f2fsro_test::ImageOptions options;
    options.valid_nat = false;
    auto reader = f2fsro_test::make_valid_image(options);
    f2fsro::Parser parser;
    CHECK(parser.parse(reader) == f2fsro::ErrorCode::NidLoop);
}

void test_invalid_superblock_magic() {
    auto reader = f2fsro_test::make_valid_image();
    f2fsro_test::put32(reader.bytes().data() + f2fsro_test::SB_OFF, 0);
    f2fsro::Parser parser;
    CHECK(parser.parse(reader) == f2fsro::ErrorCode::InvalidSuperblock);
}

void test_budget_is_enforced() {
    auto reader = f2fsro_test::make_valid_image();
    f2fsro::Parser parser;
    f2fsro::ParseOptions options;
    options.metadata_heap_budget = 1024;
    CHECK(parser.parse(reader, options) == f2fsro::ErrorCode::ResourceLimit);
}

void test_checkpoint_payload_overflow_is_bounded() {
    auto reader = f2fsro_test::make_valid_image();
    for (uint32_t slot = 0; slot < 2; ++slot) {
        const uint32_t cp_block =
            f2fsro_test::CP_BASE + slot * f2fsro_test::CP_SLOT_STRIDE;
        std::byte* cp = reader.bytes().data() + cp_block * 4096u;
        f2fsro_test::put32(cp + 4096u + 256u, 0xffffffffu);
        f2fsro_test::put32(cp + 4096u + f2fsro_test::CP_CRC_OFF, 0);
        const uint32_t crc = f2fsro_test::crc32(cp + 4096u, 4096u);
        f2fsro_test::put32(cp + 4096u + f2fsro_test::CP_CRC_OFF, crc);
    }
    f2fsro::Parser parser;
    const auto payload_code = parser.parse(reader);
    if (payload_code != f2fsro::ErrorCode::NoValidCheckpoint) {
        std::fprintf(stderr, "payload code=%d %s\n",
                     static_cast<int>(payload_code),
                     f2fsro::error_message(payload_code));
    }
    CHECK(payload_code == f2fsro::ErrorCode::NoValidCheckpoint);
}

void test_sit_bitmap_corruption() {
    auto reader = f2fsro_test::make_valid_image();
    const auto geometry = f2fsro_test::make_geometry(5120, 5, 600);
    const size_t sit_entry =
        size_t{geometry.sit_pack_start()} * 4096u;
    f2fsro_test::put16(reader.bytes().data() + sit_entry, 3);
    f2fsro::Parser parser;
    CHECK(parser.parse(reader) == f2fsro::ErrorCode::InvalidSit);
}

void test_orphan_summary_is_rejected() {
    auto reader = f2fsro_test::make_valid_image();
    const auto geometry = f2fsro_test::make_geometry(5120, 5, 600);
    for (uint32_t slot = 0; slot < 2; ++slot) {
        const size_t cp_block =
            f2fsro_test::CP_BASE + slot * f2fsro_test::CP_SLOT_STRIDE;
        std::byte* cp = reader.bytes().data() + cp_block * 4096u;
        f2fsro_test::put32(cp + 4096u + 280u,
                           geometry.main_segments + 1u);
        f2fsro_test::put32(cp + 4096u + f2fsro_test::CP_CRC_OFF, 0);
        const uint32_t crc = f2fsro_test::crc32(cp + 4096u, 4096u);
        f2fsro_test::put32(cp + 4096u + f2fsro_test::CP_CRC_OFF, crc);
    }
    f2fsro::Parser parser;
    const auto orphan_code = parser.parse(reader);
    if (orphan_code != f2fsro::ErrorCode::NoValidCheckpoint) {
        std::fprintf(stderr, "orphan code=%d %s\n",
                     static_cast<int>(orphan_code),
                     f2fsro::error_message(orphan_code));
    }
    CHECK(orphan_code == f2fsro::ErrorCode::NoValidCheckpoint);
}

}  // namespace

int main() {
    test_valid_image_selects_newest_slot();
    test_fallback_to_older_valid_checkpoint();
    test_no_valid_checkpoint();
    test_truncation_never_reads_past_end();
    test_nat_reserved_address_is_rejected();
    test_nid_self_loop_is_rejected();
    test_invalid_superblock_magic();
    test_budget_is_enforced();
    test_checkpoint_payload_overflow_is_bounded();
    test_sit_bitmap_corruption();
    test_orphan_summary_is_rejected();
    if (failures != 0) {
        std::printf("%d test(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("all parser tests passed\n");
    return EXIT_SUCCESS;
}
