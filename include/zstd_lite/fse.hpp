#ifndef ZSTD_LITE_FSE_HPP
#define ZSTD_LITE_FSE_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

#include "zstd_lite/bitstream.hpp"
#include "zstd_lite/common.hpp"

namespace zstd_lite {
namespace fse {

struct DecodeEntry {
    std::uint8_t symbol = 0;
    std::uint8_t num_bits = 0;
    std::uint16_t base = 0;
};

// Both directions of an FSE table. entries[] is the RFC decoding table;
// encode_map maps (symbol, next_state) to the predecessor state.
struct Table {
    unsigned accuracy_log = 0;
    unsigned max_symbol = 0;
    std::vector<DecodeEntry> entries;
    std::vector<std::uint16_t> encode_map;
    std::vector<std::uint16_t> first_state;

    unsigned table_size() const {
        return 1U << accuracy_log;
    }
    bool has_symbol(unsigned symbol) const {
        return symbol <= max_symbol && first_state[symbol] != 0xFFFFU;
    }
    bool encode_state(unsigned symbol, unsigned next_state,
                      unsigned& state) const {
        if (symbol > max_symbol) {
            return false;
        }
        const std::uint16_t candidate =
            encode_map[static_cast<std::size_t>(symbol) * table_size() +
                       next_state];
        if (candidate == 0xFFFFU) {
            return false;
        }
        state = candidate;
        return true;
    }
};

// RFC 8878 4.1.1 ordered normalized-count description.
bool write_normalized_counts(const std::vector<std::int16_t>& norm,
                             unsigned max_symbol, unsigned accuracy_log,
                             bits::ForwardBitWriter& writer, Error* error);

bool read_normalized_counts(const std::uint8_t* data, std::size_t size,
                            std::size_t& offset, unsigned max_symbol,
                            unsigned max_accuracy_log, unsigned min_accuracy_log,
                            std::vector<std::int16_t>& norm,
                            unsigned& accuracy_log, Table* table, Error* error);

// Normalize raw symbol counts onto a table of 1 << accuracy_log cells.
bool normalize_counts(const std::uint32_t* counts, unsigned max_symbol,
                      unsigned accuracy_log, std::vector<std::int16_t>& norm,
                      Error* error);

bool build_table(const std::vector<std::int16_t>& norm, unsigned max_symbol,
                 unsigned accuracy_log, Table& table, Error* error);

void build_rle_table(unsigned symbol, unsigned max_symbol, Table& table);

const Table& predefined_literal_length_table();
const Table& predefined_offset_table();
const Table& predefined_match_length_table();

}  // namespace fse
}  // namespace zstd_lite

#endif
