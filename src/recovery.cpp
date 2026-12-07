#include "ramoops/recovery.hpp"

#include <algorithm>
#include <cstring>
#include <map>

namespace ramoops {
namespace {

constexpr std::size_t kDataBits = 64u;
constexpr std::size_t kParityBits = 7u;
constexpr std::size_t kOverallParityPos = 72u;

// Builds, at compile time, the mapping between data-bit indexes and the
// 1-based code word positions used by the extended Hamming code.
struct SecdedTables {
    std::uint8_t data_position[64] = {};
    std::int8_t data_bit_at_position[72] = {};

    constexpr SecdedTables() {
        std::size_t data_count = 0;
        for (std::size_t i = 0; i < 72; ++i) {
            data_bit_at_position[i] = -1;
        }
        for (std::size_t pos = 1; pos < kOverallParityPos; ++pos) {
            if ((pos & (pos - 1)) == 0) {
                continue; // Hamming parity positions hold no data bit.
            } else {
                data_bit_at_position[pos] =
                    static_cast<std::int8_t>(data_count);
                data_position[data_count++] = static_cast<std::uint8_t>(pos);
            }
        }
    }
};

constexpr SecdedTables kTables{};

constexpr bool bitParity64(std::uint64_t value) {
    value ^= value >> 32;
    value ^= value >> 16;
    value ^= value >> 8;
    value ^= value >> 4;
    value ^= value >> 2;
    value ^= value >> 1;
    return (value & 1u) != 0;
}

std::uint32_t readLe32(const std::uint8_t* raw) {
    return static_cast<std::uint32_t>(raw[0]) |
           (static_cast<std::uint32_t>(raw[1]) << 8) |
           (static_cast<std::uint32_t>(raw[2]) << 16) |
           (static_cast<std::uint32_t>(raw[3]) << 24);
}

std::uint64_t readLe64(const std::uint8_t* raw) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(raw[i]) << (8 * i);
    }
    return value;
}

std::uint64_t loadBlock(const std::uint8_t* base, std::size_t block) {
    return readLe64(base + block * kEccBlockSize);
}

void storeBlock(std::uint8_t* base, std::size_t block, std::uint64_t value) {
    storeLe64(base + block * kEccBlockSize, value);
}

std::size_t ctz32(std::uint32_t value) {
    std::size_t bit = 0;
    while ((value & 1u) == 0) {
        value >>= 1;
        ++bit;
    }
    return bit;
}

// Physical blocks intersected by a half-open interval given in absolute ring
// positions (relative to the data area base). The interval may cross the ring
// end at most once and is mapped back onto physical blocks.
std::vector<std::size_t> intervalBlocks(std::size_t capacity,
                                        std::size_t abs_begin,
                                        std::size_t abs_length) {
    std::vector<std::size_t> blocks;
    if (abs_length == 0) {
        return blocks;
    }
    const std::size_t block_count = capacity / kEccBlockSize;
    const std::size_t end = abs_begin + abs_length;
    auto addRange = [&](std::size_t lo, std::size_t hi) {
        const std::size_t first = lo / kEccBlockSize;
        const std::size_t last = (hi - 1) / kEccBlockSize;
        for (std::size_t block = first; block <= last && block < block_count;
             ++block) {
            blocks.push_back(block);
        }
    };
    if (end <= capacity) {
        addRange(abs_begin, end);
    } else if (abs_begin >= capacity) {
        addRange(abs_begin - capacity, end - capacity);
    } else {
        addRange(abs_begin, capacity);
        addRange(0, end - capacity);
    }
    std::sort(blocks.begin(), blocks.end());
    blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
    return blocks;
}

bool intervalTouchesCorrupt(std::size_t capacity,
                            std::size_t ring_start,
                            std::size_t logical_offset,
                            std::size_t logical_length,
                            const std::vector<std::size_t>& corrupt_blocks) {
    const std::vector<std::size_t> touched = intervalBlocks(
        capacity, ring_start + logical_offset, logical_length);
    return std::any_of(touched.begin(), touched.end(),
                       [&](std::size_t block) {
                           return std::binary_search(corrupt_blocks.begin(),
                                                     corrupt_blocks.end(),
                                                     block);
                       });
}

} // namespace

const char* zoneTypeName(ZoneType type) {
    switch (type) {
    case ZoneType::kDmesg:
        return "dmesg";
    case ZoneType::kConsole:
        return "console";
    case ZoneType::kFtrace:
        return "ftrace";
    }
    return "unknown";
}

void storeLe16(std::uint8_t* dst, std::uint16_t value) {
    dst[0] = static_cast<std::uint8_t>(value);
    dst[1] = static_cast<std::uint8_t>(value >> 8);
}

void storeLe32(std::uint8_t* dst, std::uint32_t value) {
    dst[0] = static_cast<std::uint8_t>(value);
    dst[1] = static_cast<std::uint8_t>(value >> 8);
    dst[2] = static_cast<std::uint8_t>(value >> 16);
    dst[3] = static_cast<std::uint8_t>(value >> 24);
}

void storeLe64(std::uint8_t* dst, std::uint64_t value) {
    for (std::size_t i = 0; i < 8; ++i) {
        dst[i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

PersistentHeader parsePersistentHeader(const std::uint8_t* raw) {
    PersistentHeader header;
    header.magic = readLe32(raw);
    header.start = readLe32(raw + 4);
    header.size = readLe32(raw + 8);
    return header;
}

void storePersistentHeader(std::uint8_t* raw,
                           std::uint32_t magic,
                           std::uint32_t start,
                           std::uint32_t size) {
    storeLe32(raw, magic);
    storeLe32(raw + 4, start);
    storeLe32(raw + 8, size);
}

DmesgRecordHeader DmesgRecordHeader::parse(const std::uint8_t* raw) {
    DmesgRecordHeader header;
    header.magic = readLe32(raw);
    header.crash_id = readLe32(raw + 4);
    header.timestamp_ns = readLe64(raw + 8);
    header.fragment_no = readLe32(raw + 16);
    header.fragment_total = readLe32(raw + 20);
    header.payload_length = readLe32(raw + 24);
    header.reserved = readLe32(raw + 28);
    return header;
}

std::uint8_t encodeEcc(std::uint64_t data) {
    // Accumulate the syndrome contributed by the 64 data positions. Setting
    // the seven Hamming parity bits to this value makes the full syndrome 0.
    std::uint32_t syndrome = 0;
    for (std::size_t i = 0; i < kDataBits; ++i) {
        const std::size_t position = kTables.data_position[i];
        if ((data >> i) & 1u) {
            syndrome ^= static_cast<std::uint32_t>(position);
        }
    }
    std::uint8_t ecc = static_cast<std::uint8_t>(syndrome & 0x7Fu);
    // Extended (overall) parity covers every non-overall code word bit, i.e.
    // the 64 data bits and the seven Hamming parity bits.
    if (bitParity64(data) != bitParity64(syndrome)) {
        ecc |= 0x80u;
    }
    return ecc;
}

EccDecodeResult decodeEcc(std::uint64_t data, std::uint8_t ecc) {
    EccDecodeResult result;
    result.corrected_data = data;
    result.corrected_ecc = ecc;

    std::uint32_t syndrome = 0;
    for (std::size_t i = 0; i < kDataBits; ++i) {
        const std::size_t position = kTables.data_position[i];
        if ((data >> i) & 1u) {
            syndrome ^= static_cast<std::uint32_t>(position);
        }
    }
    for (std::size_t bit = 0; bit < kParityBits; ++bit) {
        if ((ecc >> bit) & 1u) {
            syndrome ^= (1u << bit);
        }
    }

    const bool overall = (ecc & 0x80u) != 0;
    const bool computed_overall =
        bitParity64(data) ^ bitParity64(ecc & 0x7Fu);
    const bool parity_mismatch = overall != computed_overall;

    if (syndrome == 0 && !parity_mismatch) {
        result.status = EccDecodeResult::Status::kClean;
        return result;
    }

    if (parity_mismatch && syndrome != 0) {
        // Single-bit error: for an extended Hamming code the syndrome is the
        // 1-based code word position of the flipped bit.
        const std::size_t position = syndrome;
        if (position == 0 || position >= kOverallParityPos) {
            result.status = EccDecodeResult::Status::kUncorrectable;
            return result;
        }
        result.status = EccDecodeResult::Status::kCorrected;
        result.corrected_bit = position;
        const auto data_bit = kTables.data_bit_at_position[position];
        if (data_bit >= 0) {
            result.corrected_data ^=
                (std::uint64_t{1} << static_cast<std::size_t>(data_bit));
        } else if (position < kOverallParityPos &&
                   (position & (position - 1)) == 0) {
            // Hamming parity bit: syndrome == 2^k, so ctz gives the ECC bit.
            result.corrected_ecc ^=
                static_cast<std::uint8_t>(1u << ctz32(syndrome));
        } else {
            result.status = EccDecodeResult::Status::kUncorrectable;
        }
        return result;
    }

    if (!parity_mismatch && syndrome != 0) {
        // Even number of bit errors: double-bit uncorrectable error.
        result.status = EccDecodeResult::Status::kUncorrectable;
        return result;
    }

    // Syndrome zero with wrong overall parity: the overall parity bit flipped.
    result.status = EccDecodeResult::Status::kCorrected;
    result.corrected_bit = kOverallParityPos;
    result.corrected_ecc ^= 0x80u;
    return result;
}

ZoneLayout ZoneLayout::withTotalSize(ZoneType type,
                                     std::uint64_t offset,
                                     std::size_t total_size) {
    ZoneLayout layout;
    layout.type = type;
    layout.offset = offset;
    layout.total_size = total_size;
    if (total_size > kPersistentHeaderSize) {
        const std::size_t usable = total_size - kPersistentHeaderSize;
        const std::size_t blocks =
            usable / (kEccBlockSize + kEccBytesPerBlock);
        layout.data_capacity = blocks * kEccBlockSize;
    }
    return layout;
}

ImageConfig ImageConfig::makeLinear(
    const std::vector<std::pair<ZoneType, std::size_t>>& sizes) {
    ImageConfig config;
    std::uint64_t cursor = 0;
    config.zones.reserve(sizes.size());
    for (const auto& entry : sizes) {
        config.zones.push_back(
            ZoneLayout::withTotalSize(entry.first, cursor, entry.second));
        cursor += entry.second;
    }
    return config;
}

const ZoneResult* RecoveryReport::findZone(std::size_t index) const {
    if (index >= zones.size()) {
        return nullptr;
    }
    return &zones[index];
}

RecoveryEngine::RecoveryEngine(ImageConfig config) : config_(std::move(config)) {}

const ImageConfig& RecoveryEngine::config() const noexcept {
    return config_;
}

RecoveryReport RecoveryEngine::recover(const std::uint8_t* image,
                                       std::size_t image_size) const {
    RecoveryReport report;
    report.zones.reserve(config_.zones.size());

    for (std::size_t zone_index = 0; zone_index < config_.zones.size();
         ++zone_index) {
        const ZoneLayout& layout = config_.zones[zone_index];
        ZoneResult result;
        result.zone_index = zone_index;
        result.type = layout.type;
        result.offset = layout.offset;
        result.total_size = layout.total_size;
        result.data_capacity = layout.data_capacity;

        const bool geometry_ok =
            layout.data_capacity >= kEccBlockSize &&
            layout.offset <= image_size &&
            layout.total_size <= image_size - layout.offset &&
            layout.total_size ==
                kPersistentHeaderSize + layout.data_capacity +
                    layout.data_capacity / kEccBlockSize;
        if (!geometry_ok) {
            result.dirty = true; // Region cannot describe a legal ring.
            report.zones.push_back(std::move(result));
            continue;
        }

        const std::uint8_t* raw = image + layout.offset;
        const PersistentHeader header = parsePersistentHeader(raw);
        if (header.magic != kPersistentRamMagic) {
            result.dirty = true; // Stale/residual region; neighbors stay valid.
            report.zones.push_back(std::move(result));
            continue;
        }

        result.present = true;
        if (header.size == 0) {
            result.empty = true;
            report.zones.push_back(std::move(result));
            continue;
        }

        const std::size_t capacity = layout.data_capacity;
        if (header.start >= capacity || header.size > capacity) {
            result.dirty = true; // Out-of-range ring pointers.
            report.zones.push_back(std::move(result));
            continue;
        }

        result.start = header.start;
        result.size = header.size;

        const std::uint8_t* data_base = raw + kPersistentHeaderSize;
        const std::uint8_t* ecc_base = data_base + capacity;
        const std::size_t block_count = capacity / kEccBlockSize;

        // Work on a private copy: the reserved memory image stays read-only.
        std::vector<std::uint8_t> working(data_base, data_base + capacity);
        std::vector<std::uint8_t> ecc_copy(ecc_base,
                                           ecc_base + block_count);

        const std::vector<std::size_t> live_blocks =
            intervalBlocks(capacity, header.start, header.size);
        std::vector<bool> live(block_count, false);
        for (std::size_t block : live_blocks) {
            live[block] = true;
        }

        result.counters.blocks_total = block_count;
        for (std::size_t block = 0; block < block_count; ++block) {
            if (!live[block]) {
                continue; // Untouched blocks never influence the counters.
            }
            const EccDecodeResult decoded =
                decodeEcc(loadBlock(working.data(), block), ecc_copy[block]);
            switch (decoded.status) {
            case EccDecodeResult::Status::kClean:
                ++result.counters.blocks_clean;
                break;
            case EccDecodeResult::Status::kCorrected:
                ++result.counters.single_bit_corrected;
                storeBlock(working.data(), block, decoded.corrected_data);
                ecc_copy[block] = decoded.corrected_ecc;
                break;
            case EccDecodeResult::Status::kUncorrectable:
                ++result.counters.double_bit_errors;
                result.corrupt_blocks.push_back(block);
                std::memset(working.data() + block * kEccBlockSize, 0,
                            kEccBlockSize);
                break;
            }
        }

        // Unwrap the circular stream into linear logical order.
        result.payload.resize(header.size);
        const std::size_t tail =
            std::min<std::size_t>(header.size, capacity - header.start);
        std::memcpy(result.payload.data(),
                    working.data() + header.start, tail);
        if (tail < header.size) {
            std::memcpy(result.payload.data() + tail, working.data(),
                        header.size - tail);
        }

        if (layout.type == ZoneType::kDmesg) {
            std::size_t cursor_logical = 0;
            while (cursor_logical + kDmesgRecordHeaderSize <=
                   result.payload.size()) {
                const std::uint8_t* record =
                    result.payload.data() + cursor_logical;
                const DmesgRecordHeader record_header =
                    DmesgRecordHeader::parse(record);
                if (record_header.magic != kDmesgRecordMagic) {
                    break; // Trailing padding or unparseable residue.
                }

                const std::size_t record_end =
                    cursor_logical + kDmesgRecordHeaderSize +
                    record_header.payload_length;
                if (record_end > result.payload.size()) {
                    break;
                }

                const bool header_corrupt = intervalTouchesCorrupt(
                    capacity, header.start, cursor_logical,
                    kDmesgRecordHeaderSize, result.corrupt_blocks);

                DmesgFragment fragment;
                fragment.zone_index = zone_index;
                fragment.crash_id = record_header.crash_id;
                fragment.timestamp_ns = record_header.timestamp_ns;
                fragment.fragment_no = record_header.fragment_no;
                fragment.fragment_total = record_header.fragment_total;
                fragment.payload_length = record_header.payload_length;
                fragment.header_corrupt = header_corrupt;

                const std::size_t body_begin =
                    cursor_logical + kDmesgRecordHeaderSize;
                fragment.body_corrupt = intervalTouchesCorrupt(
                    capacity, header.start, body_begin,
                    record_header.payload_length, result.corrupt_blocks);

                fragment.text.assign(
                    reinterpret_cast<const char*>(
                        result.payload.data() + body_begin),
                    record_header.payload_length);
                report.fragments.push_back(std::move(fragment));
                cursor_logical = record_end;
            }
        }

        report.totals.blocks_total += result.counters.blocks_total;
        report.totals.blocks_clean += result.counters.blocks_clean;
        report.totals.single_bit_corrected +=
            result.counters.single_bit_corrected;
        report.totals.double_bit_errors +=
            result.counters.double_bit_errors;
        report.zones.push_back(std::move(result));
    }

    // Group dmesg fragments by crash, then order by time and fragment number.
    std::map<std::uint32_t, CrashReport> grouped;
    for (const DmesgFragment& fragment : report.fragments) {
        CrashReport& crash = grouped[fragment.crash_id];
        crash.crash_id = fragment.crash_id;
        if (crash.timestamp_ns == 0) {
            crash.timestamp_ns = fragment.timestamp_ns;
        }
        crash.fragments.push_back(fragment);
    }

    report.crashes.reserve(grouped.size());
    for (auto& entry : grouped) {
        CrashReport& crash = entry.second;
        std::sort(crash.fragments.begin(), crash.fragments.end(),
                  [](const DmesgFragment& left,
                     const DmesgFragment& right) {
                      if (left.fragment_no != right.fragment_no) {
                          return left.fragment_no < right.fragment_no;
                      }
                      return left.zone_index < right.zone_index;
                  });
        crash.fragments.erase(
            std::unique(crash.fragments.begin(), crash.fragments.end(),
                        [](const DmesgFragment& left,
                           const DmesgFragment& right) {
                            return left.fragment_no == right.fragment_no;
                        }),
            crash.fragments.end());

        bool complete = !crash.fragments.empty();
        std::uint32_t expected_total = 0;
        std::uint32_t expected_no = 0;
        for (const DmesgFragment& fragment : crash.fragments) {
            if (fragment.fragment_no != expected_no) {
                complete = false;
            }
            ++expected_no;
            expected_total =
                std::max(expected_total, fragment.fragment_total);
        }
        if (expected_no != expected_total || expected_total == 0) {
            complete = false;
        }
        crash.complete = complete;

        for (const DmesgFragment& fragment : crash.fragments) {
            crash.reassembled_text.append(fragment.text);
        }
        report.crashes.push_back(std::move(crash));
    }
    std::sort(report.crashes.begin(), report.crashes.end(),
              [](const CrashReport& left, const CrashReport& right) {
                  if (left.timestamp_ns != right.timestamp_ns) {
                      return left.timestamp_ns < right.timestamp_ns;
                  }
                  return left.crash_id < right.crash_id;
              });

    return report;
}

} // namespace ramoops
