#include <scsiparse/scsiparse.hpp>

#include <array>
#include <atomic>
#include <cstdio>
#include <random>
#include <thread>
#include <tuple>
#include <vector>

using namespace scsiparse;

namespace {

int g_failures = 0;

void report_fail(const char* expr, const char* file, int line, ParseError e) {
    std::printf("FAIL: %s (%s:%d) error=%d %.*s\n", expr, file, line,
                static_cast<int>(e), static_cast<int>(error_message(e).size()),
                error_message(e).data());
    ++g_failures;
}

std::array<std::byte, 260> zero_frame() {
    return {};
}

} // namespace

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__);     \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

#define CHECK_ERR(result, expected)                                           \
    do {                                                                      \
        if (!((result).second.error == (expected))) {                         \
            report_fail(#result " -> " #expected, __FILE__, __LINE__,         \
                        (result).second.error);                               \
        }                                                                     \
    } while (0)

namespace {

void test_group_mapping() {
    auto f = zero_frame();

    f[0] = std::byte{0x00};
    auto r6 = parse_cdb(std::span<const std::byte>{f}.first(6));
    CHECK_ERR(r6, ParseError::ok);
    CHECK(r6.first.size() == 6);
    CHECK(r6.first.group_code() == 0);

    f[0] = std::byte{0x28};
    auto r10 = parse_cdb(std::span<const std::byte>{f}.first(10));
    CHECK_ERR(r10, ParseError::ok);
    CHECK(r10.first.size() == 10);
    CHECK(r10.first.group_code() == 1);

    f[0] = std::byte{0xA8};
    auto r12 = parse_cdb(std::span<const std::byte>{f}.first(12));
    CHECK_ERR(r12, ParseError::ok);
    CHECK(r12.first.size() == 12);
    CHECK(r12.first.group_code() == 5);

    f[0] = std::byte{0x88};
    auto r16 = parse_cdb(std::span<const std::byte>{f}.first(16));
    CHECK_ERR(r16, ParseError::ok);
    CHECK(r16.first.size() == 16);
    CHECK(r16.first.group_code() == 4);

    f[0] = std::byte{0x7F};
    f[1] = std::byte{0x00};
    f[2] = std::byte{0x0F};
    f[7] = std::byte{24};
    auto r32 = parse_cdb(std::span<const std::byte>{f}.first(32));
    CHECK_ERR(r32, ParseError::ok);
    CHECK(r32.first.size() == 32);
    CHECK(r32.first.service_action() == 0x000F);
    CHECK(*r32.first.additional_cdb_length() == 24);

    for (std::uint8_t op : {std::uint8_t{0x40}, std::uint8_t{0xC0},
                            std::uint8_t{0xE0}}) {
        f[0] = std::byte{op};
        auto rr = parse_cdb(std::span<const std::byte>{f}.first(16));
        CHECK_ERR(rr, ParseError::bad_group_mapping);
    }

    f[0] = std::byte{0x60};
    auto rv = parse_cdb(std::span<const std::byte>{f}.first(16));
    CHECK_ERR(rv, ParseError::reserved_opcode);

    f[0] = std::byte{0x28};
    auto rt = parse_cdb(std::span<const std::byte>{f}.first(7));
    CHECK_ERR(rt, ParseError::truncated);

    auto re = parse_cdb(std::span<const std::byte>{});
    CHECK_ERR(re, ParseError::empty_frame);

    f[0] = std::byte{0x00};
    CdbParseConfig exact{true, 252};
    auto rx = parse_cdb(std::span<const std::byte>{f}.first(10), exact);
    CHECK_ERR(rx, ParseError::exact_size_mismatch);
    auto ro = parse_cdb(std::span<const std::byte>{f}.first(10));
    CHECK_ERR(ro, ParseError::ok);
    CHECK(ro.first.size() == 6);
}

void test_variable_cdb() {
    auto f = zero_frame();
    f[0] = std::byte{0x7F};

    f[7] = std::byte{0};
    auto r0 = parse_cdb(std::span<const std::byte>{f}.first(8));
    CHECK_ERR(r0, ParseError::ok);
    CHECK(r0.first.size() == 8);

    for (unsigned bad : {1u, 2u, 3u, 5u, 250u}) {
        f[7] = std::byte{static_cast<unsigned char>(bad)};
        auto rb = parse_cdb(std::span<const std::byte>{f});
        CHECK_ERR(rb, ParseError::bad_additional_alignment);
    }

    f[7] = std::byte{32};
    auto ro = parse_cdb(std::span<const std::byte>{f}.first(20));
    CHECK_ERR(ro, ParseError::truncated);

    auto rh = parse_cdb(std::span<const std::byte>{f}.first(7));
    CHECK_ERR(rh, ParseError::truncated);

    f[7] = std::byte{252};
    auto rc = parse_cdb(std::span<const std::byte>{f}.first(260));
    CHECK_ERR(rc, ParseError::ok);
    CHECK(rc.first.size() == 260);

    CdbParseConfig lowered{false, 16};
    f[7] = std::byte{32};
    auto rl = parse_cdb(std::span<const std::byte>{f}.first(260), lowered);
    CHECK_ERR(rl, ParseError::additional_length_overflow);
}

} // namespace

namespace {

std::array<std::byte, 252> fixed_sense_frame(std::uint8_t response,
                                             std::uint8_t additional,
                                             std::uint8_t key = 0x05) {
    std::array<std::byte, 252> f{};
    f[0] = std::byte{response};
    f[2] = std::byte{key};
    f[6] = std::byte{0x2A};
    f[7] = std::byte{additional};
    f[12] = std::byte{0x27};
    f[13] = std::byte{0x00};
    return f;
}

void test_fixed_sense() {
    auto f = fixed_sense_frame(0x70, 20);
    auto r = parse_sense(std::span<const std::byte>{f}.first(28));
    CHECK_ERR(r, ParseError::ok);
    CHECK(r.first.is_fixed());
    CHECK(r.first.sense_key() == 0x05);
    CHECK(*r.first.information() == 42u);
    CHECK(*r.first.additional_sense_code() == 0x27);
    CHECK(*r.first.additional_sense_code_qualifier() == 0x00);
    CHECK(r.first.declared_additional_length() == 20);
    CHECK(r.first.descriptor_count() == 0);

    auto f1 = fixed_sense_frame(0xF1, 10);
    auto r1 = parse_sense(std::span<const std::byte>{f1}.first(18));
    CHECK_ERR(r1, ParseError::ok);
    CHECK(r1.first.response_code() == 0xF1);
    CHECK(r1.first.valid_bit());

    auto f2 = fixed_sense_frame(0x60, 10);
    auto r2 = parse_sense(std::span<const std::byte>{f2}.first(18));
    CHECK_ERR(r2, ParseError::unsupported_response_code);

    auto r3 = parse_sense(std::span<const std::byte>{f}.first(4));
    CHECK_ERR(r3, ParseError::truncated);

    auto f4 = fixed_sense_frame(0x70, 50);
    auto r4 = parse_sense(std::span<const std::byte>{f4}.first(20));
    CHECK_ERR(r4, ParseError::truncated);
    SenseParseConfig lenient{false, 244, 8};
    auto r4b = parse_sense(std::span<const std::byte>{f4}.first(20), lenient);
    CHECK_ERR(r4b, ParseError::ok);
    CHECK(r4b.first.size() == 20);

    auto f5 = fixed_sense_frame(0x70, 248);
    auto r5 = parse_sense(std::span<const std::byte>{f5}.first(252));
    CHECK_ERR(r5, ParseError::additional_length_overflow);
}

std::vector<std::byte> descriptor_frame(
    std::uint8_t response,
    std::initializer_list<
        std::tuple<std::uint8_t, std::vector<std::byte>>> descriptors) {
    std::vector<std::byte> f(8, std::byte{0});
    f[0] = std::byte{response};
    f[1] = std::byte{0x03};
    for (const auto& [type, payload] : descriptors) {
        f.push_back(std::byte{type});
        f.push_back(std::byte{static_cast<unsigned char>(payload.size())});
        f.insert(f.end(), payload.begin(), payload.end());
    }
    const std::uint16_t additional =
        static_cast<std::uint16_t>(f.size() - 8u);
    f[6] = std::byte{static_cast<unsigned char>((additional >> 8) & 0xFF)};
    f[7] = std::byte{static_cast<unsigned char>(additional & 0xFF)};
    return f;
}

bool container_type_0x80(std::uint8_t type) noexcept {
    return type == 0x80;
}

void test_descriptor_sense() {
    std::vector<std::byte> p1{std::byte{0xAB}, std::byte{0xCD}};
    std::vector<std::byte> p2{std::byte{0x01}, std::byte{0x02},
                              std::byte{0x03}};
    auto f = descriptor_frame(0x72, {{0x01, p1}, {0x05, p2}});
    auto r = parse_sense(f);
    CHECK_ERR(r, ParseError::ok);
    CHECK(r.first.is_descriptor());
    CHECK(r.first.descriptor_count() == 2);
    CHECK(r.first.declared_additional_length() == f.size() - 8u);

    std::vector<DescriptorNode> seen;
    auto walk = walk_descriptors(
        r.first, [&](const DescriptorNode& n) { seen.push_back(n); });
    CHECK(walk.ok());
    CHECK(seen.size() == 2);
    CHECK(seen[0].type == 0x01 && seen[0].length == 2);
    CHECK(seen[0].payload.size() == 2 && seen[0].depth == 0);
    CHECK(seen[1].type == 0x05 && seen[1].length == 3);

    auto bad = f;
    bad[9] = std::byte{200};
    auto rb = parse_sense(bad);
    CHECK_ERR(rb, ParseError::descriptor_length_mismatch);

    auto trunc = f;
    trunc.push_back(std::byte{0x09});
    trunc[6] = std::byte{0x00};
    trunc[7] = std::byte{static_cast<unsigned char>(f.size() - 8u + 1u)};
    auto rt = parse_sense(trunc);
    CHECK_ERR(rt, ParseError::descriptor_truncated);

    auto over = f;
    over[7] = std::byte{0xFF};
    auto ro = parse_sense(over);
    CHECK_ERR(ro, ParseError::truncated);
    SenseParseConfig lenient{false, 244, 8};
    auto rol = parse_sense(over, lenient);
    CHECK_ERR(rol, ParseError::ok);

    auto fixed = fixed_sense_frame(0x70, 10);
    auto rf = parse_sense(std::span<const std::byte>{fixed}.first(18));
    auto wf = walk_descriptors(rf.first, [](const DescriptorNode&) {});
    CHECK(wf.error == ParseError::not_descriptor_format);
}

void test_nested_descriptors() {
    std::vector<std::byte> outer_payload{
        std::byte{0x01}, std::byte{0x02}, // inner descriptor type 0x01, len 2
        std::byte{0xAA}, std::byte{0xBB}};
    auto f = descriptor_frame(0x72, {{0x80, outer_payload}});

    auto r = parse_sense(f);
    CHECK_ERR(r, ParseError::ok);
    CHECK(r.first.descriptor_count() == 1);

    std::vector<DescriptorNode> nodes;
    auto walk = walk_descriptors(
        r.first, [&](const DescriptorNode& n) { nodes.push_back(n); },
        container_type_0x80);
    CHECK(walk.ok());
    CHECK(nodes.size() == 2);
    CHECK(nodes[0].type == 0x80 && nodes[0].depth == 0);
    CHECK(nodes[1].type == 0x01 && nodes[1].depth == 1);
    CHECK(nodes[1].length == 2);

    // Frame layout: 8-byte header, [80 04] outer header at 8..9,
    // inner descriptor [01 02 AA BB] at 10..13.
    auto bad = f;
    bad[11] = std::byte{99}; // inflate inner descriptor length
    auto rb = parse_sense(bad);
    CHECK_ERR(rb, ParseError::ok);
    auto wb = walk_descriptors(
        rb.first, [](const DescriptorNode&) {}, container_type_0x80);
    CHECK(wb.error == ParseError::descriptor_length_mismatch ||
          wb.error == ParseError::descriptor_truncated);

    // Each 0x80 container wraps one more 0x80 container (4-byte payload),
    // producing a true nested chain of 12 levels.
    std::vector<std::byte> inner_payload{
        std::byte{0x01}, std::byte{0x02},
        std::byte{0xAA}, std::byte{0xBB}}; // leaf: type 1, len 2
    std::vector<std::byte> chain;
    chain.push_back(std::byte{0x01});
    chain.push_back(std::byte{0x02});
    chain.insert(chain.end(), inner_payload.begin(), inner_payload.end());
    for (int level = 0; level < 12; ++level) {
        std::vector<std::byte> wrapped;
        wrapped.push_back(std::byte{0x80});
        wrapped.push_back(
            std::byte{static_cast<unsigned char>(chain.size())});
        wrapped.insert(wrapped.end(), chain.begin(), chain.end());
        chain.swap(wrapped);
    }
    std::vector<std::byte> deep(8, std::byte{0});
    deep[0] = std::byte{0x72};
    deep.insert(deep.end(), chain.begin(), chain.end());
    const std::uint16_t dl =
        static_cast<std::uint16_t>(deep.size() - 8u);
    deep[6] = std::byte{static_cast<unsigned char>((dl >> 8) & 0xFF)};
    deep[7] = std::byte{static_cast<unsigned char>(dl & 0xFF)};
    auto rd = parse_sense(deep);
    CHECK_ERR(rd, ParseError::ok);
    SenseParseConfig shallow{true, 244, 2};
    auto wd = walk_descriptors(
        rd.first, [](const DescriptorNode&) {}, container_type_0x80,
        shallow);
    CHECK(wd.error == ParseError::recursion_exceeded);
}

} // namespace

namespace {

void test_fuzz() {
    std::mt19937 rng(0xC0FFEEu);
    std::uniform_int_distribution<int> size_dist(1, 260);
    std::uniform_int_distribution<int> byte_dist(0, 255);

    std::array<std::byte, 260> frame{};
    for (int iteration = 0; iteration < 200000; ++iteration) {
        const int size = size_dist(rng);
        for (int i = 0; i < size; ++i) {
            frame[static_cast<std::size_t>(i)] =
                std::byte{static_cast<unsigned char>(byte_dist(rng))};
        }
        const auto in = std::span<const std::byte>{frame}.first(
            static_cast<std::size_t>(size));
        auto cdb = parse_cdb(in);
        if (cdb.second.ok()) {
            CHECK(cdb.first.size() <= static_cast<std::size_t>(size));
            CHECK(cdb.first.bytes().data() == frame.data());
            CHECK(!cdb.first.byte_at(cdb.first.size() + 5).has_value());
        }
        auto sense = parse_sense(in);
        if (sense.second.ok()) {
            CHECK(sense.first.size() <= static_cast<std::size_t>(size));
            std::vector<DescriptorNode> nodes;
            (void)walk_descriptors(
                sense.first,
                [&](const DescriptorNode& n) { nodes.push_back(n); });
            for (const auto& n : nodes) {
                CHECK(n.offset + n.length + 2u <=
                      static_cast<std::size_t>(size));
            }
        }
    }
}

void test_concurrency() {
    constexpr int kThreads = 8;
    constexpr int kIterations = 50000;
    std::atomic<int> successes{0};

    auto worker = [&](unsigned seed) {
        std::mt19937 rng(seed);
        std::uniform_int_distribution<int> size_dist(1, 260);
        std::uniform_int_distribution<int> byte_dist(0, 255);
        std::array<std::byte, 260> frame{};
        int local = 0;
        for (int i = 0; i < kIterations; ++i) {
            const int size = size_dist(rng);
            for (int j = 0; j < size; ++j) {
                frame[static_cast<std::size_t>(j)] =
                    std::byte{static_cast<unsigned char>(byte_dist(rng))};
            }
            const auto in = std::span<const std::byte>{frame}.first(
                static_cast<std::size_t>(size));
            if (parse_cdb(in).second.ok()) {
                ++local;
            }
            if (parse_sense(in).second.ok()) {
                ++local;
            }
        }
        successes += local;
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back(worker, 1234u + static_cast<unsigned>(t));
    }
    for (auto& th : threads) {
        th.join();
    }
    CHECK(successes.load() > 0);
}

constexpr std::array<std::byte, 32> k_cdb32 = [] {
    std::array<std::byte, 32> a{};
    a[0] = std::byte{0x7F};
    a[7] = std::byte{24};
    return a;
}();

constexpr std::array<std::byte, 18> k_sense = [] {
    std::array<std::byte, 18> a{};
    a[0] = std::byte{0x70};
    a[2] = std::byte{0x06};
    a[7] = std::byte{10};
    a[12] = std::byte{0x29};
    a[13] = std::byte{0x00};
    return a;
}();

constexpr auto k_cdb_result = parse_cdb(std::span<const std::byte>{k_cdb32});
static_assert(k_cdb_result.second.ok(),
              "variable CDB must validate at compile time");
static_assert(k_cdb_result.first.size() == 32);
static_assert(*k_cdb_result.first.additional_cdb_length() == 24);

constexpr auto k_sense_result =
    parse_sense(std::span<const std::byte>{k_sense});
static_assert(k_sense_result.second.ok(),
              "fixed sense must validate at compile time");
static_assert(k_sense_result.first.sense_key() == 0x06);
static_assert(*k_sense_result.first.additional_sense_code() == 0x29);

} // namespace

int main() {
    test_group_mapping();
    test_variable_cdb();
    test_fixed_sense();
    test_descriptor_sense();
    test_nested_descriptors();
    test_fuzz();
    test_concurrency();

    if (g_failures == 0) {
        std::printf("all scsiparse tests passed\n");
        return 0;
    }
    std::printf("%d test failure(s)\n", g_failures);
    return 1;
}
