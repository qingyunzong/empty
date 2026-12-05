#include "zstd_lite/zstd_lite.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

#include "zstd_lite/bitstream.hpp"
#include "zstd_lite/fse.hpp"
#include "zstd_lite/sequence.hpp"
#include "zstd_lite/xxhash64.hpp"

#ifdef ZSTD_LITE_TRACE
#include <cstdio>
#endif

namespace zstd_lite {
namespace {

constexpr std::size_t kMaxBlockSize = 128U << 10;
constexpr std::size_t kMaxSequenceCount = kMaxBlockSize / 3U + 1U;

std::uint32_t load_le32(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8U) |
           (static_cast<std::uint32_t>(data[2]) << 16U) |
           (static_cast<std::uint32_t>(data[3]) << 24U);
}

std::uint64_t load_le64(const std::uint8_t* data) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8U; ++i) {
        value |= static_cast<std::uint64_t>(data[i]) << (8U * i);
    }
    return value;
}

enum StreamKind { kLiteral = 0, kOffset = 1, kMatch = 2 };

unsigned stream_max_symbol(StreamKind kind) {
    switch (kind) {
        case kLiteral:
            return seq::kLiteralMaxSymbol;
        case kOffset:
            return seq::kOffsetMaxSymbol;
        case kMatch:
            return seq::kMatchMaxSymbol;
    }
    return 0;
}

unsigned stream_max_accuracy(StreamKind kind) {
    switch (kind) {
        case kLiteral:
            return 9;
        case kOffset:
            return 8;
        case kMatch:
            return 9;
    }
    return 0;
}

const fse::Table& predefined_table(StreamKind kind) {
    switch (kind) {
        case kLiteral:
            return fse::predefined_literal_length_table();
        case kOffset:
            return fse::predefined_offset_table();
        case kMatch:
            return fse::predefined_match_length_table();
    }
    return fse::predefined_literal_length_table();
}

class FrameDecoder {
public:
    FrameDecoder(const std::uint8_t* data, std::size_t size,
                 const DecompressOptions& options, Error* error)
        : data_(data), size_(size), options_(options), error_(error) {}

    bool run(std::vector<std::uint8_t>& output) {
        if (!parse_header()) {
            return false;
        }
        if (!decode_blocks()) {
            return false;
        }
        output.swap(buffer_);
        return true;
    }

    std::size_t frame_length() const { return position_; }

private:
    bool fail(const char* message, std::size_t at) {
        if (error_ != nullptr) {
            error_->set(message, at);
        }
        return false;
    }

    bool need(std::size_t count) const {
        return position_ + count <= size_;
    }

    bool append(const std::uint8_t* source, std::size_t count,
                std::size_t at) {
        if (count == 0U) {
            return true;
        }
        if (buffer_.size() + count > options_.max_output_size) {
            return fail("output exceeds configured maximum", at);
        }
        buffer_.insert(buffer_.end(), source, source + count);
        return true;
    }

    bool parse_header() {
        if (!need(5U)) {
            return fail("truncated zstd frame header", position_);
        }
        if (load_le32(data_ + position_) != kZstdMagic) {
            return fail("invalid zstd magic number", position_);
        }
        position_ += 4U;
        const std::uint8_t descriptor = data_[position_++];
        if ((descriptor & 0x08U) != 0) {
            return fail("reserved frame header bit is set", position_ - 1U);
        }

        const bool single_segment = (descriptor & 0x20U) != 0;
        const bool has_checksum = (descriptor & 0x04U) != 0;
        checksum_ = has_checksum;

        std::size_t fcs_size = static_cast<std::size_t>(1U) << (descriptor >> 6U);
        if (fcs_size == 1U && !single_segment) {
            fcs_size = 0;
        }
        const unsigned dict_flag = descriptor & 0x03U;
        std::size_t dict_size = 0;
        if (dict_flag != 0U) {
            dict_size = static_cast<std::size_t>(1U) << (dict_flag - 1U);
        }

        std::size_t window_descriptor_size = single_segment ? 0U : 1U;
        if (!need(window_descriptor_size + dict_size + fcs_size)) {
            return fail("truncated frame header fields", position_);
        }

        std::uint64_t window_size = 0;
        if (!single_segment) {
            const std::uint8_t window_descriptor = data_[position_];
            const unsigned exponent = window_descriptor >> 3U;
            const unsigned mantissa = window_descriptor & 0x07U;
            const unsigned window_log = 10U + exponent;
            if (window_log > 40U) {
                return fail("window descriptor is too large", position_);
            }
            const std::uint64_t base = std::uint64_t{1} << window_log;
            window_size = base + (base >> 3U) * mantissa;
        }
        position_ += window_descriptor_size;

        if (dict_size != 0U) {
            for (std::size_t i = 0; i < dict_size; ++i) {
                if (data_[position_ + i] != 0) {
                    return fail("dictionaries are not supported", position_);
                }
            }
            position_ += dict_size;
        }

        frame_size_known_ = fcs_size != 0U;
        frame_size_ = 0;
        switch (fcs_size) {
            case 0:
                break;
            case 1:
                frame_size_ = data_[position_];
                break;
            case 2:
                frame_size_ = 256U + static_cast<std::uint64_t>(
                                         data_[position_] |
                                         (static_cast<std::uint32_t>(
                                              data_[position_ + 1U])
                                          << 8U));
                break;
            case 4:
                frame_size_ = load_le32(data_ + position_);
                break;
            case 8:
                frame_size_ = load_le64(data_ + position_);
                break;
            default:
                return fail("invalid frame content size field", position_);
        }
        position_ += fcs_size;

        if (single_segment) {
            if (!frame_size_known_) {
                return fail("single segment frame lacks content size", position_);
            }
            window_size = frame_size_;
        }
        window_ = window_size;
        if (frame_size_known_ && frame_size_ > options_.max_output_size) {
            return fail("declared frame size exceeds output limit", position_);
        }
        if (frame_size_known_) {
            const std::size_t hint = static_cast<std::size_t>(
                std::min<std::uint64_t>(frame_size_, 4U << 20U));
            buffer_.reserve(hint);
        }

        repeats_ = seq::RepeatOffsets{};
        for (unsigned i = 0; i < 3U; ++i) {
            last_table_[i] = nullptr;
        }
        huffman_table_.clear();
        huffman_bits_ = 0;
        return true;
    }

    bool decode_blocks() {
        bool last = false;
        while (!last) {
            if (!need(3U)) {
                return fail("truncated block header", position_);
            }
            const std::uint32_t header =
                static_cast<std::uint32_t>(data_[position_]) |
                (static_cast<std::uint32_t>(data_[position_ + 1U]) << 8U) |
                (static_cast<std::uint32_t>(data_[position_ + 2U]) << 16U);
            position_ += 3U;
            last = (header & 1U) != 0;
            const unsigned block_type = (header >> 1U) & 3U;
            const std::size_t block_size = header >> 3U;
            if (block_type == 3U) {
                return fail("reserved block type", position_ - 3U);
            }
            if (block_size > kMaxBlockSize) {
                return fail("block is larger than the maximum", position_ - 3U);
            }
            const std::size_t block_output_start = buffer_.size();
            if (block_type == 0U) {
                if (!need(block_size)) {
                    return fail("truncated raw block", position_);
                }
                if (!append(data_ + position_, block_size, position_)) {
                    return false;
                }
                position_ += block_size;
            } else if (block_type == 1U) {
                if (!need(1U)) {
                    return fail("truncated RLE block", position_);
                }
                const std::uint8_t value = data_[position_++];
                if (buffer_.size() + block_size > options_.max_output_size) {
                    return fail("output exceeds configured maximum",
                                position_);
                }
                buffer_.insert(buffer_.end(), block_size, value);
            } else {
                if (!need(block_size)) {
                    return fail("truncated compressed block", position_);
                }
                if (!decode_compressed_block(data_ + position_, block_size,
                                             position_)) {
                    return false;
                }
                position_ += block_size;
            }

            if (buffer_.size() - block_output_start > kMaxBlockSize) {
                return fail("decompressed block exceeds 128 KB",
                            position_);
            }
            if (frame_size_known_) {
                if (buffer_.size() > frame_size_) {
                    return fail("too many bytes for declared frame size",
                                position_);
                }
                if (last && buffer_.size() != frame_size_) {
                    return fail("frame ended before declared content size",
                                position_);
                }
            }
        }

        if (checksum_) {
            if (!need(4U)) {
                return fail("truncated content checksum", position_);
            }
            const std::uint32_t stored = load_le32(data_ + position_);
            position_ += 4U;
            if (options_.verify_checksum) {
                const std::uint64_t actual = xxhash64(buffer_.data(),
                                                      buffer_.size());
                if (stored != static_cast<std::uint32_t>(
                                  actual & 0xFFFFFFFFULL)) {
                    return fail("content checksum mismatch", position_ - 4U);
                }
            }
        }
        return true;
    }

    bool read_huffman_table(const std::uint8_t* payload, std::size_t size,
                            std::size_t& offset, std::size_t at) {
        if (offset >= size) {
            return fail("truncated Huffman table header", at);
        }
        const std::uint8_t header = payload[offset++];
        std::uint8_t weights[256] = {};
        unsigned count = 0;

        if (header < 128U) {
            if (header == 0U) {
                return fail("empty Huffman weight section", at);
            }
            const std::size_t table_start = offset;
            std::vector<std::int16_t> norm;
            unsigned accuracy_log = 0;
            fse::Table weight_table;
            if (!fse::read_normalized_counts(payload, size, offset, 255U, 6U,
                                             5U, norm, accuracy_log,
                                             &weight_table, error_)) {
                return false;
            }
            if (table_start + static_cast<std::size_t>(header) > size) {
                return fail("truncated Huffman weight stream", at);
            }
            if (offset >= table_start + static_cast<std::size_t>(header)) {
                return fail("missing Huffman weight bitstream", at);
            }
            const std::size_t stream_end = table_start +
                                           static_cast<std::size_t>(header) - 1U;
            bits::BackwardBitReader reader;
            if (!reader.init(payload, stream_end, offset, error_)) {
                return false;
            }
            std::uint32_t state1 = 0;
            std::uint32_t state2 = 0;
            if (!reader.read(accuracy_log, state1) ||
                !reader.read(accuracy_log, state2)) {
                return fail("truncated Huffman weight states", at);
            }
            if (state1 >= weight_table.entries.size() ||
                state2 >= weight_table.entries.size()) {
                return fail("Huffman weight FSE state out of range", at);
            }
            bool terminated = false;
            while (!terminated) {
                const fse::DecodeEntry& first =
                    weight_table.entries[state1];
                if (!reader.ensure(first.num_bits)) {
                    if (count >= 254U) {
                        return fail("too many Huffman weights", at);
                    }
                    weights[count++] = first.symbol;
                    weights[count++] = weight_table.entries[state2].symbol;
                    terminated = true;
                    break;
                }
                std::uint32_t value = 0;
                if (!reader.read(first.num_bits, value)) {
                    return fail("truncated Huffman weight stream", at);
                }
                state1 = static_cast<std::uint32_t>(first.base) + value;
                if (state1 >= weight_table.entries.size()) {
                    return fail("Huffman weight FSE state out of range", at);
                }
                if (count >= 255U) {
                    return fail("too many Huffman weights", at);
                }
                weights[count++] = first.symbol;

                const fse::DecodeEntry& second =
                    weight_table.entries[state2];
                if (!reader.ensure(second.num_bits)) {
                    if (count >= 254U) {
                        return fail("too many Huffman weights", at);
                    }
                    weights[count++] = second.symbol;
                    weights[count++] = weight_table.entries[state1].symbol;
                    terminated = true;
                    break;
                }
                if (!reader.read(second.num_bits, value)) {
                    return fail("truncated Huffman weight stream", at);
                }
                state2 = static_cast<std::uint32_t>(second.base) + value;
                if (state2 >= weight_table.entries.size()) {
                    return fail("Huffman weight FSE state out of range", at);
                }
                if (count >= 255U) {
                    return fail("too many Huffman weights", at);
                }
                weights[count++] = second.symbol;
            }
            offset = table_start + static_cast<std::size_t>(header);
        } else {
            count = static_cast<unsigned>(header) - 127U;
            const std::size_t bytes = (count + 1U) / 2U;
            if (offset + bytes > size) {
                return fail("truncated Huffman weights", at);
            }
            for (std::size_t i = 0; i < bytes; ++i) {
                const std::uint8_t packed = payload[offset + i];
                const unsigned index = static_cast<unsigned>(2U * i);
                weights[index] = packed >> 4U;
                if (index + 1U < count) {
                    weights[index + 1U] = packed & 0x0FU;
                }
            }
            offset += bytes;
        }

        std::uint32_t weight_mark[13] = {};
        std::uint32_t weight_mask = 0;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned weight = weights[i];
            if (weight > 12U) {
                return fail("Huffman weight exceeds 12", at);
            }
            weight_mark[weight] += 1U;
            if (weight > 0U) {
                weight_mask += std::uint32_t{1} << (weight - 1U);
            }
        }
        if (weight_mask == 0U) {
            return fail("Huffman weights are all zero", at);
        }
        unsigned table_bits = 0;
        {
            std::uint32_t probe = weight_mask;
            while (probe > 1U) {
                probe >>= 1U;
                table_bits += 1U;
            }
            table_bits += 1U;
        }
        if (table_bits > 11U) {
            return fail("Huffman table is too large", at);
        }
        const std::uint32_t table_size = std::uint32_t{1} << table_bits;
        const std::uint32_t left = table_size - weight_mask;
        if (left == 0U) {
            return fail("invalid Huffman weight mask", at);
        }
        unsigned high_bit = 0;
        {
            std::uint32_t probe = left;
            while (probe > 1U) {
                probe >>= 1U;
                high_bit += 1U;
            }
        }
        if ((std::uint32_t{1} << high_bit) != left) {
            return fail("Huffman weights do not form a power of two", at);
        }
        if (count >= 256U) {
            return fail("too many Huffman weights", at);
        }
        weights[count++] = static_cast<std::uint8_t>(high_bit + 1U);
        weight_mark[high_bit + 1U] += 1U;

        if (weight_mark[1] < 2U || (weight_mark[1] & 1U) != 0U) {
            return fail("invalid Huffman weight-one count", at);
        }

        std::uint32_t next = 0;
        for (unsigned i = 0; i < table_bits; ++i) {
            const std::uint32_t current = next;
            next += weight_mark[i + 1U] << i;
            weight_mark[i + 1U] = current;
        }

        huffman_table_.assign(table_size, 0);
        for (unsigned i = 0; i < count; ++i) {
            const unsigned weight = weights[i];
            if (weight == 0U) {
                continue;
            }
            const std::uint32_t length = std::uint32_t{1} << (weight - 1U);
            const std::uint16_t entry = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(i) << 8U) |
                (table_bits + 1U - weight));
            const std::uint32_t start = weight_mark[weight];
            if (start + length > table_size) {
                return fail("Huffman table overflow", at);
            }
            for (std::uint32_t j = 0; j < length; ++j) {
                huffman_table_[start + j] = entry;
            }
            weight_mark[weight] += length;
        }
        huffman_bits_ = table_bits;
        return true;
    }

    bool huffman_symbol(bits::BackwardBitReader& reader, std::uint8_t& value,
                        std::size_t at) {
        if (huffman_bits_ == 0U ||
            !reader.ensure(static_cast<unsigned>(huffman_bits_))) {
            return fail("truncated Huffman literal stream", at);
        }
        const std::uint32_t index =
            reader.peek(static_cast<unsigned>(huffman_bits_));
        if (index >= huffman_table_.size()) {
            return fail("Huffman table index out of range", at);
        }
        const std::uint16_t entry = huffman_table_[index];
        const unsigned length = entry & 0xFFU;
        if (length == 0U || length > huffman_bits_) {
            return fail("invalid Huffman code length", at);
        }
        value = static_cast<std::uint8_t>(entry >> 8U);
        reader.consume(length);
        return true;
    }

    bool decode_huffman_literals(const std::uint8_t* payload,
                                 std::size_t payload_size,
                                 std::size_t streams_offset,
                                 std::size_t streams_size,
                                 std::size_t regenerated, unsigned streams,
                                 std::vector<std::uint8_t>& literals,
                                 std::size_t at) {
        if (regenerated > kMaxBlockSize) {
            return fail("literal section exceeds 128 KB", at);
        }
        literals.assign(regenerated, 0);
        if (streams == 1U) {
            if (streams_size == 0U) {
                return fail("empty Huffman literal stream", at);
            }
            if (streams_offset < 2U ||
                streams_offset + streams_size > payload_size) {
                return fail("Huffman literal stream out of range", at);
            }
            bits::BackwardBitReader reader;
            if (!reader.init(payload, streams_offset + streams_size - 1U,
                             streams_offset - 2U, error_)) {
                return false;
            }
            for (std::size_t i = 0; i < regenerated; ++i) {
                std::uint8_t value = 0;
                if (!huffman_symbol(reader, value, at)) {
                    return false;
                }
                literals[i] = value;
            }
            return true;
        }

        if (streams_size < 6U ||
            streams_offset + 6U > payload_size) {
            return fail("truncated Huffman jump table", at);
        }
        const std::size_t size1 =
            static_cast<std::size_t>(payload[streams_offset]) |
            (static_cast<std::size_t>(payload[streams_offset + 1U]) << 8U);
        const std::size_t size2 =
            static_cast<std::size_t>(payload[streams_offset + 2U]) |
            (static_cast<std::size_t>(payload[streams_offset + 3U]) << 8U);
        const std::size_t size3 =
            static_cast<std::size_t>(payload[streams_offset + 4U]) |
            (static_cast<std::size_t>(payload[streams_offset + 5U]) << 8U);
        if (size1 + size2 + size3 > streams_size - 6U) {
            return fail("Huffman stream sizes exceed section", at);
        }
        const std::size_t size4 = streams_size - 6U - size1 - size2 - size3;
        const std::size_t base = streams_offset + 6U;
        const std::size_t position1 = base;
        const std::size_t position2 = position1 + size1;
        const std::size_t position3 = position2 + size2;
        const std::size_t position4 = position3 + size3;
        if (size1 == 0U || size2 == 0U || size3 == 0U) {
            return fail("empty Huffman literal stream", at);
        }

        const std::size_t stream_size = (regenerated + 3U) / 4U;
        if (regenerated < 3U * stream_size) {
            return fail("regenerated size too small for four streams", at);
        }
        const std::size_t stream4_size = regenerated - 3U * stream_size;

        bits::BackwardBitReader readers[4];
        const std::size_t positions[4] = {position1, position2, position3,
                                          position4};
        const std::size_t sizes[4] = {size1, size2, size3, size4};
        for (unsigned i = 0; i < 4U; ++i) {
            if (sizes[i] == 0U || positions[i] < 2U ||
                positions[i] + sizes[i] > payload_size) {
                return fail("Huffman literal stream out of range", at);
            }
            if (!readers[i].init(payload, positions[i] + sizes[i] - 1U,
                                 positions[i] - 2U, error_)) {
                return false;
            }
        }

        std::size_t out1 = 0;
        std::size_t out2 = stream_size;
        std::size_t out3 = 2U * stream_size;
        std::size_t out4 = 3U * stream_size;
        for (std::size_t i = 0; i < stream_size; ++i) {
            std::uint8_t value1 = 0;
            std::uint8_t value2 = 0;
            std::uint8_t value3 = 0;
            if (!huffman_symbol(readers[0], value1, at) ||
                !huffman_symbol(readers[1], value2, at) ||
                !huffman_symbol(readers[2], value3, at)) {
                return false;
            }
            literals[out1++] = value1;
            literals[out2++] = value2;
            literals[out3++] = value3;
            if (i < stream4_size) {
                std::uint8_t value4 = 0;
                if (!huffman_symbol(readers[3], value4, at)) {
                    return false;
                }
                literals[out4++] = value4;
            }
        }
        return true;
    }

    bool read_literals(const std::uint8_t* payload, std::size_t size,
                       std::size_t& offset, std::vector<std::uint8_t>& literals,
                       std::size_t at) {
        if (offset >= size) {
            return fail("missing literals header", at);
        }
        const std::uint8_t header = payload[offset++];
        const unsigned type = header & 3U;
        std::size_t regenerated = 0;
        if (type == 0U || type == 1U) {
            switch ((header >> 2U) & 3U) {
                case 0:
                case 2:
                    regenerated = header >> 3U;
                    break;
                case 1:
                    if (offset >= size) {
                        return fail("truncated literals header", at);
                    }
                    regenerated =
                        static_cast<std::size_t>(header >> 4U) |
                        (static_cast<std::size_t>(payload[offset]) << 4U);
                    offset += 1U;
                    break;
                case 3:
                    if (offset + 1U >= size) {
                        return fail("truncated literals header", at);
                    }
                    regenerated =
                        static_cast<std::size_t>(header >> 4U) |
                        (static_cast<std::size_t>(payload[offset]) << 4U) |
                        (static_cast<std::size_t>(payload[offset + 1U])
                         << 12U);
                    offset += 2U;
                    break;
            }
            if (regenerated > kMaxBlockSize) {
                return fail("literal section exceeds 128 KB", at);
            }
            if (type == 0U) {
                if (offset + regenerated > size) {
                    return fail("truncated raw literals", at);
                }
                literals.assign(payload + offset,
                                payload + offset + regenerated);
                offset += regenerated;
            } else {
                if (offset >= size) {
                    return fail("truncated RLE literal", at);
                }
                literals.assign(regenerated, payload[offset]);
                offset += 1U;
            }
            return true;
        }

        std::size_t compressed_size = 0;
        unsigned streams = 4;
        switch ((header >> 2U) & 3U) {
            case 0:
            case 1: {
                if (offset + 1U >= size) {
                    return fail("truncated compressed literals header", at);
                }
                regenerated =
                    static_cast<std::size_t>(header >> 4U) |
                    (static_cast<std::size_t>(payload[offset] & 0x3FU) << 4U);
                compressed_size =
                    static_cast<std::size_t>(payload[offset] >> 6U) |
                    (static_cast<std::size_t>(payload[offset + 1U]) << 2U);
                offset += 2U;
                streams = ((header >> 2U) & 3U) == 0U ? 1U : 4U;
                break;
            }
            case 2: {
                if (offset + 2U >= size) {
                    return fail("truncated compressed literals header", at);
                }
                regenerated =
                    static_cast<std::size_t>(header >> 4U) |
                    (static_cast<std::size_t>(payload[offset]) << 4U) |
                    (static_cast<std::size_t>(payload[offset + 1U] & 3U)
                     << 12U);
                compressed_size =
                    static_cast<std::size_t>(payload[offset + 1U] >> 2U) |
                    (static_cast<std::size_t>(payload[offset + 2U]) << 6U);
                offset += 3U;
                streams = 4;
                break;
            }
            case 3: {
                if (offset + 3U >= size) {
                    return fail("truncated compressed literals header", at);
                }
                regenerated =
                    static_cast<std::size_t>(header >> 4U) |
                    (static_cast<std::size_t>(payload[offset]) << 4U) |
                    (static_cast<std::size_t>(payload[offset + 1U] & 0x3FU)
                     << 12U);
                compressed_size =
                    static_cast<std::size_t>(payload[offset + 1U] >> 6U) |
                    (static_cast<std::size_t>(payload[offset + 2U]) << 2U) |
                    (static_cast<std::size_t>(payload[offset + 3U]) << 10U);
                offset += 4U;
                streams = 4;
                break;
            }
        }
        if (regenerated > kMaxBlockSize) {
            return fail("literal section exceeds 128 KB", at);
        }
        const std::size_t streams_end = offset + compressed_size;
        if (streams_end > size) {
            return fail("compressed literals exceed payload", at);
        }
        const std::size_t streams_begin = offset;
        if (type == 2U) {
            if (!read_huffman_table(payload, size, offset, at)) {
                return false;
            }
            if (offset > streams_end || offset < streams_begin) {
                return fail("Huffman table exceeds compressed literals", at);
            }
        } else {
            if (huffman_bits_ == 0U) {
                return fail("treeless literals without a prior Huffman table",
                            at);
            }
        }
        const std::size_t streams_size = streams_end - offset;
        if (!decode_huffman_literals(payload, size, offset, streams_size,
                                     regenerated, streams, literals, at)) {
            return false;
        }
        offset = streams_end;
        return true;
    }

    bool load_table(const std::uint8_t* payload, std::size_t size,
                    std::size_t& offset, StreamKind kind, unsigned mode,
                    std::size_t at) {
        if (mode == 0U) {
            last_table_[kind] = &predefined_table(kind);
            return true;
        }
        if (mode == 1U) {
            if (offset >= size) {
                return fail("truncated RLE sequence table", at);
            }
            const unsigned symbol = payload[offset++];
            if (symbol > stream_max_symbol(kind)) {
                return fail("RLE sequence symbol out of range", at);
            }
            fse::build_rle_table(symbol, stream_max_symbol(kind),
                                 table_storage_[kind]);
            last_table_[kind] = &table_storage_[kind];
            return true;
        }
        if (mode == 2U) {
            if (offset > size) {
                return fail("truncated FSE table", at);
            }
            std::vector<std::int16_t> norm;
            unsigned accuracy_log = 0;
            if (!fse::read_normalized_counts(
                    payload, size, offset, stream_max_symbol(kind),
                    stream_max_accuracy(kind), 5, norm, accuracy_log,
                    &table_storage_[kind], error_)) {
                return false;
            }
            last_table_[kind] = &table_storage_[kind];
            return true;
        }
        if (mode == 3U) {
            if (last_table_[kind] == nullptr) {
                return fail("repeat FSE table requested before definition",
                            at);
            }
            return true;
        }
        return fail("invalid sequence table mode", at);
    }

    bool decode_compressed_block(const std::uint8_t* payload,
                                 std::size_t size, std::size_t at) {
        std::size_t offset = 0;
        std::vector<std::uint8_t> literals;
        if (!read_literals(payload, size, offset, literals, at)) {
            return false;
        }
        if (offset >= size) {
            return fail("missing sequences section", at);
        }
        const std::uint8_t sequence_header = payload[offset++];
        if (sequence_header == 0U) {
            if (offset != size) {
                return fail("extraneous bytes after empty sequences", at);
            }
            if (!append(literals.data(), literals.size(), at)) {
                return false;
            }
            return true;
        }

        std::size_t sequence_count = 0;
        if (sequence_header < 128U) {
            sequence_count = sequence_header;
        } else if (sequence_header < 255U) {
            if (offset >= size) {
                return fail("truncated sequence count", at);
            }
            sequence_count =
                (static_cast<std::size_t>(sequence_header - 128U) << 8U) |
                payload[offset++];
        } else {
            if (offset + 1U >= size) {
                return fail("truncated sequence count", at);
            }
            sequence_count =
                static_cast<std::size_t>(payload[offset]) |
                (static_cast<std::size_t>(payload[offset + 1U]) << 8U) |
                0x7F00U;
            offset += 2U;
        }
        if (sequence_count == 0U || sequence_count > kMaxSequenceCount) {
            return fail("invalid sequence count", at);
        }

        if (offset >= size) {
            return fail("missing symbol compression modes", at);
        }
        const std::uint8_t modes = payload[offset++];
        if ((modes & 3U) != 0U) {
            return fail("reserved symbol compression mode bits are set", at);
        }
        if (!load_table(payload, size, offset, kLiteral,
                        (modes >> 6U) & 3U, at) ||
            !load_table(payload, size, offset, kOffset,
                        (modes >> 4U) & 3U, at) ||
            !load_table(payload, size, offset, kMatch,
                        (modes >> 2U) & 3U, at)) {
            return false;
        }
        if (offset >= size) {
            return fail("missing sequence bitstream", at);
        }

        bits::BackwardBitReader reader;
        if (!reader.init(payload, size - 1U, offset, error_)) {
            return false;
        }
        const fse::Table* tables[3] = {last_table_[kLiteral],
                                       last_table_[kOffset],
                                       last_table_[kMatch]};
        for (unsigned kind = 0; kind < 3U; ++kind) {
            if (tables[kind] == nullptr) {
                return fail("sequence table is missing", at);
            }
        }

        unsigned states[3] = {0, 0, 0};
        for (unsigned kind = 0; kind < 3U; ++kind) {
            std::uint32_t value = 0;
            if (!reader.read(tables[kind]->accuracy_log, value)) {
                return false;
            }
            if (value >= tables[kind]->entries.size()) {
                return fail("initial FSE state out of range", at);
            }
            states[kind] = value;
        }
#ifdef ZSTD_LITE_TRACE
        std::fprintf(stderr, "TRACE states LL=%u OF=%u ML=%u bits=%u/%u/%u\n",
                     states[0], states[1], states[2],
                     tables[0]->accuracy_log, tables[1]->accuracy_log,
                     tables[2]->accuracy_log);
#endif

        std::size_t literal_position = 0;
        for (std::size_t sequence = 0; sequence < sequence_count; ++sequence) {
            const fse::DecodeEntry& offset_entry =
                tables[kOffset]->entries[states[kOffset]];
            const seq::Baseline offset_baseline =
                seq::offset_baseline(offset_entry.symbol);
            std::uint32_t offset_extra = 0;
            if (!reader.read(offset_baseline.extra_bits, offset_extra)) {
                return false;
            }
            const std::uint32_t offset_value =
                offset_baseline.value + offset_extra;

            const fse::DecodeEntry& match_entry =
                tables[kMatch]->entries[states[kMatch]];
            const seq::Baseline match_baseline =
                seq::match_baseline(match_entry.symbol);
            std::uint32_t match_extra = 0;
            if (!reader.read(match_baseline.extra_bits, match_extra)) {
                return false;
            }
            const std::uint32_t match_length =
                match_baseline.value + match_extra;

            const fse::DecodeEntry& literal_entry =
                tables[kLiteral]->entries[states[kLiteral]];
            const seq::Baseline literal_baseline =
                seq::literal_baseline(literal_entry.symbol);
            std::uint32_t literal_extra = 0;
            if (!reader.read(literal_baseline.extra_bits, literal_extra)) {
                return false;
            }
            const std::uint32_t literal_length =
                literal_baseline.value + literal_extra;

            std::uint32_t offset = 0;
            if (offset_baseline.extra_bits > 1U) {
                offset = offset_value;
                seq::push_new_offset(offset, repeats_);
            } else {
                offset = seq::resolve_repeat_code(
                    offset_value, literal_length, repeats_);
            }
#ifdef ZSTD_LITE_TRACE
            std::fprintf(stderr,
                         "TRACE seq=%zu ll=%u ml=%u ofv=%u ofeb=%u off=%u "
                         "available=%zu window=%llu\n",
                         sequence, literal_length, match_length, offset_value,
                         static_cast<unsigned>(offset_baseline.extra_bits),
                         offset, buffer_.size(),
                         static_cast<unsigned long long>(window_));
#endif

            if (literal_position > literals.size() ||
                literal_length > literals.size() - literal_position) {
                return fail("literal length exceeds literal buffer", at);
            }
            if (match_length == 0U) {
                return fail("zero match length", at);
            }

            if (literal_length != 0U) {
                if (!append(literals.data() + literal_position, literal_length,
                            at)) {
                    return false;
                }
                literal_position += literal_length;
            }

            if (offset == 0U) {
                return fail("zero back-reference offset", at);
            }
            const std::size_t available = buffer_.size();
            const std::uint64_t limit =
                std::min<std::uint64_t>(available, window_);
            if (static_cast<std::uint64_t>(offset) > limit) {
                return fail("back-reference outside window", at);
            }

            buffer_.reserve(buffer_.size() + match_length);
            const std::size_t source =
                buffer_.size() - static_cast<std::size_t>(offset);
            for (std::uint32_t i = 0; i < match_length; ++i) {
                if (buffer_.size() >= options_.max_output_size) {
                    return fail("output exceeds configured maximum", at);
                }
                buffer_.push_back(
                    buffer_[source + static_cast<std::size_t>(i)]);
            }

            if (sequence + 1U < sequence_count) {
                const fse::DecodeEntry& literal_state =
                    tables[kLiteral]->entries[states[kLiteral]];
                std::uint32_t add = 0;
                if (!reader.read(literal_state.num_bits, add)) {
                    return false;
                }
                states[kLiteral] = static_cast<unsigned>(literal_state.base) +
                                   add;
                if (states[kLiteral] >=
                    tables[kLiteral]->entries.size()) {
                    return fail("literal FSE state out of range", at);
                }

                const fse::DecodeEntry& match_state =
                    tables[kMatch]->entries[states[kMatch]];
                if (!reader.read(match_state.num_bits, add)) {
                    return false;
                }
                states[kMatch] = static_cast<unsigned>(match_state.base) + add;
                if (states[kMatch] >= tables[kMatch]->entries.size()) {
                    return fail("match FSE state out of range", at);
                }

                const fse::DecodeEntry& offset_state =
                    tables[kOffset]->entries[states[kOffset]];
                if (!reader.read(offset_state.num_bits, add)) {
                    return false;
                }
                states[kOffset] = static_cast<unsigned>(offset_state.base) + add;
                if (states[kOffset] >= tables[kOffset]->entries.size()) {
                    return fail("offset FSE state out of range", at);
                }
            }
        }

        if (literal_position < literals.size()) {
            if (!append(literals.data() + literal_position,
                        literals.size() - literal_position, at)) {
                return false;
            }
        }
        if (reader.remaining_bits() != 0U) {
            return fail("extraneous bits after sequence bitstream", at);
        }
        return true;
    }

    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t position_ = 0;
    const DecompressOptions& options_;
    Error* error_ = nullptr;
    std::vector<std::uint8_t> buffer_;
    std::uint64_t window_ = 0;
    bool frame_size_known_ = false;
    std::uint64_t frame_size_ = 0;
    bool checksum_ = false;
    seq::RepeatOffsets repeats_;
    fse::Table table_storage_[3];
    const fse::Table* last_table_[3] = {nullptr, nullptr, nullptr};
    std::vector<std::uint16_t> huffman_table_;
    unsigned huffman_bits_ = 0;
};

}  // namespace

bool decompress(const void* source, std::size_t size,
                std::vector<std::uint8_t>& output,
                const DecompressOptions& options, Error* error) {
    output.clear();
    const std::uint8_t* input = static_cast<const std::uint8_t*>(source);
    std::size_t consumed = 0;
    while (consumed < size) {
        if (size - consumed < 4U) {
            if (error != nullptr) {
                error->set("trailing bytes after zstd frame", consumed);
            }
            return false;
        }
        const std::uint32_t magic = load_le32(input + consumed);
        if (magic >= 0x184D2A50U && magic <= 0x184D2A5FU) {
            if (size - consumed < 8U) {
                if (error != nullptr) {
                    error->set("truncated skippable frame", consumed);
                }
                return false;
            }
            const std::uint32_t skip_size = load_le32(input + consumed + 4U);
            if (static_cast<std::size_t>(skip_size) > size - consumed - 8U) {
                if (error != nullptr) {
                    error->set("truncated skippable frame", consumed);
                }
                return false;
            }
            consumed += 8U + static_cast<std::size_t>(skip_size);
            continue;
        }
        if (magic != kZstdMagic) {
            if (error != nullptr) {
                error->set("invalid zstd magic number", consumed);
            }
            return false;
        }
        DecompressOptions frame_options = options;
        if (output.size() >= options.max_output_size) {
            if (error != nullptr) {
                error->set("output exceeds configured maximum", consumed);
            }
            return false;
        }
        frame_options.max_output_size = options.max_output_size - output.size();
        FrameDecoder decoder(input + consumed, size - consumed, frame_options,
                             error);
        std::vector<std::uint8_t> frame;
        if (!decoder.run(frame)) {
            return false;
        }
        output.insert(output.end(), frame.begin(), frame.end());
        consumed += decoder.frame_length();
    }
    return true;
}

}  // namespace zstd_lite
