#include "orc_rle2/orc_rle2.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace orc_rle2 {

namespace {

constexpr std::array<std::uint8_t, 32> kWidthTable = {
    1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
    17, 18, 19, 20, 21, 22, 23, 24, 26, 28, 30, 32, 40, 48, 56, 64};

constexpr std::array<std::uint32_t, 11> kAlignedWidths = {
    1, 2, 4, 8, 16, 24, 32, 40, 48, 56, 64};

std::uint32_t bit_length(std::uint64_t value) noexcept {
    std::uint32_t result = 0;
    while (value != 0) {
        ++result;
        value >>= 1;
    }
    return result;
}

std::int64_t bits_to_signed(std::uint64_t bits) noexcept {
    std::int64_t value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::uint64_t signed_to_bits(std::int64_t value) noexcept {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

std::uint64_t zigzag_encode_signed(std::int64_t value) noexcept {
    return (signed_to_bits(value) << 1) ^
           static_cast<std::uint64_t>(value >> 63);
}

std::uint64_t zigzag_encode_bits(std::uint64_t bits) noexcept {
    return zigzag_encode_signed(bits_to_signed(bits));
}

std::uint64_t zigzag_decode_bits(std::uint64_t encoded) noexcept {
    return (encoded >> 1) ^ (0ULL - (encoded & 1ULL));
}

std::uint32_t unsigned_byte_width(std::uint64_t value) noexcept {
    return std::max<std::uint32_t>(1, (bit_length(value) + 7U) / 8U);
}

std::uint32_t signed_base_byte_width(std::int64_t value) noexcept {
    const std::uint64_t bits = signed_to_bits(value);
    for (std::uint32_t byte_count = 1; byte_count <= 8; ++byte_count) {
        if (byte_count == 8) {
            return 8;
        }

        const std::uint32_t width_bits = 8U * byte_count;
        const std::uint64_t mask = (1ULL << width_bits) - 1ULL;
        const std::uint64_t truncated = bits & mask;
        const bool sign_bit_set =
            (truncated & (1ULL << (width_bits - 1U))) != 0;
        const std::uint64_t extended =
            sign_bit_set ? (truncated | ~mask) : truncated;
        if (extended == bits) {
            return byte_count;
        }
    }
    return 8;
}

std::uint8_t table_code_for_width(std::uint32_t width_bits) {
    for (std::uint8_t code = 0; code < kWidthTable.size(); ++code) {
        if (kWidthTable[code] == width_bits) {
            return code;
        }
    }
    throw CodecError("width is not present in the ORC 5-bit width table");
}

std::uint32_t compact_width_for_bits(std::uint32_t needed_bits) {
    if (needed_bits == 0) {
        return 1;
    }
    for (const std::uint8_t width : kWidthTable) {
        if (width >= needed_bits) {
            return width;
        }
    }
    throw CodecError("bit width exceeds 64");
}

std::uint32_t aligned_width_for_bits(std::uint32_t needed_bits) {
    if (needed_bits == 0) {
        return 1;
    }
    for (const std::uint32_t width : kAlignedWidths) {
        if (width >= needed_bits) {
            return width;
        }
    }
    throw CodecError("bit width exceeds 64");
}

std::uint64_t low_bits_mask(std::uint32_t width_bits) {
    if (width_bits >= 64) {
        return ~0ULL;
    }
    return (1ULL << width_bits) - 1ULL;
}

class BitWriter {
public:
    void write_bits(std::uint64_t value, std::uint32_t bit_count) {
        if (bit_count == 0) {
            return;
        }
        if (bit_count > 64) {
            throw CodecError("cannot write more than 64 bits");
        }

        for (std::int32_t index = static_cast<std::int32_t>(bit_count) - 1;
             index >= 0; --index) {
            const std::size_t byte_index = bit_position_ / 8U;
            const unsigned bit_in_byte =
                7U - static_cast<unsigned>(bit_position_ & 7U);
            if (byte_index >= bytes_.size()) {
                bytes_.push_back(0);
            }
            if (((value >> static_cast<unsigned>(index)) & 1ULL) != 0) {
                bytes_[byte_index] |=
                    static_cast<std::uint8_t>(1U << bit_in_byte);
            }
            ++bit_position_;
        }
    }

    void write_u8(std::uint8_t value) {
        write_bits(value, 8);
    }

    void write_be(std::uint64_t value, std::uint32_t byte_count) {
        if (byte_count == 0 || byte_count > 8) {
            throw CodecError("big-endian byte width must be in [1, 8]");
        }
        for (std::uint32_t index = 0; index < byte_count; ++index) {
            const std::uint32_t shift = 8U * (byte_count - index - 1U);
            write_bits((value >> shift) & 0xFFULL, 8);
        }
    }

    void align_to_byte() {
        while ((bit_position_ & 7U) != 0) {
            write_bits(0, 1);
        }
    }

    std::vector<std::uint8_t> finish() {
        align_to_byte();
        return std::move(bytes_);
    }

    std::size_t bit_position() const noexcept {
        return bit_position_;
    }

private:
    std::vector<std::uint8_t> bytes_;
    std::size_t bit_position_ = 0;
};

class BitReader {
public:
    BitReader(const std::uint8_t* data, std::size_t size)
        : data_(data), size_(size) {}

    BitReader(const std::vector<std::uint8_t>& stream, std::size_t offset)
        : data_(stream.data() + offset), size_(stream.size() - offset) {
        if (offset > stream.size()) {
            throw CodecError("run offset is outside the stream");
        }
    }

    std::uint64_t read_bits(std::uint32_t bit_count) {
        if (bit_count == 0) {
            return 0;
        }
        if (bit_count > 64) {
            throw CodecError("cannot read more than 64 bits");
        }

        std::uint64_t result = 0;
        for (std::uint32_t index = 0; index < bit_count; ++index) {
            const std::size_t byte_index = bit_position_ / 8U;
            const unsigned bit_in_byte =
                7U - static_cast<unsigned>(bit_position_ & 7U);
            if (byte_index >= size_) {
                throw CodecError("truncated RLEv2 bit stream");
            }
            const std::uint64_t bit =
                (data_[byte_index] >> bit_in_byte) & 1ULL;
            result = (result << 1) | bit;
            ++bit_position_;
        }
        return result;
    }

    std::uint8_t read_u8() {
        return static_cast<std::uint8_t>(read_bits(8));
    }

    std::uint64_t read_be(std::uint32_t byte_count) {
        if (byte_count == 0 || byte_count > 8) {
            throw CodecError("big-endian byte width must be in [1, 8]");
        }

        std::uint64_t result = 0;
        for (std::uint32_t index = 0; index < byte_count; ++index) {
            result = (result << 8) | read_u8();
        }
        return result;
    }

    void align_to_byte() {
        while ((bit_position_ & 7U) != 0) {
            read_bits(1);
        }
    }

    std::size_t bit_position() const noexcept {
        return bit_position_;
    }

private:
    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t bit_position_ = 0;
};

void write_leb128(BitWriter& writer, std::uint64_t value) {
    while (true) {
        std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7FULL);
        value >>= 7;
        if (value != 0) {
            byte = static_cast<std::uint8_t>(byte | 0x80U);
        }
        writer.write_u8(byte);
        if (value == 0) {
            break;
        }
    }
}

std::uint64_t read_leb128(BitReader& reader) {
    std::uint64_t result = 0;
    std::uint32_t shift = 0;
    for (std::uint32_t index = 0; index < 10; ++index) {
        const std::uint8_t byte = reader.read_u8();
        const std::uint64_t payload = byte & 0x7FULL;

        if (shift == 63U && payload > 1U) {
            throw CodecError("LEB128 value exceeds 64 bits");
        }
        result |= payload << shift;

        if ((byte & 0x80U) == 0) {
            return result;
        }
        shift += 7U;
    }
    throw CodecError("LEB128 continuation sequence is too long");
}

void validate_run_count(std::size_t count) {
    if (count == 0 || count > kMaxDirectRunValues) {
        throw CodecError("RLEv2 run length must be in [1, 512]");
    }
}

std::vector<std::uint8_t> encode_short_repeat_pattern(
    std::uint64_t pattern, std::uint32_t count, Signedness signedness) {
    if (count < kMinShortRepeatCount || count > kMaxShortRepeatCount) {
        throw CodecError("SHORT_REPEAT count must be in [3, 10]");
    }
    if (signedness == Signedness::Signed) {
        pattern = zigzag_encode_bits(pattern);
    }

    const std::uint32_t value_bytes = unsigned_byte_width(pattern);
    if (value_bytes > 8) {
        throw CodecError("SHORT_REPEAT value requires more than 8 bytes");
    }

    BitWriter writer;
    const std::uint8_t header = static_cast<std::uint8_t>(
        (static_cast<std::uint32_t>(Mode::ShortRepeat) << 6) |
        ((value_bytes - 1U) << 3) | (count - kMinShortRepeatCount));
    writer.write_u8(header);
    writer.write_be(pattern, value_bytes);
    return writer.finish();
}

std::vector<std::uint8_t> encode_direct_patterns(
    const std::vector<std::uint64_t>& patterns,
    Signedness signedness,
    WidthPolicy policy) {
    validate_run_count(patterns.size());

    std::vector<std::uint64_t> packed_values;
    const std::vector<std::uint64_t>* values = &patterns;
    if (signedness == Signedness::Signed) {
        packed_values.reserve(patterns.size());
        for (const std::uint64_t pattern : patterns) {
            packed_values.push_back(zigzag_encode_bits(pattern));
        }
        values = &packed_values;
    }

    std::uint32_t needed_bits = 0;
    for (const std::uint64_t value : *values) {
        needed_bits = std::max(needed_bits, bit_length(value));
    }
    const std::uint32_t width_bits =
        policy == WidthPolicy::Aligned ? aligned_width_for_bits(needed_bits)
                                      : compact_width_for_bits(needed_bits);
    const std::uint8_t width_code = table_code_for_width(width_bits);

    BitWriter writer;
    const std::uint16_t header = static_cast<std::uint16_t>(
        (static_cast<std::uint32_t>(Mode::Direct) << 14) |
        (static_cast<std::uint32_t>(width_code) << 9) |
        static_cast<std::uint32_t>(patterns.size() - 1U));
    writer.write_bits(header, 16);
    for (const std::uint64_t value : *values) {
        writer.write_bits(value, width_bits);
    }
    return writer.finish();
}

struct PlannedPatch {
    std::uint32_t gap;
    std::uint64_t patch;
};

std::vector<std::uint8_t> encode_patched_base_raw(
    const std::vector<std::uint64_t>& patterns,
    Signedness signedness,
    const PatchedBaseOptions& options) {
    validate_run_count(patterns.size());
    const std::uint32_t count = static_cast<std::uint32_t>(patterns.size());

    std::uint64_t base = 0;
    std::uint32_t base_bytes = 1;
    if (signedness == Signedness::Signed) {
        std::int64_t minimum = std::numeric_limits<std::int64_t>::max();
        for (const std::uint64_t pattern : patterns) {
            minimum = std::min(minimum, bits_to_signed(pattern));
        }
        base = signed_to_bits(minimum);
        base_bytes = signed_base_byte_width(minimum);
    } else {
        base = *std::min_element(patterns.begin(), patterns.end());
        base_bytes = unsigned_byte_width(base);
    }

    std::vector<std::uint64_t> adjusted(count);
    std::vector<std::uint32_t> widths(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        adjusted[index] = patterns[index] - base;
        widths[index] = bit_length(adjusted[index]);
    }

    std::uint32_t low_width = 1;
    std::uint32_t low_code = 0;
    if (options.low_width_bits != 0) {
        low_width = compact_width_for_bits(options.low_width_bits);
        low_code = table_code_for_width(low_width);
    } else {
        std::vector<std::uint32_t> sorted_widths = widths;
        std::sort(sorted_widths.begin(), sorted_widths.end());
        const std::uint32_t rank =
            (95U * count + 99U) / 100U;
        const std::uint32_t percentile_width =
            sorted_widths[std::max<std::uint32_t>(1U, rank) - 1U];
        low_width = options.width_policy == WidthPolicy::Aligned
                        ? aligned_width_for_bits(percentile_width)
                        : compact_width_for_bits(percentile_width);
        low_code = table_code_for_width(low_width);
    }

    const std::uint64_t low_mask = low_bits_mask(low_width);
    std::vector<std::uint64_t> high_patches;
    std::vector<std::uint32_t> patch_targets;
    std::uint32_t maximum_patch_bits = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (low_width < 64 && (adjusted[index] >> low_width) != 0) {
            const std::uint64_t high = adjusted[index] >> low_width;
            patch_targets.push_back(index);
            high_patches.push_back(high);
            maximum_patch_bits = std::max(maximum_patch_bits, bit_length(high));
        }
    }

    const std::uint32_t patch_width =
        maximum_patch_bits == 0 ? 1 : compact_width_for_bits(maximum_patch_bits);
    const std::uint8_t patch_code = table_code_for_width(patch_width);

    std::vector<PlannedPatch> wire_patches;
    std::int64_t previous_index = -1;
    for (std::size_t event = 0; event < patch_targets.size(); ++event) {
        const std::uint32_t target = patch_targets[event];
        std::uint64_t skipped =
            static_cast<std::uint64_t>(target) -
            static_cast<std::uint64_t>(previous_index + 1);

        while (options.emit_zero_continuation && skipped > 255U) {
            wire_patches.push_back({255U, 0});
            previous_index += 256;
            skipped = static_cast<std::uint64_t>(target) -
                      static_cast<std::uint64_t>(previous_index + 1);
        }

        if (skipped > 0xFFFFFFFFULL) {
            throw CodecError("PATCHED_BASE gap exceeds 32 bits");
        }
        wire_patches.push_back(
            {static_cast<std::uint32_t>(skipped), high_patches[event]});
        previous_index = static_cast<std::int64_t>(target);
    }

    if (wire_patches.size() > kMaxPatchListLength) {
        throw CodecError("PATCHED_BASE patch list exceeds 31 entries");
    }

    std::uint32_t gap_width = 1;
    for (const PlannedPatch& patch : wire_patches) {
        gap_width = std::max(gap_width, bit_length(patch.gap));
    }
    if (gap_width > 8) {
        throw CodecError("PATCHED_BASE gap width exceeds 8 bits");
    }

    const std::uint32_t combined_width =
        compact_width_for_bits(gap_width + patch_width);
    if (gap_width + patch_width > 64) {
        throw CodecError("PATCHED_BASE gap and patch widths exceed 64 bits");
    }

    BitWriter writer;
    const std::uint32_t header =
        (static_cast<std::uint32_t>(Mode::PatchedBase) << 30) |
        (static_cast<std::uint32_t>(low_code) << 25) |
        (static_cast<std::uint32_t>(count - 1U) << 16) |
        (static_cast<std::uint32_t>(base_bytes - 1U) << 13) |
        (static_cast<std::uint32_t>(patch_code) << 8) |
        (static_cast<std::uint32_t>(gap_width - 1U) << 5) |
        static_cast<std::uint32_t>(wire_patches.size());
    writer.write_bits(header, 32);
    writer.write_be(base, base_bytes);

    for (const std::uint64_t adjusted_value : adjusted) {
        writer.write_bits(adjusted_value & low_mask, low_width);
    }
    writer.align_to_byte();

    for (const PlannedPatch& patch : wire_patches) {
        const std::uint64_t combined =
            (static_cast<std::uint64_t>(patch.gap) << patch_width) |
            patch.patch;
        writer.write_bits(combined, combined_width);
    }

    return writer.finish();
}

std::vector<std::uint8_t> encode_delta_raw(
    const std::vector<std::uint64_t>& patterns,
    Signedness signedness,
    const DeltaOptions& options) {
    validate_run_count(patterns.size());
    const std::uint32_t count = static_cast<std::uint32_t>(patterns.size());
    if (count < 2) {
        throw CodecError("DELTA requires at least two values");
    }

    bool is_increasing = true;
    bool is_decreasing = true;
    for (std::uint32_t index = 1; index < count; ++index) {
        if (signedness == Signedness::Signed) {
            const std::int64_t previous = bits_to_signed(patterns[index - 1]);
            const std::int64_t current = bits_to_signed(patterns[index]);
            is_increasing = is_increasing && current >= previous;
            is_decreasing = is_decreasing && current <= previous;
        } else {
            is_increasing = is_increasing && patterns[index] >= patterns[index - 1];
            is_decreasing = is_decreasing && patterns[index] <= patterns[index - 1];
        }
    }
    if (!is_increasing && !is_decreasing) {
        throw CodecError("DELTA requires a monotonic sequence");
    }
    if (patterns[1] == patterns[0]) {
        throw CodecError("DELTA requires different first two values");
    }

    const std::uint64_t first_delta_bits = patterns[1] - patterns[0];
    const std::uint64_t first_delta_zz = zigzag_encode_bits(first_delta_bits);
    const bool decreasing = (first_delta_zz & 1ULL) != 0;

    bool fixed_step = options.allow_fixed_step;
    for (std::uint32_t index = 2; index < count; ++index) {
        if ((patterns[index] - patterns[index - 1]) != first_delta_bits) {
            fixed_step = false;
            break;
        }
    }

    BitWriter writer;
    std::uint8_t width_code = 0;
    std::uint32_t delta_width = 0;
    std::vector<std::uint64_t> packed_deltas;
    if (!fixed_step) {
        packed_deltas.reserve(count - 2U);
        std::uint32_t maximum_bits = 0;
        for (std::uint32_t index = 2; index < count; ++index) {
            const std::uint64_t difference = patterns[index] - patterns[index - 1];
            const std::uint64_t magnitude =
                decreasing ? (0ULL - difference) : difference;
            packed_deltas.push_back(magnitude);
            maximum_bits = std::max(maximum_bits, bit_length(magnitude));
        }

        delta_width = options.width_policy == WidthPolicy::Aligned
                          ? aligned_width_for_bits(maximum_bits)
                          : compact_width_for_bits(maximum_bits);
        width_code = table_code_for_width(delta_width);

        const std::uint16_t header = static_cast<std::uint16_t>(
            (static_cast<std::uint32_t>(Mode::Delta) << 14) |
            (static_cast<std::uint32_t>(width_code) << 9) |
            static_cast<std::uint32_t>(count - 1U));
        writer.write_bits(header, 16);
    } else {
        const std::uint16_t header = static_cast<std::uint16_t>(
            (static_cast<std::uint32_t>(Mode::Delta) << 14) |
            (0U << 9) | static_cast<std::uint32_t>(count - 1U));
        writer.write_bits(header, 16);
    }

    if (signedness == Signedness::Signed) {
        write_leb128(writer, zigzag_encode_bits(patterns[0]));
    } else {
        write_leb128(writer, patterns[0]);
    }
    write_leb128(writer, first_delta_zz);

    if (!fixed_step) {
        for (const std::uint64_t delta : packed_deltas) {
            writer.write_bits(delta, delta_width);
        }
    }

    return writer.finish();
}

struct Candidate {
    std::vector<std::uint8_t> bytes;
    std::vector<Mode> modes;
    std::vector<std::size_t> run_bytes;
};

Candidate make_candidate(std::vector<std::uint8_t> bytes, Mode mode) {
    Candidate candidate;
    candidate.bytes = std::move(bytes);
    candidate.modes.push_back(mode);
    candidate.run_bytes.push_back(candidate.bytes.size());
    return candidate;
}

Candidate encode_constant_short_repeat_segments(
    std::uint64_t pattern, std::uint32_t count, Signedness signedness) {
    Candidate candidate;
    std::uint32_t remaining = count;
    while (remaining > 0) {
        std::uint32_t chunk;
        if (remaining <= kMaxShortRepeatCount) {
            if (remaining < kMinShortRepeatCount) {
                throw CodecError("cannot partition constant run into SHORT_REPEATs");
            }
            chunk = remaining;
        } else if (remaining - kMaxShortRepeatCount >= kMinShortRepeatCount) {
            chunk = kMaxShortRepeatCount;
        } else {
            chunk = remaining - kMinShortRepeatCount;
        }

        std::vector<std::uint8_t> run =
            encode_short_repeat_pattern(pattern, chunk, signedness);
        candidate.run_bytes.push_back(run.size());
        candidate.bytes.insert(candidate.bytes.end(), run.begin(), run.end());
        candidate.modes.push_back(Mode::ShortRepeat);
        remaining -= chunk;
    }
    return candidate;
}

Candidate encode_block_best(const std::vector<std::uint64_t>& block,
                           Signedness signedness,
                           const SelectorOptions& options) {
    Candidate best;
    bool has_best = false;

    auto consider = [&](Candidate candidate) {
        if (!has_best || candidate.bytes.size() < best.bytes.size()) {
            best = std::move(candidate);
            has_best = true;
        }
    };

    if (options.enable_short_repeat) {
        bool constant = true;
        for (const std::uint64_t value : block) {
            if (value != block.front()) {
                constant = false;
                break;
            }
        }
        if (constant) {
            if (block.size() >= kMinShortRepeatCount &&
                block.size() <= kMaxShortRepeatCount) {
                consider(make_candidate(
                    encode_short_repeat_pattern(
                        block.front(),
                        static_cast<std::uint32_t>(block.size()),
                        signedness),
                    Mode::ShortRepeat));
            } else if (block.size() > kMaxShortRepeatCount) {
                try {
                    consider(encode_constant_short_repeat_segments(
                        block.front(),
                        static_cast<std::uint32_t>(block.size()),
                        signedness));
                } catch (const CodecError&) {
                }
            }
        }
    }

    if (options.enable_delta && block.size() >= 2) {
        try {
            DeltaOptions delta_options;
            delta_options.width_policy = options.width_policy;
            consider(make_candidate(
                encode_delta_raw(block, signedness, delta_options),
                Mode::Delta));
        } catch (const CodecError&) {
        }
    }

    if (options.enable_patched_base) {
        try {
            PatchedBaseOptions patched_options;
            patched_options.width_policy = options.width_policy;
            consider(make_candidate(
                encode_patched_base_raw(block, signedness, patched_options),
                Mode::PatchedBase));
        } catch (const CodecError&) {
        }
    }

    if (options.enable_direct) {
        consider(make_candidate(
            encode_direct_patterns(block, signedness, options.width_policy),
            Mode::Direct));
    }

    if (!has_best) {
        throw CodecError("no RLEv2 encoding candidate is available");
    }
    return best;
}

std::vector<std::uint8_t> encode_stream_patterns(
    const std::vector<std::uint64_t>& values,
    Signedness signedness,
    const SelectorOptions& options,
    StreamReport* report) {
    if (options.block_size == 0) {
        throw CodecError("selector block size must be positive");
    }
    const std::uint32_t block_size =
        std::min(options.block_size, kMaxDirectRunValues);

    std::vector<std::uint8_t> output;
    if (report != nullptr) {
        report->modes.clear();
        report->run_bytes.clear();
        report->input_values = values.size();
    }

    for (std::size_t offset = 0; offset < values.size(); offset += block_size) {
        const std::size_t length =
            std::min<std::size_t>(block_size, values.size() - offset);
        std::vector<std::uint64_t> block(
            values.begin() + static_cast<std::ptrdiff_t>(offset),
            values.begin() +
                static_cast<std::ptrdiff_t>(offset + length));
        const Candidate candidate =
            encode_block_best(block, signedness, options);
        output.insert(output.end(), candidate.bytes.begin(),
                      candidate.bytes.end());
        if (report != nullptr) {
            report->modes.insert(report->modes.end(), candidate.modes.begin(),
                                 candidate.modes.end());
            report->run_bytes.insert(report->run_bytes.end(),
                                     candidate.run_bytes.begin(),
                                     candidate.run_bytes.end());
        }
    }

    return output;
}

std::vector<std::uint64_t> decode_stream_raw(
    const std::vector<std::uint8_t>& stream, Signedness signedness) {
    std::vector<std::uint64_t> values;
    std::size_t offset = 0;
    while (offset < stream.size()) {
        const DecodedRun run = decode_next_run(stream, offset, signedness);
        if (run.consumed_bytes == 0) {
            throw CodecError("RLEv2 decoder made no progress");
        }
        values.insert(values.end(), run.values.begin(), run.values.end());
        offset += run.consumed_bytes;
    }
    return values;
}

}  // namespace

const std::array<std::uint8_t, 32>& width_table() noexcept {
    return kWidthTable;
}

std::uint8_t width_code_for_bits(std::uint32_t bits, WidthPolicy policy) {
    const std::uint32_t width =
        policy == WidthPolicy::Aligned ? aligned_width_for_bits(bits)
                                      : compact_width_for_bits(bits);
    return table_code_for_width(width);
}

std::uint32_t width_bits_for_code(std::uint8_t code, bool delta_width) {
    if (code >= kWidthTable.size()) {
        throw CodecError("5-bit width code is out of range");
    }
    if (delta_width && code == 0) {
        return 0;
    }
    return kWidthTable[code];
}

std::uint32_t closest_fixed_bits(std::uint32_t bits) {
    return compact_width_for_bits(bits);
}

std::uint32_t aligned_fixed_bits(std::uint32_t bits) {
    return aligned_width_for_bits(bits);
}

std::vector<std::uint8_t> encode_byte_rle1(
    const std::vector<std::uint8_t>& input) {
    std::vector<std::uint8_t> output;
    std::vector<std::uint8_t> literal_buffer;

    auto flush_literals = [&]() {
        for (std::size_t offset = 0; offset < literal_buffer.size();
             offset += kMaxByteRleLiteralLength) {
            const std::size_t length =
                std::min<std::size_t>(kMaxByteRleLiteralLength,
                                      literal_buffer.size() - offset);
            output.push_back(static_cast<std::uint8_t>(256U - length));
            output.insert(output.end(),
                          literal_buffer.begin() +
                              static_cast<std::ptrdiff_t>(offset),
                          literal_buffer.begin() +
                              static_cast<std::ptrdiff_t>(offset + length));
        }
        literal_buffer.clear();
    };

    std::size_t position = 0;
    while (position < input.size()) {
        std::size_t run_end = position + 1;
        while (run_end < input.size() && input[run_end] == input[position]) {
            ++run_end;
        }
        const std::size_t run_length = run_end - position;

        if (run_length >= kMinShortRepeatCount) {
            flush_literals();
            std::uint32_t remaining = static_cast<std::uint32_t>(run_length);
            while (remaining > 0) {
                std::uint32_t chunk;
                if (remaining <= kMaxByteRleRunLength) {
                    chunk = remaining;
                } else {
                    chunk = std::min<std::uint32_t>(
                        kMaxByteRleRunLength, remaining - kMinShortRepeatCount);
                }
                if (chunk < kMinShortRepeatCount ||
                    chunk > kMaxByteRleRunLength) {
                    throw CodecError("invalid byte RLE run chunk");
                }
                output.push_back(static_cast<std::uint8_t>(
                    chunk - kMinShortRepeatCount));
                output.push_back(input[position]);
                remaining -= chunk;
            }
        } else {
            literal_buffer.insert(literal_buffer.end(),
                                  input.begin() +
                                      static_cast<std::ptrdiff_t>(position),
                                  input.begin() +
                                      static_cast<std::ptrdiff_t>(run_end));
            if (literal_buffer.size() >= kMaxByteRleLiteralLength) {
                flush_literals();
            }
        }

        position = run_end;
    }

    flush_literals();
    return output;
}

std::vector<std::uint8_t> decode_byte_rle1(
    const std::vector<std::uint8_t>& input) {
    std::vector<std::uint8_t> output;
    std::size_t position = 0;

    while (position < input.size()) {
        const std::uint8_t control_byte = input[position++];
        const int control =
            (control_byte & 0x80U) != 0
                ? static_cast<int>(control_byte) - 256
                : static_cast<int>(control_byte);

        if (control >= 0) {
            const std::uint32_t length =
                static_cast<std::uint32_t>(control) + kMinShortRepeatCount;
            if (position >= input.size()) {
                throw CodecError("truncated byte RLE run value");
            }
            const std::uint8_t value = input[position++];
            output.insert(output.end(), length, value);
        } else {
            const std::uint32_t length =
                static_cast<std::uint32_t>(-control);
            if (position + length > input.size()) {
                throw CodecError("truncated byte RLE literal list");
            }
            output.insert(output.end(),
                           input.begin() +
                               static_cast<std::ptrdiff_t>(position),
                           input.begin() +
                               static_cast<std::ptrdiff_t>(position + length));
            position += length;
        }
    }

    return output;
}

std::vector<std::uint8_t> encode_present_stream(
    const std::vector<std::uint8_t>& present) {
    for (const std::uint8_t value : present) {
        if (value > 1) {
            throw CodecError("PRESENT flags must be 0 or 1");
        }
    }
    return encode_byte_rle1(present);
}

std::vector<std::uint8_t> decode_present_stream(
    const std::vector<std::uint8_t>& present) {
    return decode_byte_rle1(present);
}

std::vector<bool> decode_present_bits(
    const std::vector<std::uint8_t>& present) {
    const std::vector<std::uint8_t> flags = decode_present_stream(present);
    std::vector<bool> result(flags.size());
    for (std::size_t index = 0; index < flags.size(); ++index) {
        if (flags[index] > 1) {
            throw CodecError("decoded PRESENT flag is not 0 or 1");
        }
        result[index] = flags[index] != 0;
    }
    return result;
}

std::vector<std::uint8_t> encode_short_repeat_unsigned(
    std::uint64_t value, std::uint32_t count) {
    return encode_short_repeat_pattern(value, count, Signedness::Unsigned);
}

std::vector<std::uint8_t> encode_short_repeat_signed(
    std::int64_t value, std::uint32_t count) {
    return encode_short_repeat_pattern(signed_to_bits(value), count,
                                       Signedness::Signed);
}

std::vector<std::uint8_t> encode_direct_unsigned(
    const std::vector<std::uint64_t>& values, WidthPolicy policy) {
    return encode_direct_patterns(values, Signedness::Unsigned, policy);
}

std::vector<std::uint8_t> encode_direct_signed(
    const std::vector<std::int64_t>& values, WidthPolicy policy) {
    std::vector<std::uint64_t> patterns;
    patterns.reserve(values.size());
    for (const std::int64_t value : values) {
        patterns.push_back(signed_to_bits(value));
    }
    return encode_direct_patterns(patterns, Signedness::Signed, policy);
}

std::vector<std::uint8_t> encode_direct_packed(
    const std::vector<std::uint64_t>& values, std::uint32_t width_bits) {
    validate_run_count(values.size());
    const std::uint8_t width_code = table_code_for_width(width_bits);

    BitWriter writer;
    const std::uint16_t header = static_cast<std::uint16_t>(
        (static_cast<std::uint32_t>(Mode::Direct) << 14) |
        (static_cast<std::uint32_t>(width_code) << 9) |
        static_cast<std::uint32_t>(values.size() - 1U));
    writer.write_bits(header, 16);
    for (const std::uint64_t value : values) {
        if (width_bits < 64 && value >= (1ULL << width_bits)) {
            throw CodecError("DIRECT value does not fit the requested width");
        }
        writer.write_bits(value, width_bits);
    }
    return writer.finish();
}

std::vector<std::uint8_t> encode_patched_base_unsigned(
    const std::vector<std::uint64_t>& values,
    const PatchedBaseOptions& options) {
    return encode_patched_base_raw(values, Signedness::Unsigned, options);
}

std::vector<std::uint8_t> encode_patched_base_signed(
    const std::vector<std::int64_t>& values,
    const PatchedBaseOptions& options) {
    std::vector<std::uint64_t> patterns;
    patterns.reserve(values.size());
    for (const std::int64_t value : values) {
        patterns.push_back(signed_to_bits(value));
    }
    return encode_patched_base_raw(patterns, Signedness::Signed, options);
}

std::vector<std::uint8_t> encode_delta_unsigned(
    const std::vector<std::uint64_t>& values,
    const DeltaOptions& options) {
    return encode_delta_raw(values, Signedness::Unsigned, options);
}

std::vector<std::uint8_t> encode_delta_signed(
    const std::vector<std::int64_t>& values,
    const DeltaOptions& options) {
    std::vector<std::uint64_t> patterns;
    patterns.reserve(values.size());
    for (const std::int64_t value : values) {
        patterns.push_back(signed_to_bits(value));
    }
    return encode_delta_raw(patterns, Signedness::Signed, options);
}

DecodedRun decode_next_run(const std::vector<std::uint8_t>& stream,
                           std::size_t offset,
                           Signedness signedness) {
    if (offset > stream.size()) {
        throw CodecError("run offset is outside the RLEv2 stream");
    }
    if (offset == stream.size()) {
        throw CodecError("cannot decode a run at end of stream");
    }

    BitReader reader(stream, offset);
    const std::uint8_t first_byte = reader.read_u8();
    const Mode mode = static_cast<Mode>((first_byte >> 6) & 0x03U);
    DecodedRun run;
    run.mode = mode;

    if (mode == Mode::ShortRepeat) {
        const std::uint32_t value_bytes =
            ((first_byte >> 3) & 0x07U) + 1U;
        const std::uint32_t count = (first_byte & 0x07U) + 3U;
        const std::uint64_t value = reader.read_be(value_bytes);
        run.count = count;
        run.values.assign(count, value);
        if (signedness == Signedness::Signed) {
            for (std::uint64_t& pattern : run.values) {
                pattern = zigzag_decode_bits(pattern);
            }
        }
    } else if (mode == Mode::Direct) {
        const std::uint16_t header = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(first_byte) << 8) | reader.read_u8());
        const std::uint8_t width_code =
            static_cast<std::uint8_t>((header >> 9) & 0x1FU);
        const std::uint32_t count = (header & 0x01FFU) + 1U;
        const std::uint32_t width = width_bits_for_code(width_code);

        run.count = count;
        run.values.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            run.values.push_back(reader.read_bits(width));
        }
        reader.align_to_byte();
        if (signedness == Signedness::Signed) {
            for (std::uint64_t& pattern : run.values) {
                pattern = zigzag_decode_bits(pattern);
            }
        }
    } else if (mode == Mode::PatchedBase) {
        const std::uint32_t header =
            (static_cast<std::uint32_t>(first_byte) << 24) |
            (static_cast<std::uint32_t>(reader.read_u8()) << 16) |
            (static_cast<std::uint32_t>(reader.read_u8()) << 8) |
            reader.read_u8();

        const std::uint8_t low_code =
            static_cast<std::uint8_t>((header >> 25) & 0x1FU);
        const std::uint32_t count = ((header >> 16) & 0x01FFU) + 1U;
        const std::uint32_t base_bytes = ((header >> 13) & 0x07U) + 1U;
        const std::uint8_t patch_code =
            static_cast<std::uint8_t>((header >> 8) & 0x1FU);
        const std::uint32_t gap_width = ((header >> 5) & 0x07U) + 1U;
        const std::uint32_t patch_count = header & 0x1FU;
        const std::uint32_t low_width = width_bits_for_code(low_code);
        const std::uint32_t patch_width = width_bits_for_code(patch_code);
        const std::uint32_t combined_width =
            closest_fixed_bits(gap_width + patch_width);

        std::uint64_t base = reader.read_be(base_bytes);
        if (signedness == Signedness::Signed && base_bytes < 8 &&
            (base & (1ULL << (base_bytes * 8U - 1U))) != 0) {
            const std::uint64_t sign_mask =
                (1ULL << (base_bytes * 8U)) - 1ULL;
            base |= ~sign_mask;
        }

        std::vector<std::uint64_t> adjusted(count);
        const std::uint64_t low_mask = low_bits_mask(low_width);
        for (std::uint32_t index = 0; index < count; ++index) {
            adjusted[index] = reader.read_bits(low_width) & low_mask;
        }
        reader.align_to_byte();

        const std::uint64_t patch_mask = low_bits_mask(patch_width);
        std::int64_t previous_index = -1;
        for (std::uint32_t patch_index = 0; patch_index < patch_count;
             ++patch_index) {
            const std::uint64_t combined = reader.read_bits(combined_width);
            const std::uint32_t gap = static_cast<std::uint32_t>(
                (combined >> patch_width) & low_bits_mask(gap_width));
            const std::uint64_t patch = combined & patch_mask;
            run.patches.push_back({gap, patch, combined_width});

            const std::int64_t target_signed =
                previous_index + 1 + static_cast<std::int64_t>(gap);
            if (target_signed < 0 ||
                static_cast<std::uint32_t>(target_signed) >= count) {
                throw CodecError("PATCHED_BASE patch index is out of range");
            }
            const std::uint32_t target =
                static_cast<std::uint32_t>(target_signed);

            if (patch != 0) {
                if (low_width >= 64 ||
                    (patch != 0 && bit_length(patch) + low_width > 64)) {
                    throw CodecError("PATCHED_BASE patch shift overflows 64 bits");
                }
                adjusted[target] |= patch << low_width;
            }
            previous_index = static_cast<std::int64_t>(target);
        }
        reader.align_to_byte();

        run.count = count;
        run.values.reserve(count);
        for (std::uint64_t adjusted_value : adjusted) {
            run.values.push_back(base + adjusted_value);
        }
    } else {
        const std::uint16_t header = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(first_byte) << 8) | reader.read_u8());
        const std::uint8_t width_code =
            static_cast<std::uint8_t>((header >> 9) & 0x1FU);
        const std::uint32_t count = (header & 0x01FFU) + 1U;
        const bool fixed_delta = width_code == 0;
        const std::uint32_t delta_width =
            width_bits_for_code(width_code, true);

        std::uint64_t base_bits;
        if (signedness == Signedness::Signed) {
            base_bits = zigzag_decode_bits(read_leb128(reader));
        } else {
            base_bits = read_leb128(reader);
        }

        const std::uint64_t first_delta_zz = read_leb128(reader);
        const std::uint64_t first_delta_bits =
            zigzag_decode_bits(first_delta_zz);
        const bool decreasing = (first_delta_zz & 1ULL) != 0;

        run.count = count;
        run.values.reserve(count);
        run.values.push_back(base_bits);

        if (fixed_delta) {
            for (std::uint32_t index = 1; index < count; ++index) {
                run.values.push_back(run.values.back() + first_delta_bits);
            }
        } else {
            if (first_delta_bits == 0 && (first_delta_zz & 1ULL) == 0) {
                throw CodecError("DELTA first delta must be nonzero");
            }
            run.values.push_back(base_bits + first_delta_bits);
            for (std::uint32_t index = 2; index < count; ++index) {
                const std::uint64_t magnitude = reader.read_bits(delta_width);
                if (decreasing) {
                    run.values.push_back(run.values.back() - magnitude);
                } else {
                    run.values.push_back(run.values.back() + magnitude);
                }
            }
        }
        reader.align_to_byte();
    }

    run.consumed_bytes = reader.bit_position() / 8U;
    return run;
}

std::vector<std::uint64_t> decode_rle_v2_unsigned(
    const std::vector<std::uint8_t>& stream) {
    return decode_stream_raw(stream, Signedness::Unsigned);
}

std::vector<std::int64_t> decode_rle_v2_signed(
    const std::vector<std::uint8_t>& stream) {
    const std::vector<std::uint64_t> patterns =
        decode_stream_raw(stream, Signedness::Signed);
    std::vector<std::int64_t> values;
    values.reserve(patterns.size());
    for (const std::uint64_t pattern : patterns) {
        values.push_back(bits_to_signed(pattern));
    }
    return values;
}

std::vector<std::uint8_t> encode_stream_unsigned(
    const std::vector<std::uint64_t>& values,
    const SelectorOptions& options,
    StreamReport* report) {
    return encode_stream_patterns(values, Signedness::Unsigned, options, report);
}

std::vector<std::uint8_t> encode_stream_signed(
    const std::vector<std::int64_t>& values,
    const SelectorOptions& options,
    StreamReport* report) {
    std::vector<std::uint64_t> patterns;
    patterns.reserve(values.size());
    for (const std::int64_t value : values) {
        patterns.push_back(signed_to_bits(value));
    }
    return encode_stream_patterns(patterns, Signedness::Signed, options, report);
}

NullableInt64Column encode_nullable_i64(
    const std::vector<std::optional<std::int64_t>>& column,
    const SelectorOptions& options) {
    std::vector<std::uint8_t> present;
    present.reserve(column.size());
    std::vector<std::int64_t> valid;
    valid.reserve(column.size());
    for (const std::optional<std::int64_t>& value : column) {
        present.push_back(value.has_value() ? 1U : 0U);
        if (value.has_value()) {
            valid.push_back(*value);
        }
    }
    return {encode_present_stream(present),
            encode_stream_signed(valid, options)};
}

std::vector<std::optional<std::int64_t>> decode_nullable_i64(
    const std::vector<std::uint8_t>& present_stream,
    const std::vector<std::uint8_t>& data_stream) {
    const std::vector<std::uint8_t> flags =
        decode_present_stream(present_stream);
    const std::vector<std::int64_t> values =
        decode_rle_v2_signed(data_stream);

    std::size_t present_count = 0;
    for (const std::uint8_t flag : flags) {
        present_count += flag;
    }
    if (present_count != values.size()) {
        throw CodecError("PRESENT count does not match RLEv2 value count");
    }

    std::vector<std::optional<std::int64_t>> result(flags.size());
    std::size_t value_index = 0;
    for (std::size_t index = 0; index < flags.size(); ++index) {
        if (flags[index] != 0) {
            result[index] = values[value_index++];
        }
    }
    return result;
}

NullableInt64Column encode_presented_i64(
    const std::vector<std::int64_t>& values,
    const std::vector<std::uint8_t>& present,
    const SelectorOptions& options) {
    if (values.size() != present.size()) {
        throw CodecError("value and PRESENT lengths differ");
    }
    std::vector<std::optional<std::int64_t>> column(values.size());
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (present[index] != 0) {
            column[index] = values[index];
        }
    }
    return encode_nullable_i64(column, options);
}

NullableUInt64Column encode_nullable_u64(
    const std::vector<std::optional<std::uint64_t>>& column,
    const SelectorOptions& options) {
    std::vector<std::uint8_t> present;
    present.reserve(column.size());
    std::vector<std::uint64_t> valid;
    valid.reserve(column.size());
    for (const std::optional<std::uint64_t>& value : column) {
        present.push_back(value.has_value() ? 1U : 0U);
        if (value.has_value()) {
            valid.push_back(*value);
        }
    }
    return {encode_present_stream(present),
            encode_stream_unsigned(valid, options)};
}

std::vector<std::optional<std::uint64_t>> decode_nullable_u64(
    const std::vector<std::uint8_t>& present_stream,
    const std::vector<std::uint8_t>& data_stream) {
    const std::vector<std::uint8_t> flags =
        decode_present_stream(present_stream);
    const std::vector<std::uint64_t> values =
        decode_rle_v2_unsigned(data_stream);

    std::size_t present_count = 0;
    for (const std::uint8_t flag : flags) {
        present_count += flag;
    }
    if (present_count != values.size()) {
        throw CodecError("PRESENT count does not match RLEv2 value count");
    }

    std::vector<std::optional<std::uint64_t>> result(flags.size());
    std::size_t value_index = 0;
    for (std::size_t index = 0; index < flags.size(); ++index) {
        if (flags[index] != 0) {
            result[index] = values[value_index++];
        }
    }
    return result;
}

NullableUInt64Column encode_presented_u64(
    const std::vector<std::uint64_t>& values,
    const std::vector<std::uint8_t>& present,
    const SelectorOptions& options) {
    if (values.size() != present.size()) {
        throw CodecError("value and PRESENT lengths differ");
    }
    std::vector<std::optional<std::uint64_t>> column(values.size());
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (present[index] != 0) {
            column[index] = values[index];
        }
    }
    return encode_nullable_u64(column, options);
}

}  // namespace orc_rle2
