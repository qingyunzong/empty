#include "fixture.hpp"

#include "ubifs/ubifs.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace {

int failures = 0;
int checks = 0;

void check(bool condition, const char *what) {
    ++checks;
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

ubifs::Report validate_image(std::span<const std::uint8_t> bytes,
                             ubifs::Options options = {}) {
    ubifs::MemorySource source(std::as_bytes(bytes));
    return ubifs::validate(source, {}, options);
}

bool has_code(const ubifs::Report &report, ubifs::ErrorCode code) {
    for (const auto &diagnostic : report.diagnostics) {
        if (diagnostic.severity == ubifs::Severity::error && diagnostic.code == code) {
            return true;
        }
    }
    return false;
}

void print_report(const ubifs::Report &report) {
    for (const auto &diagnostic : report.diagnostics) {
        std::fprintf(stderr, "  %s %s: %s (lnum=%u off=%u phys=%llu)\n",
                     diagnostic.severity == ubifs::Severity::error ? "error" : "warning",
                     std::string(ubifs::to_string(diagnostic.code)).c_str(),
                     diagnostic.detail.c_str(), diagnostic.lnum, diagnostic.node_offset,
                     static_cast<unsigned long long>(diagnostic.physical_offset));
    }
}

std::uint8_t *node_at(fixture::Image &image, std::uint32_t lnum,
                      std::uint32_t offset = 0) {
    return image.bytes.data() + static_cast<std::size_t>(lnum) * fixture::kLebSize + offset;
}

void test_crc_known_vector() {
    const std::array<std::uint8_t, 9> data{'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    const std::uint32_t crc = ubifs::crc32_ubi(0xFFFFFFFFU, data.data(), data.size());
    check(crc == 0x340BC6D9U, "UBI/UBIFS CRC32 matches the reflected IEEE vector without final xor");
}

void test_valid_images() {
    const auto raw = fixture::make_raw_ubifs();
    const auto report = validate_image(raw.bytes);
    check(report.valid(), "raw UBIFS image validates");
    if (!report.valid()) {
        print_report(report);
    }
    check(report.superblock.leb_size == fixture::kLebSize, "superblock LEB size");
    check(report.superblock.leb_count == fixture::kLebCount, "superblock LEB count");
    check(report.masters[0].valid && report.masters[1].valid, "both master copies validate");
    check(report.lpt.valid && report.lpt.lprops_nodes >= 1 && report.lpt.ltab_nodes >= 1,
          "LPT nodes validate");
    check(report.stats.index_nodes >= 1, "index node counted");
    check(report.stats.data_nodes >= 1, "data node counted");
    check(report.stats.nodes_checked >= 8, "all synthetic nodes checked");

    const auto ubi = fixture::make_ubi_image(3);
    const auto ubi_report = validate_image(ubi.bytes);
    check(ubi_report.valid(), "raw UBI-wrapped UBIFS image validates");
    if (!ubi_report.valid()) {
        print_report(ubi_report);
    }
    check(ubi_report.volume_id == 3, "volume ID selected from UBI VID headers");
    check(ubi_report.geometry.peb_size == fixture::kPebSize, "PEB size inferred");
    check(ubi_report.geometry.data_offset == fixture::kDataOffset, "UBI data offset inferred");
    check(ubi_report.stats.mapped_lebs == fixture::kLebCount, "all UBI LEBs mapped");
}

void test_ubi_header_corruption() {
    auto image = fixture::make_ubi_image();
    image.bytes[60] ^= 0x01U;
    const auto report = validate_image(image.bytes);
    check(!report.valid(), "EC CRC corruption rejected");
    check(has_code(report, ubifs::ErrorCode::bad_ec_header), "EC corruption has specific code");

    auto vid = fixture::make_ubi_image();
    vid.bytes[fixture::kVidOffset + 48] ^= 0x01U;
    const auto vid_report = validate_image(vid.bytes);
    check(!vid_report.valid(), "VID CRC corruption rejected");
    check(has_code(vid_report, ubifs::ErrorCode::bad_vid_header),
          "VID corruption has specific code");
}

void test_master_corruption() {
    auto image = fixture::make_raw_ubifs();
    node_at(image, 1)[4] ^= 0x01U;
    const auto report = validate_image(image.bytes);
    check(!report.valid(), "corrupt first master rejected in strict mode");
    check(has_code(report, ubifs::ErrorCode::bad_master), "master CRC error code");
}

void test_branch_rules() {
    auto order = fixture::make_raw_ubifs();
    auto *root = node_at(order, fixture::kRootLnum);
    const std::uint8_t *first_key = root + 32 + 12;
    std::uint8_t *second_key = root + 60 + 12;
    for (std::uint32_t i = 0; i < 8; ++i) {
        second_key[i] = first_key[i];
    }
    fixture::reseal_ubifs_node(order.bytes, fixture::kRootLnum, 0);
    const auto order_report = validate_image(order.bytes);
    check(!order_report.valid(), "non-increasing index branch keys rejected");
    check(has_code(order_report, ubifs::ErrorCode::bad_branch) ||
              has_code(order_report, ubifs::ErrorCode::key_order),
          "key ordering has an ordering-related error");

    auto self = fixture::make_raw_ubifs();
    auto *self_root = node_at(self, fixture::kRootLnum);
    const std::uint32_t self_lnum = fixture::kRootLnum;
    self_root[32] = static_cast<std::uint8_t>(self_lnum >> 24U);
    self_root[33] = static_cast<std::uint8_t>(self_lnum >> 16U);
    self_root[34] = static_cast<std::uint8_t>(self_lnum >> 8U);
    self_root[35] = static_cast<std::uint8_t>(self_lnum);
    self_root[36] = self_root[37] = self_root[38] = self_root[39] = 0;
    fixture::reseal_ubifs_node(self.bytes, fixture::kRootLnum, 0);
    const auto self_report = validate_image(self.bytes);
    check(!self_report.valid(), "self-referencing branch rejected");
    check(has_code(self_report, ubifs::ErrorCode::self_reference),
          "self-reference has specific code");

    auto outside = fixture::make_raw_ubifs();
    auto *bad_root = node_at(outside, fixture::kRootLnum);
    bad_root[32] = 0;
    bad_root[33] = 0;
    bad_root[34] = 0;
    bad_root[35] = 99;
    fixture::reseal_ubifs_node(outside.bytes, fixture::kRootLnum, 0);
    const auto outside_report = validate_image(outside.bytes);
    check(!outside_report.valid(), "out-of-range branch target rejected");
    check(has_code(outside_report, ubifs::ErrorCode::offset_out_of_range),
          "out-of-range branch has specific code");
}

void test_data_length_overflow() {
    auto image = fixture::make_raw_ubifs();
    auto *data = node_at(image, fixture::kDataLnum);
    data[40] = 0;
    data[41] = 0;
    data[42] = 0x13;
    data[43] = 0x88;
    fixture::reseal_ubifs_node(image.bytes, fixture::kDataLnum, 0);
    const auto report = validate_image(image.bytes);
    check(!report.valid(), "compressed/uncompressed data length overflow rejected");
    check(has_code(report, ubifs::ErrorCode::bad_leaf_key) ||
              has_code(report, ubifs::ErrorCode::bad_data_length),
          "data length overflow has a structural error");
}

void test_random_bit_flips() {
    const auto base = fixture::make_raw_ubifs();
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges = {
        {0, 4096}, {fixture::kLebSize, 1024}, {2 * fixture::kLebSize, 1024},
        {6 * fixture::kLebSize, 1024}, {7 * fixture::kLebSize, 1024},
        {fixture::kRootLnum * fixture::kLebSize, 160},
        {fixture::kInoLnum * fixture::kLebSize, 160},
        {fixture::kDataLnum * fixture::kLebSize, 96},
        {fixture::kDentLnum * fixture::kLebSize, 96},
    };
    std::uint64_t rng = 0x9E3779B97F4A7C15ULL;
    std::uint32_t rejected = 0;
    constexpr std::uint32_t iterations = 1024;
    for (std::uint32_t iteration = 0; iteration < iterations; ++iteration) {
        rng ^= rng << 13U;
        rng ^= rng >> 7U;
        rng ^= rng << 17U;
        const auto &range = ranges[rng % ranges.size()];
        const std::uint32_t offset = range.first +
                                     static_cast<std::uint32_t>((rng >> 32U) % range.second);
        const std::uint32_t bit = static_cast<std::uint32_t>((rng >> 24U) & 7U);
        auto image = base.bytes;
        image[offset] ^= static_cast<std::uint8_t>(1U << bit);
        ubifs::Options options;
        options.max_errors = 8;
        const auto report = validate_image(image, options);
        if (!report.valid()) {
            ++rejected;
        }
    }
    check(rejected >= 900, "random single-bit mutations are rejected without accepting corruption");
}

} // namespace

int main() {
    test_crc_known_vector();
    test_valid_images();
    test_ubi_header_corruption();
    test_master_corruption();
    test_branch_rules();
    test_data_length_overflow();
    test_random_bit_flips();

    if (failures != 0) {
        std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("%d checks passed\n", checks);
    return 0;
}
