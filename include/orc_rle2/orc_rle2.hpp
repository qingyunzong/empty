#ifndef ORC_RLE2_ORC_RLE2_HPP
#define ORC_RLE2_ORC_RLE2_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace orc_rle2 {

class CodecError : public std::runtime_error {
public:
    explicit CodecError(const std::string& message) : std::runtime_error(message) {}
};

enum class Mode : std::uint8_t {
    ShortRepeat = 0,
    Direct = 1,
    PatchedBase = 2,
    Delta = 3
};

enum class Signedness : std::uint8_t {
    Unsigned,
    Signed
};

enum class WidthPolicy : std::uint8_t {
    Compact,
    Aligned
};

inline constexpr std::uint32_t kMinShortRepeatCount = 3;
inline constexpr std::uint32_t kMaxShortRepeatCount = 10;
inline constexpr std::uint32_t kMaxDirectRunValues = 512;
inline constexpr std::uint32_t kMaxPatchListLength = 31;
inline constexpr std::uint32_t kMaxByteRleLiteralLength = 128;
inline constexpr std::uint32_t kMaxByteRleRunLength = 130;

const std::array<std::uint8_t, 32>& width_table() noexcept;
std::uint8_t width_code_for_bits(std::uint32_t bits,
                                 WidthPolicy policy = WidthPolicy::Compact);
std::uint32_t width_bits_for_code(std::uint8_t code, bool delta_width = false);
std::uint32_t closest_fixed_bits(std::uint32_t bits);
std::uint32_t aligned_fixed_bits(std::uint32_t bits);

std::vector<std::uint8_t> encode_byte_rle1(const std::vector<std::uint8_t>& input);
std::vector<std::uint8_t> decode_byte_rle1(const std::vector<std::uint8_t>& input);

std::vector<std::uint8_t> encode_present_stream(const std::vector<std::uint8_t>& present);
std::vector<std::uint8_t> decode_present_stream(const std::vector<std::uint8_t>& present);
std::vector<bool> decode_present_bits(const std::vector<std::uint8_t>& present);

std::vector<std::uint8_t> encode_short_repeat_unsigned(std::uint64_t value,
                                                       std::uint32_t count);
std::vector<std::uint8_t> encode_short_repeat_signed(std::int64_t value,
                                                     std::uint32_t count);

std::vector<std::uint8_t> encode_direct_unsigned(
    const std::vector<std::uint64_t>& values,
    WidthPolicy policy = WidthPolicy::Aligned);
std::vector<std::uint8_t> encode_direct_signed(
    const std::vector<std::int64_t>& values,
    WidthPolicy policy = WidthPolicy::Aligned);
std::vector<std::uint8_t> encode_direct_packed(const std::vector<std::uint64_t>& values,
                                                std::uint32_t width_bits);

struct PatchedBaseOptions {
    std::uint32_t low_width_bits = 0;
    WidthPolicy width_policy = WidthPolicy::Compact;
    bool emit_zero_continuation = true;
};

std::vector<std::uint8_t> encode_patched_base_unsigned(
    const std::vector<std::uint64_t>& values,
    const PatchedBaseOptions& options = {});
std::vector<std::uint8_t> encode_patched_base_signed(
    const std::vector<std::int64_t>& values,
    const PatchedBaseOptions& options = {});

struct DeltaOptions {
    WidthPolicy width_policy = WidthPolicy::Aligned;
    bool allow_fixed_step = true;
};

std::vector<std::uint8_t> encode_delta_unsigned(
    const std::vector<std::uint64_t>& values,
    const DeltaOptions& options = {});
std::vector<std::uint8_t> encode_delta_signed(
    const std::vector<std::int64_t>& values,
    const DeltaOptions& options = {});

struct PatchRecord {
    std::uint32_t gap = 0;
    std::uint64_t patch = 0;
    std::uint32_t packed_bits = 0;
};

struct DecodedRun {
    Mode mode = Mode::Direct;
    std::uint32_t count = 0;
    std::size_t consumed_bytes = 0;
    std::vector<std::uint64_t> values;
    std::vector<PatchRecord> patches;
};

DecodedRun decode_next_run(const std::vector<std::uint8_t>& stream,
                           std::size_t offset = 0,
                           Signedness signedness = Signedness::Unsigned);

std::vector<std::uint64_t> decode_rle_v2_unsigned(
    const std::vector<std::uint8_t>& stream);
std::vector<std::int64_t> decode_rle_v2_signed(
    const std::vector<std::uint8_t>& stream);

struct SelectorOptions {
    std::uint32_t block_size = kMaxDirectRunValues;
    WidthPolicy width_policy = WidthPolicy::Aligned;
    bool enable_short_repeat = true;
    bool enable_direct = true;
    bool enable_patched_base = true;
    bool enable_delta = true;
};

struct StreamReport {
    std::vector<Mode> modes;
    std::vector<std::size_t> run_bytes;
    std::size_t input_values = 0;
};

std::vector<std::uint8_t> encode_stream_unsigned(
    const std::vector<std::uint64_t>& values,
    const SelectorOptions& options = {},
    StreamReport* report = nullptr);
std::vector<std::uint8_t> encode_stream_signed(
    const std::vector<std::int64_t>& values,
    const SelectorOptions& options = {},
    StreamReport* report = nullptr);

struct NullableInt64Column {
    std::vector<std::uint8_t> present;
    std::vector<std::uint8_t> data;
};

NullableInt64Column encode_nullable_i64(
    const std::vector<std::optional<std::int64_t>>& column,
    const SelectorOptions& options = {});
std::vector<std::optional<std::int64_t>> decode_nullable_i64(
    const std::vector<std::uint8_t>& present_stream,
    const std::vector<std::uint8_t>& data_stream);

NullableInt64Column encode_presented_i64(
    const std::vector<std::int64_t>& values,
    const std::vector<std::uint8_t>& present,
    const SelectorOptions& options = {});

struct NullableUInt64Column {
    std::vector<std::uint8_t> present;
    std::vector<std::uint8_t> data;
};

NullableUInt64Column encode_nullable_u64(
    const std::vector<std::optional<std::uint64_t>>& column,
    const SelectorOptions& options = {});
std::vector<std::optional<std::uint64_t>> decode_nullable_u64(
    const std::vector<std::uint8_t>& present_stream,
    const std::vector<std::uint8_t>& data_stream);

NullableUInt64Column encode_presented_u64(
    const std::vector<std::uint64_t>& values,
    const std::vector<std::uint8_t>& present,
    const SelectorOptions& options = {});

}  // namespace orc_rle2

#endif
