#include "zstd_lite/zstd_lite.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "zstd_lite/bitstream.hpp"
#include "zstd_lite/fse.hpp"
#include "zstd_lite/sequence.hpp"
#include "zstd_lite/xxhash64.hpp"

namespace zstd_lite {
namespace {

constexpr std::uint32_t kNoPosition = 0xFFFFFFFFU;
constexpr std::size_t kMaxBlockSize = 128U << 10;
constexpr std::uint64_t kLargeWindowSize = 8U << 20;

std::uint32_t hash3(const std::uint8_t* data) {
    const std::uint32_t value = static_cast<std::uint32_t>(data[0]) |
                                (static_cast<std::uint32_t>(data[1]) << 8U) |
                                (static_cast<std::uint32_t>(data[2]) << 16U);
    return (value * 0x9E3779B1U) >> 15U;
}

void append_le24(std::vector<std::uint8_t>& output, std::uint32_t value) {
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
}

void append_le32(std::vector<std::uint8_t>& output, std::uint32_t value) {
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
}

class Matcher {
public:
    Matcher(const std::uint8_t* data, std::uint32_t size, unsigned max_chain)
        : data_(data),
          size_(size),
          max_chain_(max_chain == 0 ? 1U : max_chain),
          head_(static_cast<std::size_t>(1U) << 17U, kNoPosition),
          previous_(size, kNoPosition) {}

    void insert_upto(std::uint32_t end) {
        while (inserted_ < end) {
            const std::uint32_t position = inserted_;
            inserted_ += 1U;
            if (static_cast<std::size_t>(position) + 3U <= size_) {
                const std::uint32_t bucket =
                    hash3(data_ + static_cast<std::size_t>(position));
                previous_[position] = head_[bucket];
                head_[bucket] = position;
            }
        }
    }

    struct Match {
        std::uint32_t length = 0;
        std::uint32_t distance = 0;
    };

    Match find(std::uint32_t position, std::uint32_t limit,
               std::uint64_t window) const {
        Match best;
        if (static_cast<std::size_t>(position) + 3U > size_) {
            return best;
        }
        const std::uint32_t bucket =
            hash3(data_ + static_cast<std::size_t>(position));
        std::uint32_t candidate = head_[bucket];
        const std::uint32_t max_length =
            std::min(limit - position, seq::kMaxMatchLength);
        unsigned depth = 0;
        while (candidate != kNoPosition && depth < max_chain_) {
            if (candidate >= position) {
                break;
            }
            const std::uint32_t distance = position - candidate;
            if (distance == 0U || distance > window) {
                break;
            }
            if (data_[candidate] == data_[position] &&
                data_[static_cast<std::size_t>(candidate) + 1U] ==
                    data_[static_cast<std::size_t>(position) + 1U] &&
                data_[static_cast<std::size_t>(candidate) + 2U] ==
                    data_[static_cast<std::size_t>(position) + 2U]) {
                std::uint32_t length = 3U;
                while (length < max_length &&
                       data_[static_cast<std::size_t>(candidate) + length] ==
                           data_[static_cast<std::size_t>(position) + length]) {
                    length += 1U;
                }
                if (length > best.length) {
                    best.length = length;
                    best.distance = distance;
                    if (length >= max_length) {
                        break;
                    }
                }
            }
            candidate = previous_[candidate];
            depth += 1U;
        }
        return best;
    }

private:
    const std::uint8_t* data_;
    std::uint32_t size_;
    unsigned max_chain_;
    std::vector<std::uint32_t> head_;
    std::vector<std::uint32_t> previous_;
    std::uint32_t inserted_ = 0;
};

struct EncodedSequence {
    std::uint32_t literal_length = 0;
    std::uint32_t match_length = 0;
    seq::OffsetCode offset;
};

bool write_raw_literals_header(std::size_t size,
                               std::vector<std::uint8_t>& output,
                               Error* error) {
    if (size <= 31U) {
        output.push_back(static_cast<std::uint8_t>(size << 3U));
        return true;
    }
    if (size <= 4095U) {
        const std::uint32_t value = static_cast<std::uint32_t>(size);
        output.push_back(static_cast<std::uint8_t>(((value & 0x0FU) << 4U) |
                                                   0x04U));
        output.push_back(static_cast<std::uint8_t>(value >> 4U));
        return true;
    }
    if (size <= (1U << 20U) - 1U) {
        const std::uint32_t value = static_cast<std::uint32_t>(size);
        output.push_back(static_cast<std::uint8_t>(((value & 0x0FU) << 4U) |
                                                   0x0CU));
        output.push_back(static_cast<std::uint8_t>((value >> 4U) & 0xFFU));
        output.push_back(static_cast<std::uint8_t>(value >> 12U));
        return true;
    }
    if (error != nullptr) {
        error->set("literal section too large");
    }
    return false;
}

bool append_sequence_count(std::size_t count,
                           std::vector<std::uint8_t>& output, Error* error) {
    if (count < 128U) {
        output.push_back(static_cast<std::uint8_t>(count));
        return true;
    }
    if (count <= 0x7EFFU) {
        output.push_back(static_cast<std::uint8_t>(0x80U | (count >> 8U)));
        output.push_back(static_cast<std::uint8_t>(count & 0xFFU));
        return true;
    }
    if (count <= 0x7F00U + 0xFFFFU) {
        const std::uint32_t value = static_cast<std::uint32_t>(count - 0x7F00U);
        output.push_back(0xFFU);
        output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
        output.push_back(static_cast<std::uint8_t>(value >> 8U));
        return true;
    }
    if (error != nullptr) {
        error->set("too many sequences in one block");
    }
    return false;
}

struct StreamCoding {
    unsigned mode = 2;
    unsigned rle_symbol = 0;
    fse::Table table;
    std::vector<std::int16_t> norm;
    std::vector<std::uint8_t> symbols;
};

bool prepare_stream(std::vector<unsigned> symbols, unsigned max_symbol,
                    unsigned max_accuracy_log, StreamCoding& coding,
                    Error* error) {
    coding.symbols.clear();
    coding.symbols.reserve(symbols.size());
    for (unsigned symbol : symbols) {
        coding.symbols.push_back(static_cast<std::uint8_t>(symbol));
    }
    if (coding.symbols.empty()) {
        if (error != nullptr) {
            error->set("cannot build an empty sequence stream");
        }
        return false;
    }
    std::vector<std::uint32_t> counts(max_symbol + 1U, 0);
    unsigned highest = 0;
    unsigned distinct = 0;
    for (unsigned symbol : coding.symbols) {
        if (symbol > max_symbol) {
            if (error != nullptr) {
                error->set("sequence symbol out of range");
            }
            return false;
        }
        if (counts[symbol] == 0) {
            distinct += 1U;
            highest = std::max(highest, symbol);
        }
        counts[symbol] += 1U;
    }

    if (distinct == 1U) {
        coding.mode = 1;
        coding.rle_symbol = highest;
        fse::build_rle_table(highest, max_symbol, coding.table);
        return true;
    }

    coding.mode = 2;
    unsigned log = 5;
    const std::uint32_t needed = static_cast<std::uint32_t>(coding.symbols.size());
    while (log < max_accuracy_log && (1U << log) < needed) {
        log += 1U;
    }
    while (log < max_accuracy_log && (1U << log) < distinct) {
        log += 1U;
    }
    if ((1U << log) < distinct) {
        if (error != nullptr) {
            error->set("no FSE table large enough for symbols");
        }
        return false;
    }

    std::vector<std::int16_t> norm;
    if (!fse::normalize_counts(counts.data(), max_symbol, log, norm, error)) {
        return false;
    }
    const unsigned norm_max =
        norm.empty() ? 0U : static_cast<unsigned>(norm.size() - 1U);
    if (!fse::build_table(norm, norm_max, log, coding.table, error)) {
        return false;
    }
    coding.norm = std::move(norm);
    return true;
}

bool emit_stream_description(const StreamCoding& coding,
                             std::vector<std::uint8_t>& output,
                             Error* error) {
    if (coding.mode == 1U) {
        output.push_back(static_cast<std::uint8_t>(coding.rle_symbol));
        return true;
    }
    if (coding.norm.empty()) {
        if (error != nullptr) {
            error->set("internal error: missing normalized counts");
        }
        return false;
    }
    bits::ForwardBitWriter writer;
    if (!fse::write_normalized_counts(
            coding.norm,
            static_cast<unsigned>(coding.norm.size() - 1U),
            coding.table.accuracy_log, writer, error)) {
        return false;
    }
    const std::vector<std::uint8_t> bytes = writer.take();
    output.insert(output.end(), bytes.begin(), bytes.end());
    return true;
}

struct BlockPlan {
    std::vector<std::uint8_t> literals;
    std::vector<EncodedSequence> sequences;
};

}  // namespace

bool compress(const void* source, std::size_t size,
              std::vector<std::uint8_t>& output,
              const CompressOptions& options, Error* error) {
    output.clear();
    if (size > 0xFFFFFFFEU) {
        if (error != nullptr) {
            error->set("input larger than 4 GB is unsupported");
        }
        return false;
    }
    if (options.block_size == 0 || options.block_size > kMaxBlockSize) {
        if (error != nullptr) {
            error->set("block_size must be between 1 and 131072");
        }
        return false;
    }

    const std::uint8_t* input = static_cast<const std::uint8_t*>(source);
    const bool single_segment = size <= kLargeWindowSize;
    std::uint8_t descriptor = 0;
    if (single_segment) {
        descriptor |= 0x20U;
    }
    if (options.checksum) {
        descriptor |= 0x04U;
    }
    if (size <= 255U) {
        // Frame_Content_Size_flag stays 0: one byte when single segment.
    } else if (size <= 0xFFFFFFFFU) {
        descriptor |= 0x80U;
    } else {
        descriptor |= 0xC0U;
    }
    if (!single_segment) {
        // Window_Descriptor: 8 MB window (exponent 13, mantissa 0).
        // It is validated and used to bound back references.
    }

    const std::uint32_t magic = kZstdMagic;
    output.reserve(size / 2U + 64U);
    append_le32(output, magic);
    output.push_back(descriptor);
    if (!single_segment) {
        output.push_back(static_cast<std::uint8_t>(13U << 3U));
    }
    if (size <= 255U) {
        output.push_back(static_cast<std::uint8_t>(size));
    } else if (size <= 0xFFFFFFFFU) {
        append_le32(output, static_cast<std::uint32_t>(size));
    } else {
        const std::uint64_t value = static_cast<std::uint64_t>(size);
        for (unsigned i = 0; i < 8U; ++i) {
            output.push_back(
                static_cast<std::uint8_t>((value >> (8U * i)) & 0xFFU));
        }
    }

    const std::uint64_t window =
        single_segment ? static_cast<std::uint64_t>(size) : kLargeWindowSize;
    Matcher matcher(input, static_cast<std::uint32_t>(size),
                    options.max_chain);
    seq::RepeatOffsets repeats;

    if (size == 0U) {
        append_le24(output, 1U);
    } else {
        std::size_t block_start = 0;
        while (block_start < size) {
            const std::size_t block_length =
                std::min(options.block_size, size - block_start);
            const std::size_t block_end = block_start + block_length;
            const bool final_block = block_end == size;
            const std::uint32_t start32 = static_cast<std::uint32_t>(block_start);
            const std::uint32_t end32 = static_cast<std::uint32_t>(block_end);

            bool all_same = false;
            if (options.use_rle_blocks && block_length >= 2U) {
                all_same = true;
                const std::uint8_t value = input[block_start];
                for (std::size_t i = block_start + 1U; i < block_end; ++i) {
                    if (input[i] != value) {
                        all_same = false;
                        break;
                    }
                }
                if (all_same) {
                    matcher.insert_upto(end32);
                    const std::uint32_t clean =
                        (final_block ? 1U : 0U) | (1U << 1U) |
                        (static_cast<std::uint32_t>(block_length) << 3U);
                    append_le24(output, clean);
                    output.push_back(value);
                    block_start = block_end;
                    continue;
                }
            }

            BlockPlan plan;
            std::uint32_t literal_start = start32;
            std::uint32_t position = start32;
            std::uint32_t next_sequence_literal = start32;
            (void)next_sequence_literal;
            while (static_cast<std::size_t>(position) + 3U <= block_end) {
                matcher.insert_upto(position);
                const Matcher::Match match =
                    matcher.find(position, end32, window);
                if (match.length >= seq::kMinMatchLength &&
                    match.distance <= window) {
                    const std::size_t literal_begin =
                        static_cast<std::size_t>(literal_start);
                    const std::size_t literal_end =
                        static_cast<std::size_t>(position);
                    plan.literals.insert(
                        plan.literals.end(), input + literal_begin,
                        input + literal_end);
                    EncodedSequence encoded;
                    encoded.literal_length = position - literal_start;
                    encoded.match_length = match.length;
                    encoded.offset = seq::encode_offset(
                        match.distance, encoded.literal_length, repeats);
                    plan.sequences.push_back(encoded);
                    matcher.insert_upto(position + match.length);
                    position += match.length;
                    literal_start = position;
                } else {
                    matcher.insert_upto(position + 1U);
                    position += 1U;
                }
            }
            matcher.insert_upto(end32);
            const std::size_t tail_begin =
                static_cast<std::size_t>(literal_start);
            const std::size_t tail_end = static_cast<std::size_t>(block_end);
            plan.literals.insert(plan.literals.end(), input + tail_begin,
                                 input + tail_end);

            std::vector<std::uint8_t> payload;
            if (!write_raw_literals_header(plan.literals.size(), payload,
                                           error)) {
                return false;
            }
            payload.insert(payload.end(), plan.literals.begin(),
                           plan.literals.end());

            if (!plan.sequences.empty()) {
                const std::size_t count = plan.sequences.size();
                if (!append_sequence_count(count, payload, error)) {
                    return false;
                }

                std::vector<unsigned> ll_symbols;
                std::vector<unsigned> ml_symbols;
                std::vector<unsigned> of_symbols;
                std::vector<std::uint32_t> ll_extra;
                std::vector<std::uint32_t> ml_extra;
                std::vector<std::uint32_t> of_extra;
                std::vector<unsigned> ll_bits;
                std::vector<unsigned> ml_bits;
                std::vector<unsigned> of_bits;
                ll_symbols.reserve(count);
                ml_symbols.reserve(count);
                of_symbols.reserve(count);
                ll_extra.reserve(count);
                ml_extra.reserve(count);
                of_extra.reserve(count);
                ll_bits.reserve(count);
                ml_bits.reserve(count);
                of_bits.reserve(count);

                for (const EncodedSequence& sequence : plan.sequences) {
                    unsigned symbol = 0;
                    std::uint32_t extra = 0;
                    unsigned extra_bits = 0;
                    if (!seq::literal_code(sequence.literal_length, symbol,
                                           extra, extra_bits)) {
                        if (error != nullptr) {
                            error->set("literal length out of range");
                        }
                        return false;
                    }
                    ll_symbols.push_back(symbol);
                    ll_extra.push_back(extra);
                    ll_bits.push_back(extra_bits);
                    if (!seq::match_code(sequence.match_length, symbol, extra,
                                         extra_bits)) {
                        if (error != nullptr) {
                            error->set("match length out of range");
                        }
                        return false;
                    }
                    ml_symbols.push_back(symbol);
                    ml_extra.push_back(extra);
                    ml_bits.push_back(extra_bits);
                    if (sequence.offset.symbol > seq::kOffsetMaxSymbol) {
                        if (error != nullptr) {
                            error->set("offset out of range");
                        }
                        return false;
                    }
                    of_symbols.push_back(sequence.offset.symbol);
                    of_extra.push_back(sequence.offset.extra);
                    of_bits.push_back(sequence.offset.extra_bits);
                }

                StreamCoding ll;
                StreamCoding of;
                StreamCoding ml;
                if (!prepare_stream(std::move(ll_symbols),
                                    seq::kLiteralMaxSymbol, 9, ll, error) ||
                    !prepare_stream(std::move(of_symbols),
                                    seq::kOffsetMaxSymbol, 8, of, error) ||
                    !prepare_stream(std::move(ml_symbols),
                                    seq::kMatchMaxSymbol, 9, ml, error)) {
                    return false;
                }

                payload.push_back(static_cast<std::uint8_t>(
                    (ll.mode << 6U) | (of.mode << 4U) | (ml.mode << 2U)));

                // Table descriptions are emitted LL, OF, ML.
                if (!emit_stream_description(ll, payload, error) ||
                    !emit_stream_description(of, payload, error) ||
                    !emit_stream_description(ml, payload, error)) {
                    return false;
                }

                seq::StatePlan ll_plan;
                seq::StatePlan of_plan;
                seq::StatePlan ml_plan;
                if (!seq::plan_states(ll.table, ll.symbols, ll_plan, error) ||
                    !seq::plan_states(of.table, of.symbols, of_plan, error) ||
                    !seq::plan_states(ml.table, ml.symbols, ml_plan, error)) {
                    return false;
                }

                bits::BackwardBitWriter writer;
                writer.write(ll_plan.initial_state, ll.table.accuracy_log);
                writer.write(of_plan.initial_state, of.table.accuracy_log);
                writer.write(ml_plan.initial_state, ml.table.accuracy_log);
                for (std::size_t index = 0; index < count; ++index) {
                    writer.write(of_extra[index], of_bits[index]);
                    writer.write(ml_extra[index], ml_bits[index]);
                    writer.write(ll_extra[index], ll_bits[index]);
                    if (index + 1U < count) {
                        writer.write(ll_plan.transition_value[index],
                                     ll_plan.transition_bits[index]);
                        writer.write(ml_plan.transition_value[index],
                                     ml_plan.transition_bits[index]);
                        writer.write(of_plan.transition_value[index],
                                     of_plan.transition_bits[index]);
                    }
                }
                const std::vector<std::uint8_t> stream = writer.finish();
                payload.insert(payload.end(), stream.begin(), stream.end());
            }

            const bool use_compressed =
                !plan.sequences.empty() && payload.size() < block_length;
            const std::uint32_t header =
                (final_block ? 1U : 0U) |
                ((use_compressed ? 2U : 0U) << 1U) |
                (static_cast<std::uint32_t>(
                     use_compressed ? payload.size() : block_length)
                 << 3U);
            append_le24(output, header);
            if (use_compressed) {
                output.insert(output.end(), payload.begin(), payload.end());
            } else {
                output.insert(output.end(), input + block_start,
                              input + block_end);
            }
            block_start = block_end;
        }
    }

    if (options.checksum) {
        const std::uint64_t hash = xxhash64(input, size);
        append_le32(output, static_cast<std::uint32_t>(hash & 0xFFFFFFFFU));
    }
    return true;
}

}  // namespace zstd_lite
