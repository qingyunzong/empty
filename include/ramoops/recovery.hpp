#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ramoops {

// Linux persistent_ram_zone header signature: "DBGC" (little endian 0x43474244).
inline constexpr std::uint32_t kPersistentRamMagic = 0x43474244u;
inline constexpr std::size_t kPersistentHeaderSize = 12u;

// (72, 64) SECDED extended Hamming: 8 data bytes per code word.
inline constexpr std::size_t kEccBlockSize = 8u;
inline constexpr std::size_t kEccBytesPerBlock = 1u;

// Dmesg record framing used for multi-crash fragment reassembly.
// The four ASCII characters "DMGR" are stored little endian as 0x52474d44.
inline constexpr std::uint32_t kDmesgRecordMagic = 0x52474d44u;
inline constexpr std::size_t kDmesgRecordHeaderSize = 32u;

enum class ZoneType : std::uint8_t {
    kDmesg = 0,
    kConsole = 1,
    kFtrace = 2,
};

const char* zoneTypeName(ZoneType type);

// One persistent ring region. Total region size is data_capacity + header +
// (data_capacity / 8) ECC bytes.
struct ZoneLayout {
    ZoneType type = ZoneType::kDmesg;
    std::uint64_t offset = 0;
    std::size_t total_size = 0;
    std::size_t data_capacity = 0;

    static ZoneLayout withTotalSize(ZoneType type,
                                    std::uint64_t offset,
                                    std::size_t total_size);
};

struct ImageConfig {
    std::vector<ZoneLayout> zones;

    // Convenience builder: pack zones back-to-back starting at image offset 0.
    static ImageConfig makeLinear(const std::vector<std::pair<ZoneType, std::size_t>>& sizes);
};

struct EccCounters {
    std::uint64_t blocks_total = 0;
    std::uint64_t blocks_clean = 0;
    std::uint64_t single_bit_corrected = 0;
    std::uint64_t double_bit_errors = 0;
};

struct ZoneResult {
    std::size_t zone_index = 0;
    ZoneType type = ZoneType::kDmesg;
    std::uint64_t offset = 0;
    std::size_t total_size = 0;
    bool present = false;       // Valid persistent header found.
    bool empty = false;         // Header valid but size == 0.
    bool dirty = false;         // Header invalid or ring pointers out of range.
    std::uint32_t start = 0;
    std::uint32_t size = 0;
    std::size_t data_capacity = 0;
    std::vector<std::uint8_t> payload;       // Unwrapped logical byte stream.
    std::vector<std::size_t> corrupt_blocks; // Physical block indexes with DUE.
    EccCounters counters{};
};

struct DmesgFragment {
    std::size_t zone_index = 0;
    std::uint32_t crash_id = 0;
    std::uint64_t timestamp_ns = 0;
    std::uint32_t fragment_no = 0;
    std::uint32_t fragment_total = 0;
    std::uint32_t payload_length = 0;
    bool header_corrupt = false;
    bool body_corrupt = false;
    std::string text;
};

struct CrashReport {
    std::uint32_t crash_id = 0;
    std::uint64_t timestamp_ns = 0;
    std::vector<DmesgFragment> fragments; // Sorted by fragment number.
    std::string reassembled_text;
    bool complete = false;
};

struct RecoveryReport {
    std::vector<ZoneResult> zones;
    std::vector<DmesgFragment> fragments;
    std::vector<CrashReport> crashes;
    EccCounters totals{};

    const ZoneResult* findZone(std::size_t index) const;
};

// (72, 64) SECDED extended Hamming primitives.
// Code word positions 1..64 hold the 64 data bits, positions 65..71 the
// Hamming parity bits and position 72 the overall (extended) parity bit.
std::uint8_t encodeEcc(std::uint64_t data);

struct EccDecodeResult {
    enum class Status { kClean, kCorrected, kUncorrectable };
    Status status = Status::kClean;
    std::uint64_t corrected_data = 0;
    std::uint8_t corrected_ecc = 0;
    std::size_t corrected_bit = 0; // 1..72 when a single bit was flipped.
};

EccDecodeResult decodeEcc(std::uint64_t data, std::uint8_t ecc);

// Little-endian serialization helpers, also used by fixture builders.
void storeLe16(std::uint8_t* dst, std::uint16_t value);
void storeLe32(std::uint8_t* dst, std::uint32_t value);
void storeLe64(std::uint8_t* dst, std::uint64_t value);

// Persistent ring header layout (persistent_ram_buffer), always little endian.
struct PersistentHeader {
    std::uint32_t magic = 0;
    std::uint32_t start = 0;
    std::uint32_t size = 0;
};

PersistentHeader parsePersistentHeader(const std::uint8_t* raw);
void storePersistentHeader(std::uint8_t* raw,
                           std::uint32_t magic,
                           std::uint32_t start,
                           std::uint32_t size);

// Dmesg record header, little endian.
struct DmesgRecordHeader {
    std::uint32_t magic = kDmesgRecordMagic;
    std::uint32_t crash_id = 0;
    std::uint64_t timestamp_ns = 0;
    std::uint32_t fragment_no = 0;
    std::uint32_t fragment_total = 0;
    std::uint32_t payload_length = 0;
    std::uint32_t reserved = 0;

    static DmesgRecordHeader parse(const std::uint8_t* raw);
};

// Recovery engine. The input image is treated as read-only; every decoded
// byte stream lives inside the returned report.
class RecoveryEngine {
public:
    explicit RecoveryEngine(ImageConfig config);

    const ImageConfig& config() const noexcept;

    RecoveryReport recover(const std::uint8_t* image, std::size_t image_size) const;

private:
    ImageConfig config_;
};

} // namespace ramoops
