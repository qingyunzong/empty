#include "evtx_fixture.hpp"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        std::cerr << "CHECK failed: " << expression << " at " << file << ':'
                  << line << '\n';
        ++g_failures;
    }
}

#define CHECK(condition) \
    check((condition), #condition, __FILE__, __LINE__)

bool has_code(const evtx_guard::VerificationReport& report,
              evtx_guard::Code code) {
    for (const evtx_guard::Issue& issue : report.issues) {
        if (issue.code == code) {
            return true;
        }
    }
    return false;
}

void print_report(const evtx_guard::VerificationReport& report) {
    std::cerr << "report ok=" << report.ok << " errors=" << report.errors
              << " warnings=" << report.warnings << " chunks="
              << report.chunk_count
              << " records=" << report.records << '\n';
    for (const evtx_guard::Issue& issue : report.issues) {
        std::cerr << "  " << evtx_guard::code_name(issue.code)
                  << " offset=0x" << std::hex << issue.file_offset
                  << std::dec << " chunk=" << issue.chunk_index
                  << " record=" << issue.record_index << " "
                  << issue.message << '\n';
    }
}

class CountingListener : public evtx_guard::VerificationListener {
public:
    void on_issue(const evtx_guard::Issue&) override { ++issues; }
    void on_chunk(const evtx_guard::ChunkReport&) override { ++chunks; }
    void on_record(const evtx_guard::RecordReport&) override { ++records; }

    std::atomic<std::uint64_t> issues{0};
    std::atomic<std::uint64_t> chunks{0};
    std::atomic<std::uint64_t> records{0};
};

void test_crc32_vectors() {
    const std::string known = "123456789";
    const auto known_span = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(known.data()), known.size());
    CHECK(evtx_guard::Crc32::compute({}) == 0x00000000U);
    CHECK(evtx_guard::Crc32::compute(known_span) == 0xCBF43926U);

    std::vector<std::byte> patterned(100000);
    for (std::size_t i = 0; i < patterned.size(); ++i) {
        patterned[i] = static_cast<std::byte>((i * 31U + 7U) & 0xFFU);
    }
    CHECK(evtx_guard::Crc32::compute(patterned) == 0x92858800U);
}

void test_valid_fixture_and_listener() {
    evtx_guard_test::EvtxFileBuilder file =
        evtx_guard_test::make_valid_fixture(3);
    evtx_guard::Options options;
    CountingListener listener;

    const evtx_guard::VerificationReport report =
        evtx_guard::verify_buffer(file.span(), options, &listener);
    if (!report.ok) {
        print_report(report);
    }
    CHECK(report.ok);
    CHECK(report.errors == 0);
    CHECK(report.warnings == 0);
    CHECK(report.chunk_count == 1);
    CHECK(report.records == 3);
    CHECK(report.binxml_fragments == 3);
    CHECK(report.template_references == 3);
    CHECK(report.template_nodes_visited == 1);
    CHECK(report.file_header.magic_valid);
    CHECK(report.file_header.crc_valid);
    CHECK(listener.chunks.load() == 1);
    CHECK(listener.records.load() == 3);
    CHECK(listener.issues.load() == 0);
}

void test_file_header_crc_mismatch() {
    evtx_guard_test::EvtxFileBuilder file =
        evtx_guard_test::make_valid_fixture(1);
    evtx_guard_test::raw_bytes(file.bytes())[evtx_guard::kFileChecksumOffset] ^=
        0xFFU;

    const auto report = evtx_guard::verify_buffer(file.span());
    CHECK(!report.ok);
    CHECK(has_code(report, evtx_guard::Code::FileHeaderCrcMismatch));
}

void test_chunk_header_crc_mismatch() {
    evtx_guard_test::EvtxFileBuilder file =
        evtx_guard_test::make_valid_fixture(1);
    const std::uint64_t offset =
        evtx_guard_test::EvtxFileBuilder::chunk_file_offset(0) + 100;
    evtx_guard_test::raw_bytes(file.bytes())[offset] ^= 0x01U;

    const auto report = evtx_guard::verify_buffer(file.span());
    CHECK(!report.ok);
    CHECK(has_code(report, evtx_guard::Code::ChunkHeaderCrcMismatch));
}

void test_chunk_data_crc_mismatch() {
    evtx_guard_test::EvtxFileBuilder file =
        evtx_guard_test::make_valid_fixture(1);
    const std::uint64_t offset =
        evtx_guard_test::EvtxFileBuilder::chunk_file_offset(0) + 0x22AU;
    evtx_guard_test::raw_bytes(file.bytes())[offset] = 0x01U;

    const auto report = evtx_guard::verify_buffer(file.span());
    CHECK(!report.ok);
    CHECK(has_code(report, evtx_guard::Code::ChunkDataCrcMismatch));
    CHECK(has_code(report, evtx_guard::Code::ChunkHeaderCrcMismatch) == false);
}

void test_record_length_contradiction() {
    using namespace evtx_guard_test;
    ChunkBuilder chunk;
    constexpr std::uint32_t template_offset = 0x1000U;
    chunk.add_template(template_offset, 1001U, chunk.template_skeleton({}));
    const std::uint32_t record_start =
        chunk.add_record(chunk.instance_payload(template_offset), 1001ULL);
    chunk.finalize();

    const std::uint32_t head_size =
        evtx_guard::load_le32(chunk.bytes().data() + record_start + 4);
    const std::uint32_t tail_offset = record_start + head_size - 4;
    put_u32(chunk.bytes(), tail_offset, head_size + 1U);
    chunk.finalize();

    EvtxFileBuilder file(1);
    file.write_chunk_bytes(0, chunk.bytes());
    file.write_file_header();

    const auto report = evtx_guard::verify_buffer(file.span());
    CHECK(!report.ok);
    CHECK(has_code(report, evtx_guard::Code::RecordLengthMismatch));
    CHECK(has_code(report, evtx_guard::Code::ChunkHeaderCrcMismatch) == false);
    CHECK(has_code(report, evtx_guard::Code::ChunkDataCrcMismatch) == false);
}

void test_binxml_out_of_range() {
    using namespace evtx_guard_test;
    ChunkBuilder chunk;
    chunk.add_record(chunk.instance_payload(0xFFFFFFF0U, 1U), 1001ULL);
    chunk.finalize();

    EvtxFileBuilder file(1);
    file.write_chunk_bytes(0, chunk.bytes());
    file.write_file_header();

    const auto report = evtx_guard::verify_buffer(file.span());
    CHECK(!report.ok);
    CHECK(has_code(report, evtx_guard::Code::BinxmlOffsetOutOfRange));
}

void test_binxml_cycle() {
    using namespace evtx_guard_test;
    ChunkBuilder chunk;
    constexpr std::uint32_t node_a = 0x1000U;
    constexpr std::uint32_t node_b = 0x1200U;
    chunk.add_template(node_a, 1U, chunk.template_skeleton({node_b}, 1U));
    chunk.add_template(node_b, 2U, chunk.template_skeleton({node_a}, 2U));
    chunk.set_template_table_entry(0, node_a);
    chunk.add_record(chunk.instance_payload(node_a, 1U), 1001ULL);
    chunk.finalize();

    EvtxFileBuilder file(1);
    file.write_chunk_bytes(0, chunk.bytes());
    file.write_file_header();

    const auto report = evtx_guard::verify_buffer(file.span());
    if (!has_code(report, evtx_guard::Code::BinxmlCycleDetected)) {
        print_report(report);
    }
    CHECK(!report.ok);
    CHECK(has_code(report, evtx_guard::Code::BinxmlCycleDetected));
}

void test_binxml_depth_limit() {
    using namespace evtx_guard_test;
    evtx_guard::Options options;
    options.max_binxml_depth = 4;

    ChunkBuilder chunk;
    constexpr std::uint32_t node_count = 8;
    std::vector<std::uint32_t> nodes(node_count);
    for (std::uint32_t i = 0; i < node_count; ++i) {
        nodes[i] = 0x1000U + i * 0x100U;
    }
    for (std::uint32_t i = 0; i < node_count; ++i) {
        const std::vector<std::uint32_t> children =
            i + 1 < node_count ? std::vector<std::uint32_t>{nodes[i + 1]}
                               : std::vector<std::uint32_t>{};
        chunk.add_template(nodes[i], i + 1U,
                           chunk.template_skeleton(children, i + 1U));
    }
    chunk.add_record(chunk.instance_payload(nodes[0], 1U), 1001ULL);
    chunk.finalize();

    EvtxFileBuilder file(1);
    file.write_chunk_bytes(0, chunk.bytes());
    file.write_file_header();

    const auto report = evtx_guard::verify_buffer(file.span(), options);
    CHECK(!report.ok);
    CHECK(has_code(report, evtx_guard::Code::BinxmlDepthExceeded));
}

void test_backward_template_offset_accepted() {
    using namespace evtx_guard_test;
    ChunkBuilder chunk;
    constexpr std::uint32_t root = 0x2000U;
    constexpr std::uint32_t earlier_child = 0x1000U;
    chunk.add_template(earlier_child, 2U, chunk.template_skeleton({}));
    chunk.add_template(root, 1U,
                       chunk.template_skeleton({earlier_child}, 1U));
    chunk.add_record(chunk.instance_payload(root, 1U), 1001ULL);
    chunk.finalize();

    EvtxFileBuilder file(1);
    file.write_chunk_bytes(0, chunk.bytes());
    file.write_file_header();

    const auto report = evtx_guard::verify_buffer(file.span());
    if (!report.ok) {
        print_report(report);
    }
    CHECK(report.ok);
    CHECK(report.template_nodes_visited == 2);
}

void test_template_table_offset_bounds() {
    using namespace evtx_guard_test;
    ChunkBuilder chunk;
    constexpr std::uint32_t template_offset = 0x1000U;
    chunk.add_template(template_offset, 1U, chunk.template_skeleton({}));
    chunk.set_template_table_entry(0, template_offset);
    chunk.add_record(chunk.instance_payload(template_offset, 1U), 1001ULL);
    chunk.finalize();

    put_u32(chunk.bytes(), evtx_guard::kChunkTemplateTableOffset,
            0xABCDEF00U);
    chunk.finalize();

    EvtxFileBuilder file(1);
    file.write_chunk_bytes(0, chunk.bytes());
    file.write_file_header();

    const auto report = evtx_guard::verify_buffer(file.span());
    CHECK(!report.ok);
    CHECK(has_code(report, evtx_guard::Code::BinxmlOffsetOutOfRange));
}

void test_short_input_and_empty_file() {
    const evtx_guard_test::Bytes short_input(100, std::byte{0});
    const auto short_report = evtx_guard::verify_buffer(short_input);
    CHECK(!short_report.ok);
    CHECK(has_code(short_report, evtx_guard::Code::InputTooShort));

    evtx_guard_test::EvtxFileBuilder empty_file(0);
    const auto empty_report = evtx_guard::verify_buffer(empty_file.span());
    CHECK(empty_report.ok);
    CHECK(empty_report.chunk_count == 0);
}

void test_concurrent_calls() {
    evtx_guard_test::EvtxFileBuilder file =
        evtx_guard_test::make_valid_fixture(50);
    constexpr int thread_count = 8;
    constexpr int iterations = 25;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;

    for (int thread = 0; thread < thread_count; ++thread) {
        threads.emplace_back([&] {
            evtx_guard::Options options;
            for (int iteration = 0; iteration < iterations; ++iteration) {
                const auto report = evtx_guard::verify_buffer(file.span(),
                                                               options);
                if (!report.ok || report.errors != 0) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(failures.load() == 0);
}

void test_file_api() {
    const evtx_guard_test::EvtxFileBuilder file =
        evtx_guard_test::make_valid_multi_chunk_fixture(2, 3);
    const std::filesystem::path path =
        std::filesystem::current_path() / "evtx_guard_test_fixture.evtx";
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(file.bytes().data()),
                     static_cast<std::streamsize>(file.bytes().size()));
    }

    const auto report = evtx_guard::verify_file(path);
    if (!report.ok) {
        print_report(report);
    }
    CHECK(report.ok);
    CHECK(report.chunk_count == 2);
    CHECK(report.records == 6);
    std::error_code error;
    std::filesystem::remove(path, error);
}

void test_random_mutation_smoke() {
    evtx_guard_test::EvtxFileBuilder base =
        evtx_guard_test::make_valid_multi_chunk_fixture(2, 8);

    for (std::uint32_t iteration = 0; iteration < 500; ++iteration) {
        evtx_guard_test::Bytes mutated = base.bytes();
        std::mt19937 rng(0x5EED0000U + iteration * 2654435761U);
        const int mutation_count = 1 + static_cast<int>(rng() % 16U);
        for (int mutation = 0; mutation < mutation_count; ++mutation) {
            const std::size_t position = rng() % mutated.size();
            evtx_guard_test::raw_bytes(mutated)[position] ^=
                static_cast<unsigned char>(1U << (rng() % 8U));
        }

        evtx_guard::Options options;
        options.max_issues = 32;
        const evtx_guard::VerificationReport report =
            evtx_guard::verify_buffer(mutated, options);
        CHECK(report.issues.size() <= options.max_issues);
        CHECK(report.chunk_count <= 2);
    }
}

} // namespace

int main() {
    test_crc32_vectors();
    test_valid_fixture_and_listener();
    test_file_header_crc_mismatch();
    test_chunk_header_crc_mismatch();
    test_chunk_data_crc_mismatch();
    test_record_length_contradiction();
    test_binxml_out_of_range();
    test_binxml_cycle();
    test_binxml_depth_limit();
    test_backward_template_offset_accepted();
    test_template_table_offset_bounds();
    test_short_input_and_empty_file();
    test_concurrent_calls();
    test_file_api();
    test_random_mutation_smoke();

    if (g_failures == 0) {
        std::cout << "All evtx_guard tests passed\n";
        return 0;
    }
    std::cerr << g_failures << " test checks failed\n";
    return 1;
}
