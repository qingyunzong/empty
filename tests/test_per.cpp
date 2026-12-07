// Comprehensive tests for the zero-dependency C++17 ASN.1 PER kernel.
// Self-contained: a tiny assertion runner, no third-party test framework.
//
// Golden byte vectors below were cross-checked against ITU-T X.691 wire
// rules and the asn1c PER skeletons (uper_support.c / constr_SEQUENCE_uper.c).

#include "per/hex.hpp"
#include "per/per.hpp"

#include <cstdint>
#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

void reportFailure(const char* file, int line, const std::string& message) {
    ++g_failures;
    std::cout << "  FAIL " << file << ":" << line << " " << message << "\n";
}

#define CHECK(condition)                                                            \
    do {                                                                            \
        if (condition) { ++g_checks; }                                              \
        else { reportFailure(__FILE__, __LINE__, "CHECK failed: " #condition); }   \
    } while (0)

#define CHECK_EQ(actual, expected)                                                  \
    do {                                                                            \
        auto&& actual_value = (actual);                                              \
        auto&& expected_value = (expected);                                          \
        if (actual_value == expected_value) { ++g_checks; }                         \
        else {                                                                      \
            reportFailure(__FILE__, __LINE__,                                      \
                          std::string("CHECK_EQ failed: ") + #actual " != " #expected); \
        }                                                                           \
    } while (0)

void checkHex(const char* file, int line, const std::vector<uint8_t>& actual,
              const std::string& expected_hex) {
    const std::vector<uint8_t> expected = per::parseHex(expected_hex);
    if (actual == expected) {
        ++g_checks;
    } else {
        reportFailure(file, line,
                      "hex mismatch\n    expected: " + per::toHex(expected) +
                      "\n    actual:   " + per::toHex(actual));
    }
}

#define CHECK_HEX(actual, expected_hex) \
    checkHex(__FILE__, __LINE__, (actual), (expected_hex))

template <typename Fn>
bool throwsPerError(Fn fn) {
    try {
        fn();
    } catch (const per::PerError&) {
        return true;
    } catch (const std::exception& ex) {
        std::cout << "    (threw non-PER exception: " << ex.what() << ")\n";
        return false;
    }
    return false;
}

#define CHECK_THROWS_PER(expr)                                                      \
    do {                                                                            \
        if (throwsPerError([&]() { expr; })) { ++g_checks; }                        \
        else { reportFailure(__FILE__, __LINE__, "expected per::PerError: " #expr); } \
    } while (0)

std::vector<uint8_t> encodePrimitive(per::Mode mode,
                                     const std::function<void(per::BitWriter&)>& fn) {
    (void)mode;  // The lambda selects the mode explicitly.
    per::BitWriter writer;
    fn(writer);
    return writer.finish();
}

// Owns parsed hex bytes together with a reader over them, so one-line test
// snippets do not bind the non-owning BitReader reference to a destroyed
// parseHex temporary.
struct HexReader {
    std::vector<uint8_t> bytes;
    per::BitReader reader;
    explicit HexReader(const std::string& hex)
        : bytes(per::parseHex(hex)), reader(bytes) {}
};

// Deterministic small LCG for property round-trips.
struct Lcg {
    uint64_t state = 0x123456789abcdef0ULL;
    uint64_t next() {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return state;
    }
};

void testBitBufferOrdering() {
    std::cout << "[test] bit buffer MSB ordering and straddling\n";
    {
        per::BitWriter writer;
        writer.writeBit(true);          // 1
        writer.writeBits(0x02, 8);      // 00000010, starts at bit offset 1
        CHECK_HEX(writer.finish(), "81 00");

        HexReader input("81 00");
        per::BitReader& reader = input.reader;
        CHECK_EQ(reader.readBit(), true);
        CHECK_EQ(reader.readBits(8), uint64_t(2));
        // 9 significant bits were written; the remaining 7 bits are the
        // zero padding that finishes the final octet.
        CHECK_EQ(reader.remainingBits(), std::size_t(7));
        reader.checkZeroPaddingToEnd();
    }
    {
        per::BitWriter writer;
        writer.writeBits(0b101, 3);
        writer.alignToOctet();
        CHECK_HEX(writer.finish(), "A0");  // 101 + 5 zero padding
    }
    {
        per::BitWriter writer;
        writer.writeBits(0xFF, 8);
        writer.alignToOctet();  // no-op
        writer.writeBits(0x01, 8);
        CHECK_HEX(writer.finish(), "FF 01");
    }
}

void testConstrainedIntegers() {
    std::cout << "[test] constrained integers (rule 1, both modes)\n";

    // R == 1 encodes zero bits.
    for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
        per::BitWriter writer;
        per::writeConstrainedInteger(writer, mode, -5, -5, -5);
        CHECK(writer.finish().empty());

        HexReader empty_input("");
        per::BitReader& reader = empty_input.reader;
        CHECK_EQ(per::readConstrainedInteger(reader, mode, 42, 42), int64_t(42));
    }

    // UNALIGNED always uses ceil(log2 R) minimal bits.
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, 10, 0, 15);
    }), "A0");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, 15, 0, 15);
    }), "F0");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, 254, 0, 254);
    }), "FE");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, 255, 0, 255);
    }), "FF");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, 65535, 0, 65535);
    }), "FF FF");
    // R = 65537 -> 17 bits.
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, 65536, 0, 65536);
    }), "80 00 00");
    // Negative lower bound is handled via the non-negative offset.
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, -128, -128, 127);
    }), "00");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, 127, -128, 127);
    }), "FF");
    // 32-bit range in unaligned uses exactly 32 bits.
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Unaligned, 0xFFFFFFFFLL, 0, 0xFFFFFFFFLL);
    }), "FF FF FF FF");

    // ALIGNED boundary rules.
    // R <= 255 uses the minimal bit width and is not byte-aligned.
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 10, 0, 15);
    }), "A0");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 254, 0, 254);
    }), "FE");
    // R == 256 aligns and writes one octet.
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 0, 0, 255);
    }), "00");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 255, 0, 255);
    }), "FF");
    // Alignment happens before the octet when preceded by bit fields.
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        w.writeBit(true);
        per::writeConstrainedInteger(w, per::Mode::Aligned, 0, 0, 255);
    }), "80 00");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        w.writeBit(true);
        per::writeConstrainedInteger(w, per::Mode::Aligned, 255, 0, 255);
    }), "80 FF");
    // 257 <= R <= 65536 aligns and writes two big-endian octets.
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 0, 0, 256);
    }), "00 00");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 256, 0, 256);
    }), "01 00");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 65535, 0, 65535);
    }), "FF FF");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        w.writeBit(true);
        per::writeConstrainedInteger(w, per::Mode::Aligned, 1000, 0, 65535);
    }), "80 03 E8");
    // R > 65536: length determinant, align, minimal big-endian integer.
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 0, 0, 65536);
    }), "01 00");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 65536, 0, 65536);
    }), "03 01 00 00");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeConstrainedInteger(w, per::Mode::Aligned, 0xFFFFFFFFLL, 0, 0xFFFFFFFFLL);
    }), "04 FF FF FF FF");

    // Out-of-range values are rejected at encode time.
    CHECK_THROWS_PER({
        per::BitWriter w;
        per::writeConstrainedInteger(w, per::Mode::Aligned, 16, 0, 15);
    });

    // Malformed decoded offset outside the constraint range is rejected.
    {
        HexReader range_input("A0");  // 4 bits 1010 = 10
        per::BitReader& reader = range_input.reader;
        CHECK_THROWS_PER(per::readConstrainedInteger(reader, per::Mode::Unaligned, 0, 9));
    }

    // Property round-trips across boundary ranges in both modes.
    struct Range { int64_t lb; int64_t ub; };
    const Range ranges[] = {
        {0, 0}, {0, 1}, {0, 15}, {0, 16}, {0, 127}, {-128, 127},
        {0, 254}, {0, 255}, {0, 256}, {0, 257}, {0, 1000}, {0, 65535},
        {0, 65536}, {-1000, 1000}, {0, 0xFFFFFFFFLL}
    };
    Lcg lcg;
    for (const Range& range : ranges) {
        const uint64_t span = static_cast<uint64_t>(range.ub) -
                              static_cast<uint64_t>(range.lb) + 1ULL;
        const int64_t probes[] = {
            range.lb, range.ub,
            static_cast<int64_t>(static_cast<uint64_t>(range.lb) + span / 2),
            static_cast<int64_t>(static_cast<uint64_t>(range.lb) +
                                 (span > 2 ? span - 2 : 0))
        };
        for (int64_t probe : probes) {
            for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
                per::BitWriter writer;
                per::writeConstrainedInteger(writer, mode, probe, range.lb, range.ub);
                std::vector<uint8_t> bytes = writer.finish();
                per::BitReader reader(bytes);
                int64_t decoded = per::readConstrainedInteger(reader, mode,
                                                              range.lb, range.ub);
                CHECK_EQ(decoded, probe);
            }
        }
        for (int iteration = 0; iteration < 64; ++iteration) {
            const uint64_t offset = lcg.next() % span;
            const int64_t value =
                static_cast<int64_t>(static_cast<uint64_t>(range.lb) + offset);
            for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
                per::BitWriter writer;
                per::writeConstrainedInteger(writer, mode, value, range.lb, range.ub);
                std::vector<uint8_t> bytes = writer.finish();
                per::BitReader reader(bytes);
                CHECK_EQ(per::readConstrainedInteger(reader, mode, range.lb, range.ub),
                         value);
            }
        }
    }
}

void testLengthDeterminants() {
    std::cout << "[test] length determinants (rule 2) incl. 16K fragments\n";

    struct Vector { uint64_t n; const char* hex; };
    const Vector vectors[] = {
        {0, "00"},
        {1, "01"},
        {127, "7F"},
        {128, "80 80"},
        {16383, "BF FF"},
        {16384, "C1 00"},            // exact 16K multiple -> 0x00 terminator
        {16385, "C1 01"},
        {32768, "C2 00"},            // 2 * 16384
        {49152, "C3 00"},            // 3 * 16384
        {65536, "C4 00"},            // 4 * 16384
        {65537, "C4 01"},
        {81920, "C4 C1 00"},         // 5 * 16384 = 64K + 16K
        {98304, "C4 C2 00"},         // 6 * 16384
        {114688, "C4 C3 00"},        // 7 * 16384
        {131072, "C4 C4 00"},        // 8 * 16384
        {100000, "C4 C2 86 A0"},
        {200000, "C4 C4 C4 8D 40"},
    };
    for (const Vector& vector : vectors) {
        per::BitWriter writer;
        per::writeLengthDeterminant(writer, vector.n);
        CHECK_HEX(writer.finish(), vector.hex);

        HexReader vector_input(vector.hex);
        per::BitReader& reader = vector_input.reader;
        CHECK_EQ(per::readLengthDeterminant(reader), vector.n);
        CHECK(reader.exhausted());
    }

    // Every exact 16384 multiple must end with the 0x00 terminator tail.
    for (uint64_t k = 1; k <= 12; ++k) {
        per::BitWriter writer;
        const uint64_t n = k * 16384ULL;
        per::writeLengthDeterminant(writer, n);
        std::vector<uint8_t> bytes = writer.finish();
        CHECK_EQ(bytes.back(), uint8_t(0x00));
        per::BitReader reader(bytes);
        CHECK_EQ(per::readLengthDeterminant(reader), n);
    }

    // Broad round-trip coverage around every encoding boundary.
    const uint64_t probes[] = {
        0, 1, 63, 64, 65, 126, 127, 128, 129, 16383, 16384, 16385,
        32767, 32768, 49152, 65535, 65536, 65537, 100000, 131072,
        200000, 500000, 1000000
    };
    for (uint64_t n : probes) {
        per::BitWriter writer;
        per::writeLengthDeterminant(writer, n);
        std::vector<uint8_t> bytes = writer.finish();
        per::BitReader reader(bytes);
        CHECK_EQ(per::readLengthDeterminant(reader), n);
    }
    Lcg lcg;
    for (int i = 0; i < 300; ++i) {
        const uint64_t n = lcg.next() % 400000ULL;
        per::BitWriter writer;
        per::writeLengthDeterminant(writer, n);
        std::vector<uint8_t> bytes = writer.finish();
        per::BitReader reader(bytes);
        CHECK_EQ(per::readLengthDeterminant(reader), n);
    }

    // Malformed determinant markers must raise.
    CHECK_THROWS_PER({
        HexReader bad_marker("C0");  // m = 0 illegal
        per::BitReader& reader = bad_marker.reader;
        per::readLengthDeterminant(reader);
    });
    CHECK_THROWS_PER({
        HexReader bad_marker("C5 00");  // m = 5 illegal
        per::BitReader& reader = bad_marker.reader;
        per::readLengthDeterminant(reader);
    });
    CHECK_THROWS_PER({
        HexReader truncated_marker("C4");  // marker then truncated
        per::BitReader& reader = truncated_marker.reader;
        per::readLengthDeterminant(reader);
    });
    CHECK_THROWS_PER({
        HexReader truncated_long("80");  // two-byte form truncated
        per::BitReader& reader = truncated_long.reader;
        per::readLengthDeterminant(reader);
    });
}

void testNormallySmallDeterminantsAndOpenType() {
    std::cout << "[test] normally-small determinants and open-type blocks\n";

    // nslength (extension bitmap count), lower bound 1 with +1 bias.
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallLength(w, 1);
    }), "00");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallLength(w, 2);
    }), "02");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallLength(w, 3);
    }), "04");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallLength(w, 64);
    }), "7E");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallLength(w, 65);
    }), "A0 80");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallLength(w, 100);
    }), "B2 00");
    for (uint64_t n = 1; n <= 200; ++n) {
        per::BitWriter writer;
        per::writeSmallLength(writer, n);
        std::vector<uint8_t> bytes = writer.finish();
        per::BitReader reader(bytes);
        CHECK_EQ(per::readSmallLength(reader), n);
    }
    for (uint64_t n : {64ULL, 65ULL, 128ULL, 16384ULL, 100000ULL}) {
        per::BitWriter writer;
        per::writeSmallLength(writer, n);
        std::vector<uint8_t> bytes = writer.finish();
        per::BitReader reader(bytes);
        CHECK_EQ(per::readSmallLength(reader), n);
    }
    CHECK_THROWS_PER({
        per::BitWriter w;
        per::writeSmallLength(w, 0);
    });

    // nsnnwn (extensible CHOICE ordinal), raw 6-bit small form.
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallNonNegative(w, per::Mode::Unaligned, 0);
    }), "00");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallNonNegative(w, per::Mode::Unaligned, 1);
    }), "02");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallNonNegative(w, per::Mode::Unaligned, 63);
    }), "7E");
    CHECK_HEX(encodePrimitive(per::Mode::Aligned, [](per::BitWriter& w) {
        per::writeSmallNonNegative(w, per::Mode::Aligned, 64);
    }), "80 80 40");
    CHECK_HEX(encodePrimitive(per::Mode::Unaligned, [](per::BitWriter& w) {
        per::writeSmallNonNegative(w, per::Mode::Unaligned, 64);
    }), "80 A0 00");
    for (uint64_t n = 0; n <= 300; ++n) {
        for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
            per::BitWriter writer;
            per::writeSmallNonNegative(writer, mode, n);
            std::vector<uint8_t> bytes = writer.finish();
            per::BitReader reader(bytes);
            CHECK_EQ(per::readSmallNonNegative(reader, mode), n);
        }
    }

    // Open-type wrapper: length prefix + aligned payload in ALIGNED.
    {
        const std::vector<uint8_t> payload = {0xDE, 0xAD, 0xBE, 0xEF};
        per::BitWriter writer;
        per::writeOpenType(writer, per::Mode::Aligned, payload);
        CHECK_HEX(writer.finish(), "04 DE AD BE EF");
        HexReader open_input("04 DE AD BE EF");
        per::BitReader& reader = open_input.reader;
        CHECK(per::readOpenType(reader, per::Mode::Aligned) == payload);
    }
    // Mid-byte wrapper in UNALIGNED bit-packs the payload.
    {
        per::BitWriter writer;
        writer.writeBit(true);  // preceding bit field -> offset 1
        per::writeOpenType(writer, per::Mode::Unaligned, {0x41});
        std::vector<uint8_t> bytes = writer.finish();
        per::BitReader reader(bytes);
        CHECK_EQ(reader.readBit(), true);
        std::vector<uint8_t> payload = per::readOpenType(reader, per::Mode::Unaligned);
        CHECK(payload.size() == 1 && payload[0] == 0x41);
    }
    // Length past end is a truncated-stream error.
    CHECK_THROWS_PER({
        HexReader overrun_input("0A AA BB");  // claims 10, has 2
        per::BitReader& reader = overrun_input.reader;
        per::readOpenType(reader, per::Mode::Aligned);
    });
    CHECK_THROWS_PER({
        HexReader overrun_skip("0A AA BB");
        per::BitReader& reader = overrun_skip.reader;
        per::skipOpenType(reader, per::Mode::Unaligned);
    });
}

per::Schema makeSample41Schema() {
    per::Schema schema;
    schema.name = "Sample41";
    schema.extensible = true;
    schema.fields = {
        {"first", per::FieldType::Integer, true, 0, 15, nullptr},
        {"second", per::FieldType::Integer, false, 0, 15, nullptr},
        {"third", per::FieldType::Bool, true, 0, 0, nullptr},
    };
    schema.extensions = {
        {"fourth", per::FieldType::Integer, false, 0, 7, nullptr},
        {"fifth", per::FieldType::Bool, true, 0, 0, nullptr},
    };
    return schema;
}

per::Value makeSample41Value() {
    per::Value value = per::Value::structure();
    value.setMember("second", per::Value::integer(10));
    value.setMember("third", per::Value::boolean(true));
    value.setMember("fourth", per::Value::integer(7));
    value.setMember("fifth", per::Value::boolean(true));
    return value;
}

void testExtensibleSequenceGoldenAndRoundTrip() {
    std::cout << "[test] extensible SEQUENCE golden vectors (sample41)\n";
    const per::Schema schema = makeSample41Schema();
    const per::Value value = makeSample41Value();

    {
        per::Codec codec(per::Mode::Aligned);
        std::vector<uint8_t> bytes = codec.encode(schema, value);
        CHECK_HEX(bytes, "B5 03 80 80 E0 01 80");
        per::Value decoded = codec.decode(schema, bytes);
        CHECK(decoded.kind() == per::Value::Kind::Struct);
        CHECK(!decoded.hasMember("first"));
        CHECK_EQ(decoded.member("second").asInteger(), int64_t(10));
        CHECK_EQ(decoded.member("third").asBool(), true);
        CHECK_EQ(decoded.member("fourth").asInteger(), int64_t(7));
        CHECK_EQ(decoded.member("fifth").asBool(), true);
    }
    {
        per::Codec codec(per::Mode::Unaligned);
        std::vector<uint8_t> bytes = codec.encode(schema, value);
        CHECK_HEX(bytes, "B5 03 80 F0 00 C0 00");
        per::Value decoded = codec.decode(schema, bytes);
        CHECK_EQ(decoded.member("second").asInteger(), int64_t(10));
        CHECK_EQ(decoded.member("third").asBool(), true);
        CHECK_EQ(decoded.member("fourth").asInteger(), int64_t(7));
        CHECK_EQ(decoded.member("fifth").asBool(), true);
    }

    // No extensions present -> single extension-presence 0 bit; round trip.
    per::Value no_ext = per::Value::structure();
    no_ext.setMember("first", per::Value::integer(3));
    no_ext.setMember("second", per::Value::integer(10));
    // third absent; extension fields absent.
    for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
        per::Codec codec(mode);
        std::vector<uint8_t> bytes = codec.encode(schema, no_ext);
        per::Value decoded = codec.decode(schema, bytes);
        CHECK_EQ(decoded.member("first").asInteger(), int64_t(3));
        CHECK_EQ(decoded.member("second").asInteger(), int64_t(10));
        CHECK(!decoded.hasMember("third"));
        CHECK(!decoded.hasMember("fourth"));
        CHECK(!decoded.hasMember("fifth"));
    }
}

void testLargeFragmentedOctetStringsAtSchemaLevel() {
    std::cout << "[test] schema-level 16384-multiple fragmented OCTET STRING\n";
    per::Schema schema;
    schema.name = "BigBlob";
    schema.fields = {{"data", per::FieldType::OctetString, false, 0, 0, nullptr}};

    const uint64_t sizes[] = {16384, 32768, 49152, 65536, 81920, 100000};
    for (uint64_t size : sizes) {
        std::vector<uint8_t> blob(static_cast<std::size_t>(size));
        for (std::size_t i = 0; i < blob.size(); ++i) {
            blob[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
        }
        per::Value value = per::Value::structure();
        value.setMember("data", per::Value::octets(blob));

        for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
            per::Codec codec(mode);
            std::vector<uint8_t> bytes = codec.encode(schema, value);
            per::Value decoded = codec.decode(schema, bytes);
            const std::vector<uint8_t>& got = decoded.member("data").asOctets();
            CHECK(got == blob);

            // The determinant prefix must decode back to the exact size and the
            // stream must be exactly determinant + payload (no extra bytes).
            per::BitReader prefix_reader(bytes);
            CHECK_EQ(per::readLengthDeterminant(prefix_reader), size);
            CHECK_EQ(bytes.size(),
                     prefix_reader.bitPosition() / 8 + static_cast<std::size_t>(size));
        }

        // Explicit prefix assertions for the canonical multiples.
        per::Codec aligned(per::Mode::Aligned);
        std::vector<uint8_t> bytes = aligned.encode(schema, value);
        if (size == 16384) CHECK_HEX(std::vector<uint8_t>(bytes.begin(), bytes.begin() + 2), "C1 00");
        if (size == 65536) CHECK_HEX(std::vector<uint8_t>(bytes.begin(), bytes.begin() + 2), "C4 00");
        if (size == 100000)
            CHECK_HEX(std::vector<uint8_t>(bytes.begin(), bytes.begin() + 4), "C4 C2 86 A0");
    }
}

per::Schema makeChoiceSchemaV2() {
    per::Schema schema;
    schema.name = "Union";
    schema.isChoice = true;
    schema.extensible = true;
    schema.fields = {
        {"a", per::FieldType::Integer, false, 0, 15, nullptr},
        {"b", per::FieldType::Bool, false, 0, 0, nullptr},
    };
    schema.extensions = {
        {"c", per::FieldType::Integer, false, 0, 7, nullptr},
        {"d", per::FieldType::OctetString, false, 0, 0, nullptr},
    };
    return schema;
}

void testChoices() {
    std::cout << "[test] CHOICE / union encoding and extension ordinals\n";
    const per::Schema schema = makeChoiceSchemaV2();

    // Extensible choice golden vectors (identical across modes here because
    // all discriminator widths stay on the minimal bit path).
    {
        per::Value value = per::Value::choice("a", per::Value::integer(10));
        for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
            per::Codec codec(mode);
            CHECK_HEX(codec.encode(schema, value), "28");
            per::Value decoded = codec.decode(schema, codec.encode(schema, value));
            CHECK_EQ(decoded.alternative(), std::string("a"));
            CHECK_EQ(decoded.choiceValue().asInteger(), int64_t(10));
        }
    }
    {
        per::Value value = per::Value::choice("b", per::Value::boolean(true));
        per::Codec codec(per::Mode::Aligned);
        CHECK_HEX(codec.encode(schema, value), "60");
        per::Value decoded = codec.decode(schema, codec.encode(schema, value));
        CHECK_EQ(decoded.alternative(), std::string("b"));
        CHECK_EQ(decoded.choiceValue().asBool(), true);
    }
    {
        per::Value value = per::Value::choice("c", per::Value::integer(7));
        for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
            per::Codec codec(mode);
            CHECK_HEX(codec.encode(schema, value), "80 01 E0");
            per::Value decoded = codec.decode(schema, codec.encode(schema, value));
            CHECK_EQ(decoded.alternative(), std::string("c"));
            CHECK_EQ(decoded.choiceValue().asInteger(), int64_t(7));
        }
    }
    {
        per::Value value = per::Value::choice(
            "d", per::Value::octets(std::vector<uint8_t>{0x41, 0x42}));
        for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
            per::Codec codec(mode);
            CHECK_HEX(codec.encode(schema, value), "81 03 02 41 42");
            per::Value decoded = codec.decode(schema, codec.encode(schema, value));
            CHECK_EQ(decoded.alternative(), std::string("d"));
            CHECK(decoded.choiceValue().asOctets() ==
                  (std::vector<uint8_t>{0x41, 0x42}));
        }
    }

    // Non-extensible CHOICE: plain constrained index over all alternatives.
    per::Schema plain;
    plain.name = "PlainUnion";
    plain.isChoice = true;
    plain.fields = {
        {"i", per::FieldType::Integer, false, 0, 9, nullptr},
        {"flag", per::FieldType::Bool, false, 0, 0, nullptr},
        {"data", per::FieldType::OctetString, false, 0, 0, nullptr},
    };
    {
        per::Codec codec(per::Mode::Unaligned);
        per::Value value = per::Value::choice("i", per::Value::integer(5));
        CHECK_HEX(codec.encode(plain, value), "14");
        per::Value decoded = codec.decode(plain, codec.encode(plain, value));
        CHECK_EQ(decoded.alternative(), std::string("i"));
        CHECK_EQ(decoded.choiceValue().asInteger(), int64_t(5));
    }
    {
        per::Codec codec(per::Mode::Aligned);
        per::Value value = per::Value::choice("flag", per::Value::boolean(true));
        CHECK_HEX(codec.encode(plain, value), "60");
    }
    // The OCTET STRING alternative exposes the alignment-timing boundary:
    // ALIGNED pads after the length determinant; UNALIGNED bit-packs payload.
    {
        per::Value value = per::Value::choice(
            "data", per::Value::octets(std::vector<uint8_t>{0xAA, 0xBB}));
        per::Codec aligned(per::Mode::Aligned);
        CHECK_HEX(aligned.encode(plain, value), "80 80 AA BB");
        per::Value decoded_a = aligned.decode(plain, aligned.encode(plain, value));
        CHECK(decoded_a.choiceValue().asOctets() ==
              (std::vector<uint8_t>{0xAA, 0xBB}));

        per::Codec unaligned(per::Mode::Unaligned);
        CHECK_HEX(unaligned.encode(plain, value), "80 AA AE C0");
        per::Value decoded_u = unaligned.decode(plain, unaligned.encode(plain, value));
        CHECK(decoded_u.choiceValue().asOctets() ==
              (std::vector<uint8_t>{0xAA, 0xBB}));
    }

    // Unknown alternative name is an encode error.
    CHECK_THROWS_PER({
        per::Codec codec(per::Mode::Aligned);
        codec.encode(schema, per::Value::choice("ghost", per::Value::null()));
    });
}

void testForwardCompatibility() {
    std::cout << "[test] forward compatibility: old decoder skips new extensions\n";

    // Old schema: same root, only the first extension addition known.
    per::Schema old_sequence;
    old_sequence.name = "OldSequence";
    old_sequence.extensible = true;
    old_sequence.fields = {
        {"a", per::FieldType::Integer, false, 0, 15, nullptr},
    };
    old_sequence.extensions = {
        {"x1", per::FieldType::Integer, false, 0, 7, nullptr},
    };

    // New schema: two more extension additions appended.
    per::Schema new_sequence = old_sequence;
    new_sequence.name = "NewSequence";
    new_sequence.extensions = {
        {"x1", per::FieldType::Integer, false, 0, 7, nullptr},
        {"x2", per::FieldType::Bool, true, 0, 0, nullptr},
        {"x3", per::FieldType::OctetString, false, 0, 0, nullptr},
    };

    per::Value new_value = per::Value::structure();
    new_value.setMember("a", per::Value::integer(10));
    new_value.setMember("x1", per::Value::integer(7));
    // x2 optional and absent.
    new_value.setMember("x3", per::Value::octets(std::vector<uint8_t>{'H', 'I'}));

    for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
        per::Codec encoder(mode);
        std::vector<uint8_t> wire = encoder.encode(new_sequence, new_value);

        // The old decoder must accept the newer stream and losslessly skip the
        // unknown x3 block (and the absent x2 bitmap bit).
        per::Codec old_decoder(mode);
        per::Value old_view = old_decoder.decode(old_sequence, wire);
        CHECK_EQ(old_view.member("a").asInteger(), int64_t(10));
        CHECK_EQ(old_view.member("x1").asInteger(), int64_t(7));
        CHECK(!old_view.hasMember("x2"));
        CHECK(!old_view.hasMember("x3"));

        // The new decoder sees every extension.
        per::Value new_view = encoder.decode(new_sequence, wire);
        CHECK_EQ(new_view.member("a").asInteger(), int64_t(10));
        CHECK_EQ(new_view.member("x1").asInteger(), int64_t(7));
        CHECK(!new_view.hasMember("x2"));
        CHECK(new_view.member("x3").asOctets() ==
              (std::vector<uint8_t>{'H', 'I'}));
    }

    // CHOICE forward compatibility: old union knows only ext ordinal 0; the
    // new stream selects ext ordinal 1 (an OCTET STRING). The old decoder
    // captures the unknown open block instead of failing.
    per::Schema old_choice;
    old_choice.name = "OldChoice";
    old_choice.isChoice = true;
    old_choice.extensible = true;
    old_choice.fields = {
        {"a", per::FieldType::Integer, false, 0, 15, nullptr},
        {"b", per::FieldType::Bool, false, 0, 0, nullptr},
    };
    old_choice.extensions = {
        {"c", per::FieldType::Integer, false, 0, 7, nullptr},
    };
    per::Schema new_choice = makeChoiceSchemaV2();

    per::Value new_choice_value = per::Value::choice(
        "d", per::Value::octets(std::vector<uint8_t>{0x41, 0x42}));
    for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
        per::Codec encoder(mode);
        std::vector<uint8_t> wire = encoder.encode(new_choice, new_choice_value);

        per::Codec old_decoder(mode);
        per::Value old_view = old_decoder.decode(old_choice, wire);
        CHECK(old_view.kind() == per::Value::Kind::UnknownChoice);
        CHECK_EQ(old_view.unknownOrdinal(), uint64_t(1));
        // Raw open-type payload of d is the PER encoding of OCTET STRING "AB".
        CHECK(old_view.unknownPayload() ==
              (std::vector<uint8_t>{0x02, 0x41, 0x42}));

        per::Value new_view = encoder.decode(new_choice, wire);
        CHECK_EQ(new_view.alternative(), std::string("d"));
        CHECK(new_view.choiceValue().asOctets() ==
              (std::vector<uint8_t>{0x41, 0x42}));
    }
}

void testMalformedStreams() {
    std::cout << "[test] malformed / truncated streams are rejected\n";

    per::Schema blob_schema;
    blob_schema.fields = {{"data", per::FieldType::OctetString, false, 0, 0, nullptr}};

    // Length determinant declares 10 octets but only 2 follow.
    for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
        per::Codec codec(mode);
        CHECK_THROWS_PER(codec.decode(blob_schema, per::parseHex("0A AA BB")));
    }

    // Truncated sample41 golden stream.
    const per::Schema sample = makeSample41Schema();
    {
        per::Codec codec(per::Mode::Aligned);
        std::vector<uint8_t> full = codec.encode(sample, makeSample41Value());
        std::vector<uint8_t> truncated(full.begin(), full.begin() + 4);
        CHECK_THROWS_PER(codec.decode(sample, truncated));
    }
    {
        per::Codec codec(per::Mode::Unaligned);
        std::vector<uint8_t> full = codec.encode(sample, makeSample41Value());
        std::vector<uint8_t> truncated(full.begin(), full.begin() + 5);
        CHECK_THROWS_PER(codec.decode(sample, truncated));
    }

    // Truncated bit read.
    CHECK_THROWS_PER({
        HexReader truncated_bits("80");
        per::BitReader& reader = truncated_bits.reader;
        reader.readBits(16);
    });

    // Trailing non-zero bits after a complete single-field message.
    per::Schema int_schema;
    int_schema.fields = {{"n", per::FieldType::Integer, false, 0, 15, nullptr}};
    {
        per::Codec codec(per::Mode::Aligned);
        CHECK_THROWS_PER(codec.decode(int_schema, per::parseHex("A0 01")));
        // The clean single byte decodes fine.
        per::Value ok = codec.decode(int_schema, per::parseHex("A0"));
        CHECK_EQ(ok.member("n").asInteger(), int64_t(10));
    }

    // Missing required root field at encode time.
    CHECK_THROWS_PER({
        per::Codec codec(per::Mode::Aligned);
        codec.encode(int_schema, per::Value::structure());
    });

    // Value violating the integer constraint at encode time.
    CHECK_THROWS_PER({
        per::Codec codec(per::Mode::Aligned);
        per::Value value = per::Value::structure();
        value.setMember("n", per::Value::integer(99));
        codec.encode(int_schema, value);
    });

    // Extensible sequence with a bitmap claiming more bits than available.
    {
        per::Codec codec(per::Mode::Aligned);
        // E=1, nslength small marker 0 + 6-bit count = 63+1? encode count 64:
        // bits 0 111111 -> first byte 0x7E; then only one bitmap bit available
        // in the same byte; craft a short buffer and expect failure.
        CHECK_THROWS_PER(codec.decode(makeSample41Schema(), per::parseHex("FF 7E")));
    }
}

void testLargeExtensionBitmap() {
    std::cout << "[test] >64 extension slots (nslength large form + bulk skip)\n";
    constexpr std::size_t kExtensionCount = 70;

    per::Schema wide;
    wide.name = "Wide";
    wide.extensible = true;
    wide.fields = {{"root", per::FieldType::Integer, false, 0, 1, nullptr}};
    for (std::size_t i = 0; i < kExtensionCount; ++i) {
        wide.extensions.push_back(
            {"ext" + std::to_string(i), per::FieldType::Bool, true, 0, 0, nullptr});
    }

    per::Value value = per::Value::structure();
    value.setMember("root", per::Value::integer(1));
    for (std::size_t i = 0; i < kExtensionCount; i += 3) {
        value.setMember("ext" + std::to_string(i), per::Value::boolean(true));
    }

    for (per::Mode mode : {per::Mode::Aligned, per::Mode::Unaligned}) {
        per::Codec codec(mode);
        std::vector<uint8_t> wire = codec.encode(wide, value);

        per::Value decoded = codec.decode(wide, wire);
        CHECK_EQ(decoded.member("root").asInteger(), int64_t(1));
        std::size_t present = 0;
        for (std::size_t i = 0; i < kExtensionCount; ++i) {
            const std::string name = "ext" + std::to_string(i);
            const bool expected_present = (i % 3 == 0);
            CHECK_EQ(decoded.hasMember(name), expected_present);
            if (expected_present) {
                CHECK_EQ(decoded.member(name).asBool(), true);
                ++present;
            }
        }
        CHECK_EQ(present, (kExtensionCount + 2) / 3);

        // A tiny old schema knowing only the first two extension slots must
        // still decode the whole wide stream, skipping all other blocks.
        per::Schema old_wide;
        old_wide.name = "WideOld";
        old_wide.extensible = true;
        old_wide.fields = {{"root", per::FieldType::Integer, false, 0, 1, nullptr}};
        old_wide.extensions.push_back(
            {"ext0", per::FieldType::Bool, true, 0, 0, nullptr});
        old_wide.extensions.push_back(
            {"ext1", per::FieldType::Bool, true, 0, 0, nullptr});
        per::Codec old_codec(mode);
        per::Value old_view = old_codec.decode(old_wide, wire);
        CHECK_EQ(old_view.member("root").asInteger(), int64_t(1));
        CHECK(old_view.hasMember("ext0"));   // i=0 present in the value
        CHECK(!old_view.hasMember("ext1"));  // i=1 absent in the value
    }
}

void testNestedStructures() {
    std::cout << "[test] nested SEQUENCE / CHOICE fields\n";

    per::Schema address;
    address.name = "Address";
    address.fields = {
        {"city", per::FieldType::OctetString, false, 0, 0, nullptr},
        {"zip", per::FieldType::Integer, false, 0, 99999, nullptr},
    };

    per::Schema message;
    message.name = "Message";
    message.fields = {
        {"id", per::FieldType::Integer, false, 0, 1000, nullptr},
        {"address", per::FieldType::Sequence, false, 0, 0,
         std::make_shared<per::Schema>(address)},
        {"kind", per::FieldType::Choice, false, 0, 0,
         std::make_shared<per::Schema>(makeChoiceSchemaV2())},
    };

    per::Value addr_value = per::Value::structure();
    addr_value.setMember("city", per::Value::octets(std::vector<uint8_t>{'S', 'H'}));
    addr_value.setMember("zip", per::Value::integer(200000));  // out of range!

    per::Value msg = per::Value::structure();
    msg.setMember("id", per::Value::integer(42));
    msg.setMember("address", std::move(addr_value));
    msg.setMember("kind", per::Value::choice("c", per::Value::integer(6)));

    per::Codec codec(per::Mode::Aligned);
    CHECK_THROWS_PER(codec.encode(message, msg));  // zip constraint violation

    addr_value = per::Value::structure();
    addr_value.setMember("city", per::Value::octets(std::vector<uint8_t>{'S', 'H'}));
    addr_value.setMember("zip", per::Value::integer(20000));
    msg = per::Value::structure();
    msg.setMember("id", per::Value::integer(42));
    msg.setMember("address", std::move(addr_value));
    msg.setMember("kind", per::Value::choice("c", per::Value::integer(6)));

    std::vector<uint8_t> wire = codec.encode(message, msg);
    per::Value decoded = codec.decode(message, wire);
    CHECK_EQ(decoded.member("id").asInteger(), int64_t(42));
    const per::Value& addr = decoded.member("address");
    CHECK(addr.member("city").asOctets() == (std::vector<uint8_t>{'S', 'H'}));
    CHECK_EQ(addr.member("zip").asInteger(), int64_t(20000));
    const per::Value& kind = decoded.member("kind");
    CHECK_EQ(kind.alternative(), std::string("c"));
    CHECK_EQ(kind.choiceValue().asInteger(), int64_t(6));

    // Same nested message round-trips in unaligned mode too.
    per::Codec up(per::Mode::Unaligned);
    std::vector<uint8_t> wire_u = up.encode(message, msg);
    per::Value decoded_u = up.decode(message, wire_u);
    CHECK_EQ(decoded_u.member("id").asInteger(), int64_t(42));
    CHECK_EQ(decoded_u.member("address").member("zip").asInteger(), int64_t(20000));
    CHECK_EQ(decoded_u.member("kind").alternative(), std::string("c"));
}

}  // namespace

int main() {
    std::cout << "=== ASN.1 PER kernel test suite (per::" << per::kVersion << ") ===\n";
    testBitBufferOrdering();
    testConstrainedIntegers();
    testLengthDeterminants();
    testNormallySmallDeterminantsAndOpenType();
    testExtensibleSequenceGoldenAndRoundTrip();
    testLargeFragmentedOctetStringsAtSchemaLevel();
    testChoices();
    testForwardCompatibility();
    testMalformedStreams();
    testLargeExtensionBitmap();
    testNestedStructures();

    std::cout << "=== checks: " << g_checks << " passed, " << g_failures
              << " failed ===\n";
    return g_failures == 0 ? 0 : 1;
}
