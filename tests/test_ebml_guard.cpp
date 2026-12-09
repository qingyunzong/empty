#include "ebml_guard/ebml_guard.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using ebmlguard::ErrorCode;
using ebmlguard::Limits;
using ebmlguard::Profile;
using ebmlguard::Report;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                      \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(condition)) {                                                  \
            ++g_failures;                                                    \
            std::cerr << "CHECK failed: " << #condition << " at " << __FILE__ \
                      << ':' << __LINE__ << '\n';                            \
        }                                                                    \
    } while (0)

#define CHECK_CODE(report, expected)                                         \
    do {                                                                     \
        const Report& check_report = (report);                              \
        ++g_checks;                                                          \
        if (check_report.valid ||                                            \
            check_report.code != (expected)) {                               \
            ++g_failures;                                                    \
            std::cerr << "Expected " << ebmlguard::error_message(expected)   \
                      << " but got valid=" << check_report.valid              \
                      << " code="                                             \
                      << ebmlguard::error_message(check_report.code)          \
                      << " offset=" << check_report.offset << '\n';           \
        }                                                                    \
    } while (0)

class Builder {
public:
    std::vector<std::uint8_t> data;

    void append_byte(std::uint8_t value) { data.push_back(value); }

    void append_bytes(const std::uint8_t* pointer, std::size_t size) {
        data.insert(data.end(), pointer, pointer + size);
    }

    void append_bytes(const std::vector<std::uint8_t>& bytes) {
        data.insert(data.end(), bytes.begin(), bytes.end());
    }

    void append(const std::vector<std::uint8_t>& bytes) {
        append_bytes(bytes);
    }

    void append_id(std::uint32_t id) {
        std::uint8_t encoded[4] = {
            static_cast<std::uint8_t>((id >> 24) & 0xFFu),
            static_cast<std::uint8_t>((id >> 16) & 0xFFu),
            static_cast<std::uint8_t>((id >> 8) & 0xFFu),
            static_cast<std::uint8_t>(id & 0xFFu),
        };
        int first = 0;
        while (first < 3 && encoded[first] == 0) {
            ++first;
        }
        append_bytes(encoded + first, static_cast<std::size_t>(4 - first));
    }

    void append_size(std::uint64_t size, int forced_width = 0) {
        int width = forced_width;
        if (width == 0) {
            if (size <= 0x7Full) width = 1;
            else if (size <= 0x3FFFull) width = 2;
            else if (size <= 0x1FFFFFull) width = 3;
            else if (size <= 0xFFFFFFFull) width = 4;
            else if (size <= 0x7FFFFFFFFFull) width = 5;
            else if (size <= 0x3FFFFFFFFFFull) width = 6;
            else if (size <= 0x1FFFFFFFFFFFFFull) width = 7;
            else width = 8;
        }

        const std::uint64_t marker = 1ULL << (7 * width);
        const std::uint64_t encoded = marker | size;
        for (int shift = 8 * width - 8; shift >= 0; shift -= 8) {
            append_byte(static_cast<std::uint8_t>((encoded >> shift) & 0xFFu));
        }
    }

    void append_unknown_size(int width) {
        append_size((1ULL << (7 * width)) - 1ULL, width);
    }

    void element(std::uint32_t id, const Builder& payload) {
        append_id(id);
        append_size(payload.data.size());
        append_bytes(payload.data);
    }

    void element_bytes(std::uint32_t id,
                        const std::vector<std::uint8_t>& payload) {
        append_id(id);
        append_size(payload.size());
        append_bytes(payload);
    }

    void uint_element(std::uint32_t id, std::uint64_t value) {
        std::uint8_t value_bytes[8] = {};
        int width = 1;
        if (value != 0) {
            width = 0;
            for (int i = 7; i >= 0; --i) {
                value_bytes[i] =
                    static_cast<std::uint8_t>((value >> (8 * (7 - i))) & 0xFFu);
            }
            for (int i = 0; i < 8; ++i) {
                if (value_bytes[i] != 0) {
                    width = 8 - i;
                    break;
                }
            }
        }
        append_id(id);
        append_size(static_cast<std::uint64_t>(width));
        append_bytes(value_bytes + (8 - width),
                      static_cast<std::size_t>(width));
    }

    void string_element(std::uint32_t id, const std::string& value) {
        append_id(id);
        append_size(value.size());
        append_bytes(reinterpret_cast<const std::uint8_t*>(value.data()),
                     value.size());
    }

    std::size_t append_uint_fixed(std::uint32_t id,
                                  std::uint64_t value,
                                  unsigned width) {
        append_id(id);
        append_size(width);
        const std::size_t value_offset = data.size();
        for (int shift = static_cast<int>(width) * 8 - 8; shift >= 0;
             shift -= 8) {
            append_byte(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
        }
        return value_offset;
    }

    void patch_u16(std::size_t offset, std::uint16_t value) {
        data[offset] = static_cast<std::uint8_t>(value >> 8);
        data[offset + 1] = static_cast<std::uint8_t>(value & 0xFFu);
    }
};

std::vector<std::uint8_t> id_bytes(std::uint32_t id) {
    Builder builder;
    builder.append_id(id);
    return builder.data;
}

Builder make_ebml_header() {
    Builder header;
    header.uint_element(0x4286u, 1);
    header.uint_element(0x42F7u, 2);
    header.uint_element(0x42F2u, 4);
    header.uint_element(0x42F3u, 8);
    header.string_element(0x4282u, "matroska");
    header.uint_element(0x4287u, 4);
    header.uint_element(0x4285u, 2);
    return header;
}

Builder make_info() {
    Builder payload;
    payload.uint_element(0x2AD7B1u, 1'000'000);
    payload.string_element(0x4D80u, "ebml-guard-muxer");
    payload.string_element(0x5741u, "ebml-guard-writer");

    Builder info;
    info.element(0x1549A966u, payload);
    return info;
}

Builder make_tracks() {
    Builder track_entry;
    track_entry.uint_element(0xD7u, 1);
    track_entry.uint_element(0x73C5u, 0x123456789ABCDEFull);
    track_entry.uint_element(0x83u, 1);
    track_entry.string_element(0x86u, "V_MPEG4/ISO/AVC");

    Builder tracks_payload;
    tracks_payload.element(0xAEu, track_entry);

    Builder tracks;
    tracks.element(0x1654AE6Bu, tracks_payload);
    return tracks;
}

Builder make_cluster() {
    Builder payload;
    payload.uint_element(0xE7u, 0);

    std::vector<std::uint8_t> block_payload = {
        0x81u, 0x00u, 0x00u, 0x00u, 0x10u, 0x20u, 0x30u, 0x40u};
    payload.element_bytes(0xA3u, block_payload);

    Builder cluster;
    cluster.element(0x1F43B675u, payload);
    return cluster;
}

Builder make_document_without_seek() {
    Builder segment_payload;
    segment_payload.append(make_info().data);
    segment_payload.append(make_tracks().data);
    segment_payload.append(make_cluster().data);

    Builder document;
    document.element(0x1A45DFA3u, make_ebml_header());
    document.element(0x18538067u, segment_payload);
    return document;
}

Builder make_seek_head(const std::vector<std::pair<std::uint32_t, std::uint64_t>>& entries) {
    Builder head_payload;
    for (const auto& [target_id, position] : entries) {
        Builder seek_entry;
        const std::vector<std::uint8_t> target = id_bytes(target_id);
        seek_entry.append_id(0x53ABu);
        seek_entry.append_size(target.size());
        seek_entry.append_bytes(target);
        seek_entry.append_uint_fixed(0x53ACu, position, 2);

        Builder seek_element;
        seek_element.element(0x4DBBu, seek_entry);
        head_payload.append(seek_element.data);
    }

    Builder seek_head;
    seek_head.element(0x114D9B74u, head_payload);
    return seek_head;
}

Builder make_valid_seek_document() {
    Builder after_seek;
    const std::uint64_t info_offset = after_seek.data.size();
    after_seek.append(make_info().data);
    const std::uint64_t tracks_offset = after_seek.data.size();
    after_seek.append(make_tracks().data);
    const std::uint64_t cluster_offset = after_seek.data.size();
    after_seek.append(make_cluster().data);

    Builder dummy_head = make_seek_head({
        {0x1549A966u, 0},
        {0x1654AE6Bu, 0},
        {0x1F43B675u, 0},
    });

    const std::uint64_t info_position = dummy_head.data.size() + info_offset;
    const std::uint64_t tracks_position =
        dummy_head.data.size() + tracks_offset;
    const std::uint64_t cluster_position =
        dummy_head.data.size() + cluster_offset;

    Builder real_head = make_seek_head({
        {0x1549A966u, info_position},
        {0x1654AE6Bu, tracks_position},
        {0x1F43B675u, cluster_position},
    });

    Builder segment_payload;
    segment_payload.append(real_head.data);
    segment_payload.append(after_seek.data);

    Builder document;
    document.element(0x1A45DFA3u, make_ebml_header());
    document.element(0x18538067u, segment_payload);
    return document;
}

Builder make_self_seek_cycle() {
    Builder seek_head = make_seek_head({{0x114D9B74u, 0}});
    Builder segment_payload;
    segment_payload.append(seek_head.data);

    Builder document;
    document.element(0x1A45DFA3u, make_ebml_header());
    document.element(0x18538067u, segment_payload);
    return document;
}

Builder make_mutual_seek_cycle() {
    Builder dummy_a = make_seek_head({{0x114D9B74u, 0}});
    Builder dummy_b = make_seek_head({{0x114D9B74u, 0}});

    Builder head_a = make_seek_head({{0x114D9B74u, dummy_a.data.size()}});
    Builder head_b = make_seek_head({{0x114D9B74u, 0}});

    Builder segment_payload;
    segment_payload.append(head_a.data);
    segment_payload.append(head_b.data);

    Builder document;
    document.element(0x1A45DFA3u, make_ebml_header());
    document.element(0x18538067u, segment_payload);
    return document;
}

Builder make_seek_mismatch() {
    Builder seek_head = make_seek_head({{0x1549A966u, 0}});
    Builder segment_payload;
    segment_payload.append(seek_head.data);

    Builder document;
    document.element(0x1A45DFA3u, make_ebml_header());
    document.element(0x18538067u, segment_payload);
    return document;
}

Builder make_seek_out_of_range() {
    Builder seek_entry;
    const std::vector<std::uint8_t> target = id_bytes(0x1549A966u);
    seek_entry.append_id(0x53ABu);
    seek_entry.append_size(target.size());
    seek_entry.append_bytes(target);
    seek_entry.append_uint_fixed(
        0x53ACu, std::numeric_limits<std::uint64_t>::max(), 8);

    Builder seek_element;
    seek_element.element(0x4DBBu, seek_entry);
    Builder head_payload;
    head_payload.append(seek_element.data);
    Builder seek_head;
    seek_head.element(0x114D9B74u, head_payload);

    Builder segment_payload;
    segment_payload.append(seek_head.data);
    Builder document;
    document.element(0x1A45DFA3u, make_ebml_header());
    document.element(0x18538067u, segment_payload);
    return document;
}

Builder make_deep_cluster_document(std::uint32_t layers) {
    Builder inner = make_cluster();
    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        Builder outer;
        outer.element(0x1F43B675u, inner);
        inner = std::move(outer);
    }

    Builder segment_payload;
    segment_payload.append(inner.data);

    Builder document;
    document.element(0x1A45DFA3u, make_ebml_header());
    document.element(0x18538067u, segment_payload);
    return document;
}

void test_valid_skeletons() {
    const Builder plain = make_document_without_seek();
    const Report plain_report =
        ebmlguard::validate(std::span<const std::uint8_t>(plain.data));
    CHECK(plain_report.valid);
    if (!plain_report.valid) {
        std::cerr << "plain failure: " << plain_report.message
                  << " code=" << ebmlguard::error_message(plain_report.code)
                  << " offset=" << plain_report.offset << '\n';
    }
    CHECK(plain_report.stats.element_headers > 10);
    CHECK(plain_report.stats.max_depth >= 3);

    const Builder seek = make_valid_seek_document();
    const Report seek_report =
        ebmlguard::validate(std::span<const std::uint8_t>(seek.data));
    CHECK(seek_report.valid);
    if (!seek_report.valid) {
        std::cerr << "seek failure: " << seek_report.message
                  << " code=" << ebmlguard::error_message(seek_report.code)
                  << " offset=" << seek_report.offset << '\n';
    }
    CHECK(seek_report.stats.seek_heads == 1);
    CHECK(seek_report.stats.seek_entries == 3);
}

void test_zero_vint_and_bounds() {
    const std::vector<std::uint8_t> leading_zero = {0x00u};
    Report report = ebmlguard::validate(leading_zero);
    CHECK_CODE(report, ErrorCode::InvalidVintZero);
    CHECK(report.offset == 0);

    const std::vector<std::uint8_t> zero_size_first = {0xECu, 0x00u};
    report = ebmlguard::validate(zero_size_first);
    CHECK_CODE(report, ErrorCode::InvalidVintZero);
    CHECK(report.offset == 1);

    const std::vector<std::uint8_t> truncated_id = {0x1Au, 0x45u};
    report = ebmlguard::validate(truncated_id);
    CHECK_CODE(report, ErrorCode::TruncatedVint);

    Limits generic_limits;
    generic_limits.profile = Profile::GenericEbml;

    Builder bounded_unknown;
    bounded_unknown.append_id(0x1549A966u);
    bounded_unknown.append_size(2);
    bounded_unknown.append_byte(0xAEu);
    bounded_unknown.append_unknown_size(1);
    report = ebmlguard::validate(
        std::span<const std::uint8_t>(bounded_unknown.data), generic_limits);
    CHECK(report.valid);
    if (!report.valid) {
        std::cerr << "bounded unknown failure: " << report.message << '\n';
    }

    Builder crossing_attempt;
    crossing_attempt.append_id(0x1549A966u);
    crossing_attempt.append_size(3);
    crossing_attempt.append_byte(0xAEu);
    crossing_attempt.append_unknown_size(1);
    crossing_attempt.append_byte(0xE7u);
    report = ebmlguard::validate(
        std::span<const std::uint8_t>(crossing_attempt.data), generic_limits);
    CHECK_CODE(report, ErrorCode::TruncatedVint);
}

void test_unknown_scope_cannot_cross_segment() {
    Builder ebml = make_ebml_header();
    Builder document;
    document.element(0x1A45DFA3u, ebml);

    const std::size_t segment_id_offset = document.data.size();
    document.append_id(0x18538067u);
    document.append_size(5);
    const std::size_t segment_payload_start = document.data.size();
    document.append_bytes({0x1Fu, 0x43u, 0xB6u, 0x75u, 0xFFu});
    document.append_bytes(
        {0xE7u, 0x81u, 0x00u, 0xA3u, 0x88u, 0x81u, 0x00u, 0x00u, 0x00u, 0x10u});

    Report report =
        ebmlguard::validate(std::span<const std::uint8_t>(document.data));
    CHECK(!report.valid);
    CHECK(report.code == ErrorCode::UnexpectedElement ||
          report.code == ErrorCode::TruncatedVint ||
          report.code == ErrorCode::ElementBeyondScope);
    CHECK(report.offset >= segment_payload_start);
    CHECK(segment_id_offset < document.data.size());
}

void test_depth_and_seek_cycles() {
    Limits depth_limits;
    depth_limits.max_depth = 64;
    const Builder deep = make_deep_cluster_document(500);
    Report report = ebmlguard::validate(
        std::span<const std::uint8_t>(deep.data), depth_limits);
    CHECK_CODE(report, ErrorCode::DepthLimitExceeded);
    CHECK(report.depth > 64);

    const Builder self_cycle = make_self_seek_cycle();
    report = ebmlguard::validate(std::span<const std::uint8_t>(self_cycle.data));
    CHECK_CODE(report, ErrorCode::SeekCycle);

    const Builder mutual_cycle = make_mutual_seek_cycle();
    report = ebmlguard::validate(
        std::span<const std::uint8_t>(mutual_cycle.data));
    CHECK_CODE(report, ErrorCode::SeekCycle);

    const Builder mismatch = make_seek_mismatch();
    report = ebmlguard::validate(std::span<const std::uint8_t>(mismatch.data));
    CHECK_CODE(report, ErrorCode::SeekIdMismatch);

    const Builder out_of_range = make_seek_out_of_range();
    report = ebmlguard::validate(
        std::span<const std::uint8_t>(out_of_range.data));
    CHECK_CODE(report, ErrorCode::SeekPositionOutOfRange);
}

void test_concurrent_read_only_calls() {
    const Builder valid = make_valid_seek_document();
    const std::vector<std::uint8_t> zero = {0x00u};

    constexpr int thread_count = 16;
    constexpr int iterations = 100;
    std::atomic<int> accepted{0};
    std::atomic<int> rejected_zero{0};
    std::vector<std::thread> threads;
    threads.reserve(thread_count);

    for (int thread = 0; thread < thread_count; ++thread) {
        threads.emplace_back([&] {
            for (int i = 0; i < iterations; ++i) {
                Report good = ebmlguard::validate(
                    std::span<const std::uint8_t>(valid.data));
                if (good.valid) {
                    accepted.fetch_add(1, std::memory_order_relaxed);
                }
                Report bad = ebmlguard::validate(
                    std::span<const std::uint8_t>(zero));
                if (!bad.valid && bad.code == ErrorCode::InvalidVintZero) {
                    rejected_zero.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    CHECK(accepted.load() == thread_count * iterations);
    CHECK(rejected_zero.load() == thread_count * iterations);
}

void test_mutation_smoke() {
    const Builder base = make_document_without_seek();
    std::mt19937 rng(0xEB51A675u);

    for (int iteration = 0; iteration < 3000; ++iteration) {
        std::vector<std::uint8_t> mutated = base.data;
        const int operations = 1 + static_cast<int>(rng() % 4);
        for (int operation = 0; operation < operations; ++operation) {
            const int choice = static_cast<int>(rng() % 3);
            if (choice == 0 && !mutated.empty()) {
                const std::size_t position = rng() % mutated.size();
                mutated[position] = static_cast<std::uint8_t>(rng() % 256);
            } else if (choice == 1 && !mutated.empty()) {
                mutated.resize(rng() % (mutated.size() + 1));
            } else if (!mutated.empty()) {
                const std::size_t position = rng() % mutated.size();
                mutated.insert(mutated.begin() +
                                   static_cast<std::ptrdiff_t>(position),
                               static_cast<std::uint8_t>(rng() % 256));
            }
        }
        Report report = ebmlguard::validate(
            std::span<const std::uint8_t>(mutated));
        (void)report;
    }
}

} // namespace

int main() {
    test_valid_skeletons();
    test_zero_vint_and_bounds();
    test_unknown_scope_cannot_cross_segment();
    test_depth_and_seek_cycles();
    test_concurrent_read_only_calls();
    test_mutation_smoke();

    std::cout << "ebml_guard tests: " << (g_checks - g_failures) << '/'
              << g_checks << " checks passed\n";
    if (g_failures != 0) {
        std::cerr << g_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
