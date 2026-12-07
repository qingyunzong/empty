#include "ramoops/recovery.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                      \
    do {                                                                      \
        ++g_checks;                                                           \
        if (!(condition)) {                                                   \
            ++g_failures;                                                     \
            std::cerr << "CHECK failed: " #condition " at " << __FILE__       \
                      << ":" << __LINE__ << "\n";                             \
        }                                                                     \
    } while (0)

using ramoops::DmesgRecordHeader;
using ramoops::EccDecodeResult;
using ramoops::ImageConfig;
using ramoops::RecoveryEngine;
using ramoops::RecoveryReport;
using ramoops::ZoneLayout;
using ramoops::ZoneType;
using ramoops::kDmesgRecordHeaderSize;
using ramoops::kEccBlockSize;
using ramoops::kPersistentHeaderSize;
using ramoops::kPersistentRamMagic;

constexpr std::size_t kZoneDataCap = 256;
constexpr std::size_t kZoneTotal =
    kPersistentHeaderSize + kZoneDataCap + kZoneDataCap / kEccBlockSize;

// Builds a synthetic reserved-memory image. The image is the only place the
// tests write; the recovery engine itself never mutates it.
class FixtureBuilder {
public:
    explicit FixtureBuilder(ImageConfig config)
        : config_(std::move(config)), image_(totalSize(), 0) {}

    std::vector<std::uint8_t>& image() { return image_; }
    const ImageConfig& config() const { return config_; }

    std::uint8_t* zoneBase(std::size_t index) {
        return image_.data() + config_.zones[index].offset;
    }

    std::uint8_t* dataArea(std::size_t index) {
        return zoneBase(index) + kPersistentHeaderSize;
    }

    std::uint8_t* eccArea(std::size_t index) {
        return dataArea(index) + config_.zones[index].data_capacity;
    }

    void setHeader(std::size_t index,
                   std::uint32_t magic,
                   std::uint32_t start,
                   std::uint32_t size) {
        ramoops::storePersistentHeader(zoneBase(index), magic, start, size);
    }

    void formatEmpty(std::size_t index) {
        setHeader(index, kPersistentRamMagic, 0, 0);
    }

    void formatDirty(std::size_t index) {
        std::memset(zoneBase(index), 0xAA, kZoneTotal);
    }

    // Write `logical` as the ring's valid stream: byte k lands at physical
    // position (start + k) % capacity and wraps back to the origin.
    void writeRing(std::size_t index,
                   std::uint32_t start,
                   const std::vector<std::uint8_t>& logical) {
        const std::size_t capacity = config_.zones[index].data_capacity;
        CHECK(logical.size() <= capacity);
        for (std::size_t k = 0; k < logical.size(); ++k) {
            dataArea(index)[(start + k) % capacity] = logical[k];
        }
        setHeader(index, kPersistentRamMagic, start,
                  static_cast<std::uint32_t>(logical.size()));
    }

    // Simulate streaming append: only the final capacity bytes survive.
    void appendStream(std::size_t index,
                      const std::vector<std::uint8_t>& stream) {
        const std::size_t capacity = config_.zones[index].data_capacity;
        const std::size_t size = std::min(stream.size(), capacity);
        const std::size_t start =
            stream.size() > capacity ? stream.size() % capacity : 0;
        std::vector<std::uint8_t> logical(stream.end() - size, stream.end());
        writeRing(index, static_cast<std::uint32_t>(start), logical);
    }

    void computeEcc(std::size_t index) {
        const std::size_t blocks =
            config_.zones[index].data_capacity / kEccBlockSize;
        for (std::size_t block = 0; block < blocks; ++block) {
            std::uint64_t word = 0;
            for (std::size_t byte = 0; byte < kEccBlockSize; ++byte) {
                word |= static_cast<std::uint64_t>(
                            dataArea(index)[block * kEccBlockSize + byte])
                        << (8 * byte);
            }
            eccArea(index)[block] = ramoops::encodeEcc(word);
        }
    }

    void flipDataBit(std::size_t index, std::size_t block, unsigned bit) {
        dataArea(index)[block * kEccBlockSize + bit / 8] ^=
            static_cast<std::uint8_t>(1u << (bit % 8));
    }

    void flipEccBit(std::size_t index, std::size_t block, unsigned bit) {
        eccArea(index)[block] ^= static_cast<std::uint8_t>(1u << bit);
    }

    static std::vector<std::uint8_t> makeRecord(
        std::uint32_t crash_id,
        std::uint64_t timestamp_ns,
        std::uint32_t fragment_no,
        std::uint32_t fragment_total,
        const std::string& payload) {
        std::vector<std::uint8_t> record(kDmesgRecordHeaderSize +
                                         payload.size());
        ramoops::storeLe32(record.data(), ramoops::kDmesgRecordMagic);
        ramoops::storeLe32(record.data() + 4, crash_id);
        ramoops::storeLe64(record.data() + 8, timestamp_ns);
        ramoops::storeLe32(record.data() + 16, fragment_no);
        ramoops::storeLe32(record.data() + 20, fragment_total);
        ramoops::storeLe32(record.data() + 24,
                           static_cast<std::uint32_t>(payload.size()));
        ramoops::storeLe32(record.data() + 28, 0);
        std::memcpy(record.data() + kDmesgRecordHeaderSize, payload.data(),
                    payload.size());
        return record;
    }

private:
    std::size_t totalSize() const {
        std::size_t size = 0;
        for (const ZoneLayout& zone : config_.zones) {
            size = std::max(size, static_cast<std::size_t>(zone.offset) +
                                      zone.total_size);
        }
        return size;
    }

    ImageConfig config_;
    std::vector<std::uint8_t> image_;
};

// Exhaustive single-bit correction and double-bit detection over every code
// word position, including the ECC byte's own bits.
void testSecdedExhaustive() {
    const std::uint64_t patterns[] = {
        std::uint64_t{0}, ~std::uint64_t{0},
        std::uint64_t{0x123456789abcdef0ULL}};

    for (std::uint64_t original : patterns) {
        const std::uint8_t good_ecc = ramoops::encodeEcc(original);

        EccDecodeResult clean = ramoops::decodeEcc(original, good_ecc);
        CHECK(clean.status == EccDecodeResult::Status::kClean);

        // Physical bit index 0..63 -> data, 64..71 -> ECC byte bits 0..7.
        for (unsigned physical = 0; physical < 72; ++physical) {
            std::uint64_t data = original;
            std::uint8_t ecc = good_ecc;
            if (physical < 64) {
                data ^= std::uint64_t{1} << physical;
            } else {
                ecc ^= static_cast<std::uint8_t>(1u << (physical - 64));
            }
            EccDecodeResult decoded = ramoops::decodeEcc(data, ecc);
            CHECK(decoded.status == EccDecodeResult::Status::kCorrected);
            CHECK(decoded.corrected_data == original);
            CHECK(decoded.corrected_ecc == good_ecc);
            CHECK(decoded.corrected_bit >= 1);
            CHECK(decoded.corrected_bit <= 72);
        }

        for (unsigned first = 0; first < 72; ++first) {
            for (unsigned second = first + 1; second < 72; ++second) {
                std::uint64_t data = original;
                std::uint8_t ecc = good_ecc;
                auto apply = [&](unsigned position) {
                    if (position < 64) {
                        data ^= std::uint64_t{1} << position;
                    } else {
                        ecc ^= static_cast<std::uint8_t>(
                            1u << (position - 64));
                    }
                };
                apply(first);
                apply(second);
                EccDecodeResult decoded = ramoops::decodeEcc(data, ecc);
                CHECK(decoded.status ==
                      EccDecodeResult::Status::kUncorrectable);
            }
        }
    }
}

void testPointerAndGeometryValidation() {
    constexpr std::size_t kCap = 64;
    constexpr std::size_t kTotal =
        kPersistentHeaderSize + kCap + kCap / kEccBlockSize;
    ImageConfig config = ImageConfig::makeLinear(
        {{ZoneType::kDmesg, kTotal}, {ZoneType::kDmesg, kTotal}});
    FixtureBuilder builder(config);

    builder.setHeader(0, kPersistentRamMagic,
                      static_cast<std::uint32_t>(kCap), 1); // start == cap
    builder.setHeader(1, kPersistentRamMagic, 0,
                      static_cast<std::uint32_t>(kCap + 1)); // size > cap
    RecoveryReport report =
        RecoveryEngine(config).recover(builder.image().data(),
                                       builder.image().size());
    CHECK(report.zones[0].dirty);
    CHECK(report.zones[0].present); // Magic valid, pointers illegal.
    CHECK(report.zones[1].dirty);
    CHECK(report.zones[1].present);
    CHECK(!report.zones[0].empty && report.zones[0].payload.empty());

    // Configured region extends beyond the supplied image.
    ImageConfig clipped =
        ImageConfig::makeLinear({{ZoneType::kConsole, kTotal + 16}});
    RecoveryReport clipped_report =
        RecoveryEngine(clipped).recover(builder.image().data(),
                                        builder.image().size());
    CHECK(clipped_report.zones[0].dirty);
}

// Non-8-aligned start with a fully occupied ring plus a single-bit flip
// landing in the block that holds the wrapped seam.
void testUnalignedWrap() {
    constexpr std::size_t kCap = 128;
    constexpr std::size_t kTotal =
        kPersistentHeaderSize + kCap + kCap / kEccBlockSize;
    ImageConfig config =
        ImageConfig::makeLinear({{ZoneType::kConsole, kTotal}});
    FixtureBuilder builder(config);

    std::vector<std::uint8_t> logical(kCap);
    for (std::size_t i = 0; i < kCap; ++i) {
        logical[i] = static_cast<std::uint8_t>(1 + (i % 251));
    }
    constexpr std::uint32_t kStart = 13; // Deliberately block-unaligned.
    builder.writeRing(0, kStart, logical);
    builder.computeEcc(0);

    // Physical block 1 spans bytes 8..15 and therefore crosses the seam
    // between the tail and the wrapped head of the logical stream.
    builder.flipDataBit(0, 1, 7);

    RecoveryReport report =
        RecoveryEngine(config).recover(builder.image().data(),
                                       builder.image().size());
    CHECK(report.zones[0].present && !report.zones[0].dirty);
    CHECK(report.zones[0].start == kStart);
    CHECK(report.zones[0].size == kCap);
    CHECK(report.zones[0].payload == logical);
    CHECK(report.zones[0].counters.single_bit_corrected == 1);
    CHECK(report.zones[0].counters.double_bit_errors == 0);
}

void testSyntheticImage() {
    ImageConfig config = ImageConfig::makeLinear({
        {ZoneType::kDmesg, kZoneTotal},   // 0: wrapped two-fragment crash
        {ZoneType::kDmesg, kZoneTotal},   // 1: single-bit data + ECC flips
        {ZoneType::kDmesg, kZoneTotal},   // 2: double-bit DUE block
        {ZoneType::kConsole, kZoneTotal}, // 3: wrapped streaming console
        {ZoneType::kDmesg, kZoneTotal},   // 4: empty region
        {ZoneType::kFtrace, kZoneTotal},  // 5: stale/dirty region
    });
    FixtureBuilder builder(config);

    // Zone 0: 288 bytes streamed into a 256-byte ring. The first 32-byte
    // record ages out; fragments 0/1 of crash 1 straddle the ring boundary.
    std::vector<std::uint8_t> stream;
    auto append = [&](const std::vector<std::uint8_t>& bytes) {
        stream.insert(stream.end(), bytes.begin(), bytes.end());
    };
    append(FixtureBuilder::makeRecord(1, 1000, 0, 1, "")); // aged out
    const std::string frag0_text(96, 'A');
    const std::string frag1_text(96, 'B');
    append(FixtureBuilder::makeRecord(1, 1000, 0, 2, frag0_text));
    append(FixtureBuilder::makeRecord(1, 1000, 1, 2, frag1_text));
    CHECK(stream.size() == kZoneDataCap + 32);
    builder.appendStream(0, stream);
    CHECK(ramoops::parsePersistentHeader(builder.zoneBase(0)).start == 32);
    builder.computeEcc(0);

    // Zone 1: one intact crash-2 record with one data-bit and one ECC-bit flip
    // in different blocks; both must be corrected in place.
    const std::string crash2_text = "kernel panic - stack trace follows";
    const auto crash2 =
        FixtureBuilder::makeRecord(2, 2000, 0, 1, crash2_text);
    builder.writeRing(1, 0, crash2);
    builder.computeEcc(1);
    builder.flipDataBit(1, 5, 3);
    builder.flipEccBit(1, 2, 6);

    // Zone 2: crash 3 carries a double-bit DUE in one body block plus a
    // repairable single-bit flip in the neighboring block.
    const std::string crash3_text(64, 'C');
    const auto crash3 =
        FixtureBuilder::makeRecord(3, 3000, 0, 1, crash3_text);
    builder.writeRing(2, 0, crash3);
    builder.computeEcc(2);
    builder.flipDataBit(2, 6, 0);
    builder.flipDataBit(2, 6, 4); // same block -> double-bit error
    builder.flipDataBit(2, 7, 2); // neighboring block -> corrected

    // Zone 3: 300 bytes of console output wrap the 256-byte ring.
    std::vector<std::uint8_t> console_stream(300);
    for (std::size_t i = 0; i < console_stream.size(); ++i) {
        console_stream[i] = static_cast<std::uint8_t>('a' + (i % 26));
    }
    builder.appendStream(3, console_stream);
    builder.computeEcc(3);
    builder.flipDataBit(3, 0, 2); // block 0 holds the wrapped head

    builder.formatEmpty(4);
    builder.formatDirty(5);

    const std::vector<std::uint8_t> image_before = builder.image();
    RecoveryReport report =
        RecoveryEngine(config).recover(builder.image().data(),
                                       builder.image().size());

    // The reserved image must be treated as read-only.
    CHECK(builder.image() == image_before);

    // Region status flags.
    CHECK(report.zones.size() == 6);
    CHECK(report.zones[0].present && !report.zones[0].empty &&
          !report.zones[0].dirty);
    CHECK(report.zones[3].present && report.zones[3].start == 44);
    CHECK(report.zones[4].present && report.zones[4].empty);
    CHECK(report.zones[5].dirty && !report.zones[5].present);

    // Ring unwrap: zone 0 payload must equal the surviving 256 logical bytes.
    std::vector<std::uint8_t> expected0(stream.end() - kZoneDataCap,
                                        stream.end());
    CHECK(report.zones[0].payload == expected0);
    CHECK(report.zones[0].size == kZoneDataCap);

    // Console unwrap with correction: logical suffix is restored exactly.
    std::vector<std::uint8_t> expected_console(
        console_stream.end() - kZoneDataCap, console_stream.end());
    CHECK(report.zones[3].payload == expected_console);

    // ECC counters: corrected = zones 1 (2) + 2 (1) + 3 (1), DUE = 1.
    CHECK(report.totals.single_bit_corrected == 4);
    CHECK(report.totals.double_bit_errors == 1);
    CHECK(report.zones[1].counters.single_bit_corrected == 2);
    CHECK(report.zones[1].counters.double_bit_errors == 0);
    CHECK(report.zones[2].counters.single_bit_corrected == 1);
    CHECK(report.zones[2].counters.double_bit_errors == 1);
    CHECK(report.zones[2].corrupt_blocks ==
          std::vector<std::size_t>{6});
    CHECK(report.zones[3].counters.single_bit_corrected == 1);

    // DUE isolation: only physical block 6 (body bytes 16..23) is zeroed;
    // neighbor block 7 was corrected and every other body byte survives.
    const std::size_t crash3_body_start = kDmesgRecordHeaderSize;
    for (std::size_t byte = 0; byte < crash3_text.size(); ++byte) {
        const std::uint8_t expected =
            (byte >= 16 && byte < 16 + kEccBlockSize) ? 0 : 'C';
        CHECK(report.zones[2].payload[crash3_body_start + byte] == expected);
    }

    // Fragment parsing: two wrapped fragments for crash 1, one each for 2/3.
    CHECK(report.fragments.size() == 4);
    const auto* f0 = [&]() -> const ramoops::DmesgFragment* {
        for (const auto& fragment : report.fragments) {
            if (fragment.crash_id == 1 && fragment.fragment_no == 0) {
                return &fragment;
            }
        }
        return nullptr;
    }();
    CHECK(f0 != nullptr);
    CHECK(f0->text == frag0_text);
    CHECK(!f0->header_corrupt && !f0->body_corrupt);
    const auto* f1 = [&]() -> const ramoops::DmesgFragment* {
        for (const auto& fragment : report.fragments) {
            if (fragment.crash_id == 1 && fragment.fragment_no == 1) {
                return &fragment;
            }
        }
        return nullptr;
    }();
    CHECK(f1 != nullptr && f1->text == frag1_text);

    const auto* crash2_fragment = [&]() -> const ramoops::DmesgFragment* {
        for (const auto& fragment : report.fragments) {
            if (fragment.crash_id == 2) {
                return &fragment;
            }
        }
        return nullptr;
    }();
    CHECK(crash2_fragment != nullptr);
    CHECK(crash2_fragment->text == crash2_text);

    const auto* crash3_fragment = [&]() -> const ramoops::DmesgFragment* {
        for (const auto& fragment : report.fragments) {
            if (fragment.crash_id == 3) {
                return &fragment;
            }
        }
        return nullptr;
    }();
    CHECK(crash3_fragment != nullptr);
    CHECK(!crash3_fragment->header_corrupt);
    CHECK(crash3_fragment->body_corrupt);

    // Crash reports ordered by timestamp; crash 1 fully reassembled.
    CHECK(report.crashes.size() == 3);
    CHECK(report.crashes[0].crash_id == 1);
    CHECK(report.crashes[0].complete);
    CHECK(report.crashes[0].fragments.size() == 2);
    CHECK(report.crashes[0].reassembled_text == frag0_text + frag1_text);
    CHECK(report.crashes[1].crash_id == 2);
    CHECK(report.crashes[1].complete);
    CHECK(report.crashes[2].crash_id == 3);
    CHECK(report.crashes[2].complete);

    // Empty and dirty regions produce no dmesg fragments.
    for (const auto& fragment : report.fragments) {
        CHECK(fragment.zone_index < 4);
    }
}

} // namespace

int main() {
    testSecdedExhaustive();
    testPointerAndGeometryValidation();
    testUnalignedWrap();
    testSyntheticImage();

    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
