#include "zstd_lite/fse.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace zstd_lite {
namespace fse {
namespace {

constexpr unsigned kLiteralMaxSymbol = 35;
constexpr unsigned kOffsetMaxSymbol = 31;
constexpr unsigned kMatchMaxSymbol = 52;

const std::vector<std::int16_t> kLiteralDistribution = {
    4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1,
    -1, -1, -1, -1};

const std::vector<std::int16_t> kOffsetDistribution = {
    1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};

const std::vector<std::int16_t> kMatchDistribution = {
    1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1,
    -1, -1, -1, -1, -1};

std::uint32_t abs_norm(std::int16_t value) {
    return value < 0 ? 1U : static_cast<std::uint32_t>(value);
}

}  // namespace

bool normalize_counts(const std::uint32_t* counts, unsigned max_symbol,
                      unsigned accuracy_log, std::vector<std::int16_t>& norm,
                      Error* error) {
    if (accuracy_log < 5 || accuracy_log > 12) {
        if (error != nullptr) {
            error->set("FSE accuracy log out of range");
        }
        return false;
    }
    const std::uint32_t table_size = 1U << accuracy_log;
    std::uint64_t total = 0;
    unsigned present = 0;
    unsigned highest = 0;
    for (unsigned symbol = 0; symbol <= max_symbol; ++symbol) {
        if (counts[symbol] != 0) {
            total += counts[symbol];
            present += 1U;
            highest = symbol;
        }
    }
    if (present == 0) {
        if (error != nullptr) {
            error->set("cannot normalize an empty symbol set");
        }
        return false;
    }
    if (present > table_size) {
        if (error != nullptr) {
            error->set("FSE table too small for symbol alphabet");
        }
        return false;
    }

    norm.assign(highest + 1U, 0);

    std::uint32_t consumed = 0;
    for (unsigned symbol = 0; symbol <= highest; ++symbol) {
        if (counts[symbol] == 0) {
            continue;
        }
        const long double scaled =
            static_cast<long double>(counts[symbol]) * table_size / total;
        if (scaled < 1.0L) {
            norm[symbol] = -1;
            consumed += 1U;
        } else {
            std::uint32_t value = static_cast<std::uint32_t>(scaled);
            if (value == 0) {
                value = 1;
            }
            if (value > table_size) {
                value = table_size;
            }
            norm[symbol] = static_cast<std::int16_t>(value);
            consumed += value;
        }
    }

    while (consumed < table_size) {
        unsigned best = 0;
        std::uint32_t best_abs = 0;
        for (unsigned symbol = 0; symbol <= highest; ++symbol) {
            const std::uint32_t candidate = abs_norm(norm[symbol]);
            if (candidate > best_abs) {
                best_abs = candidate;
                best = symbol;
            }
        }
        if (norm[best] < 0) {
            norm[best] = 2;
        } else {
            norm[best] = static_cast<std::int16_t>(norm[best] + 1);
        }
        consumed += 1U;
    }

    while (consumed > table_size) {
        unsigned best = highest + 1U;
        std::uint32_t best_abs = 1;
        for (unsigned symbol = 0; symbol <= highest; ++symbol) {
            const std::uint32_t candidate = abs_norm(norm[symbol]);
            if (candidate > best_abs) {
                best_abs = candidate;
                best = symbol;
            }
        }
        if (best > highest) {
            if (error != nullptr) {
                error->set("FSE normalization cannot reduce to table size");
            }
            return false;
        }
        if (norm[best] > 0) {
            norm[best] = static_cast<std::int16_t>(norm[best] - 1);
        } else {
            norm[best] = static_cast<std::int16_t>(norm[best] + 1);
        }
        consumed -= 1U;
    }
    return true;
}

bool build_table(const std::vector<std::int16_t>& norm, unsigned max_symbol,
                 unsigned accuracy_log, Table& table, Error* error) {
    if (accuracy_log < 5 || accuracy_log > 12) {
        if (error != nullptr) {
            error->set("FSE accuracy log out of range");
        }
        return false;
    }
    if (norm.size() > static_cast<std::size_t>(max_symbol) + 1U) {
        if (error != nullptr) {
            error->set("FSE normalized table exceeds symbol range");
        }
        return false;
    }
    const std::uint32_t table_size = 1U << accuracy_log;
    std::uint64_t total = 0;
    for (std::size_t symbol = 0; symbol <= max_symbol; ++symbol) {
        const std::int16_t value =
            symbol < norm.size() ? norm[symbol] : static_cast<std::int16_t>(0);
        if (value < -1) {
            if (error != nullptr) {
                error->set("FSE normalized count below -1");
            }
            return false;
        }
        total += abs_norm(value);
    }
    if (total != table_size) {
        if (error != nullptr) {
            error->set("FSE normalized counts do not sum to table size");
        }
        return false;
    }

    table.accuracy_log = accuracy_log;
    table.max_symbol = max_symbol;
    table.entries.assign(table_size, DecodeEntry{});
    std::int64_t high_threshold = static_cast<std::int64_t>(table_size) - 1;
    std::vector<std::uint16_t> next(max_symbol + 1U, 0);
    for (unsigned symbol = 0; symbol <= max_symbol; ++symbol) {
        const std::int16_t value =
            symbol < norm.size() ? norm[symbol] : static_cast<std::int16_t>(0);
        if (value == -1) {
            table.entries[static_cast<std::size_t>(high_threshold)].symbol =
                static_cast<std::uint8_t>(symbol);
            high_threshold -= 1U;
            next[symbol] = 1;
        } else if (value >= 0) {
            next[symbol] = static_cast<std::uint16_t>(value);
        }
    }

    std::uint32_t position = 0;
    const std::uint32_t step =
        (table_size >> 1) + (table_size >> 3) + 3U;
    const std::uint32_t mask = table_size - 1U;
    for (unsigned symbol = 0; symbol <= max_symbol; ++symbol) {
        const std::int16_t value =
            symbol < norm.size() ? norm[symbol] : static_cast<std::int16_t>(0);
        if (value <= 0) {
            continue;
        }
        for (std::int16_t i = 0; i < value; ++i) {
            table.entries[position].symbol =
                static_cast<std::uint8_t>(symbol);
            position = (position + step) & mask;
            while (static_cast<std::int64_t>(position) > high_threshold) {
                position = (position + step) & mask;
            }
        }
    }
    if (position != 0) {
        if (error != nullptr) {
            error->set("FSE spread did not return to origin");
        }
        return false;
    }

    for (std::uint32_t i = 0; i < table_size; ++i) {
        const unsigned symbol = table.entries[i].symbol;
        const std::uint16_t next_state = next[symbol];
        if (next_state == 0) {
            if (error != nullptr) {
                error->set("FSE state underflow");
            }
            return false;
        }
        next[symbol] = static_cast<std::uint16_t>(next_state + 1U);
        unsigned high_bit = 0;
        std::uint16_t probe = next_state;
        while (probe > 1U) {
            probe = static_cast<std::uint16_t>(probe >> 1U);
            high_bit += 1U;
        }
        const unsigned bits = accuracy_log - high_bit;
        if (bits == 0) {
            table.entries[i].num_bits = 0;
        } else {
            table.entries[i].num_bits = static_cast<std::uint8_t>(bits);
        }
        table.entries[i].base = static_cast<std::uint16_t>(
            static_cast<std::uint32_t>(next_state) * (1U << bits) - table_size);
    }

    const std::size_t map_size =
        static_cast<std::size_t>(max_symbol + 1U) * table_size;
    table.encode_map.assign(map_size, 0xFFFFU);
    table.first_state.assign(max_symbol + 1U, 0xFFFFU);
    for (std::uint32_t i = 0; i < table_size; ++i) {
        const DecodeEntry& entry = table.entries[i];
        const unsigned symbol = entry.symbol;
        if (symbol > max_symbol) {
            if (error != nullptr) {
                error->set("FSE symbol out of range");
            }
            return false;
        }
        if (table.first_state[symbol] == 0xFFFFU) {
            table.first_state[symbol] = static_cast<std::uint16_t>(i);
        }
        const std::uint32_t cover = 1U << entry.num_bits;
        const std::uint32_t base = entry.base;
        if (base + cover > table_size) {
            if (error != nullptr) {
                error->set("FSE encoding interval exceeds table");
            }
            return false;
        }
        for (std::uint32_t offset = 0; offset < cover; ++offset) {
            const std::size_t index =
                static_cast<std::size_t>(symbol) * table_size + base + offset;
            if (table.encode_map[index] != 0xFFFFU) {
                if (error != nullptr) {
                    error->set("FSE encoding map is not a bijection");
                }
                return false;
            }
            table.encode_map[index] = static_cast<std::uint16_t>(i);
        }
    }
    return true;
}

void build_rle_table(unsigned symbol, unsigned max_symbol, Table& table) {
    table.accuracy_log = 0;
    table.max_symbol = max_symbol;
    table.entries.assign(1, DecodeEntry{static_cast<std::uint8_t>(symbol), 0, 0});
    table.first_state.assign(max_symbol + 1U, 0xFFFFU);
    if (symbol <= max_symbol) {
        table.first_state[symbol] = 0;
    }
    table.encode_map.assign(static_cast<std::size_t>(max_symbol + 1U),
                            0xFFFFU);
    if (symbol <= max_symbol) {
        table.encode_map[symbol] = 0;
    }
}

bool write_normalized_counts(const std::vector<std::int16_t>& norm,
                             unsigned max_symbol, unsigned accuracy_log,
                             bits::ForwardBitWriter& writer, Error* error) {
    if (accuracy_log < 5 || accuracy_log > 12) {
        if (error != nullptr) {
            error->set("FSE accuracy log out of range for table header");
        }
        return false;
    }
    const std::uint32_t table_size = 1U << accuracy_log;
    writer.write(accuracy_log - 5U, 4);

    std::int32_t remaining = static_cast<std::int32_t>(table_size) + 1;
    std::int32_t threshold = static_cast<std::int32_t>(table_size);
    std::int32_t bits_needed = static_cast<std::int32_t>(accuracy_log) + 1;
    unsigned symbol = 0;
    bool previous_zero = false;

    while (remaining > 1 && symbol <= max_symbol) {
        if (previous_zero) {
            unsigned run = 0;
            while (symbol + run <= max_symbol) {
                const std::int16_t value = symbol + run < norm.size()
                                               ? norm[symbol + run]
                                               : static_cast<std::int16_t>(0);
                if (value != 0) {
                    break;
                }
                run += 1U;
            }
            unsigned to_skip = run;
            while (to_skip >= 18U) {
                writer.write(0xFFFU, 12);
                to_skip -= 18U;
            }
            while (to_skip >= 3U) {
                writer.write(3U, 2);
                to_skip -= 3U;
            }
            writer.write(to_skip, 2);
            symbol += run;
            previous_zero = false;
            continue;
        }

        const std::int16_t count =
            symbol < norm.size() ? norm[symbol] : static_cast<std::int16_t>(0);
        const std::int32_t value = static_cast<std::int32_t>(count) + 1;
        const std::int32_t maximum =
            (2 * threshold - 1) - remaining;

        if (value < maximum) {
            writer.write(static_cast<std::uint32_t>(value),
                         static_cast<unsigned>(bits_needed - 1));
        } else if (value < threshold) {
            writer.write(static_cast<std::uint32_t>(value),
                         static_cast<unsigned>(bits_needed));
        } else {
            writer.write(static_cast<std::uint32_t>(value + maximum),
                         static_cast<unsigned>(bits_needed));
        }

        if (count >= 0) {
            remaining -= static_cast<std::int32_t>(count);
        } else {
            remaining -= 1;
        }
        previous_zero = count == 0;
        symbol += 1U;
        while (remaining < threshold) {
            bits_needed -= 1;
            threshold >>= 1;
        }
    }

    if (remaining != 1) {
        if (error != nullptr) {
            error->set("FSE normalized counts do not terminate");
        }
        return false;
    }
    return true;
}

bool read_normalized_counts(const std::uint8_t* data, std::size_t size,
                            std::size_t& offset, unsigned max_symbol,
                            unsigned max_accuracy_log, unsigned min_accuracy_log,
                            std::vector<std::int16_t>& norm,
                            unsigned& accuracy_log, Table* table, Error* error) {
    bits::ForwardBitReader reader(data + offset, size - offset);
    std::uint32_t raw_log = 0;
    if (!reader.read(4, raw_log)) {
        if (error != nullptr) {
            error->set("truncated FSE table header", offset);
        }
        return false;
    }
    accuracy_log = static_cast<unsigned>(raw_log) + 5U;
    if (accuracy_log > max_accuracy_log || accuracy_log < min_accuracy_log) {
        if (error != nullptr) {
            error->set("FSE accuracy log out of range", offset);
        }
        return false;
    }

    std::int32_t remaining = static_cast<std::int32_t>(1U << accuracy_log) + 1;
    std::int32_t threshold = static_cast<std::int32_t>(1U << accuracy_log);
    std::int32_t bits_needed = static_cast<std::int32_t>(accuracy_log) + 1;
    unsigned symbol = 0;
    bool previous_zero = false;
    norm.assign(max_symbol + 1U, 0);

    auto fail = [&](const char* message) {
        if (error != nullptr) {
            error->set(message, offset);
        }
        return false;
    };

    while (remaining > 1 && symbol <= max_symbol) {
        if (previous_zero) {
            unsigned zero_symbol = symbol;
            std::uint32_t peek = 0;
            while (reader.peek(12, peek) && peek == 0xFFFU) {
                zero_symbol += 18U;
                if (!reader.skip(12)) {
                    return fail("truncated FSE zero run");
                }
                if (zero_symbol > max_symbol) {
                    return fail("FSE zero run exceeds symbol range");
                }
            }
            while (reader.peek(2, peek) && peek == 3U) {
                zero_symbol += 3U;
                if (!reader.skip(2)) {
                    return fail("truncated FSE zero run");
                }
                if (zero_symbol > max_symbol) {
                    return fail("FSE zero run exceeds symbol range");
                }
            }
            std::uint32_t tail = 0;
            if (!reader.read(2, tail)) {
                return fail("truncated FSE zero run");
            }
            zero_symbol += static_cast<unsigned>(tail);
            if (zero_symbol > max_symbol) {
                return fail("FSE zero run exceeds symbol range");
            }
            for (; symbol < zero_symbol; ++symbol) {
                norm[symbol] = 0;
            }
            previous_zero = false;
            continue;
        }

        const std::int32_t maximum = (2 * threshold - 1) - remaining;
        std::uint32_t bits = 0;
        std::int32_t count = 0;
        std::uint32_t low = 0;
        if (reader.peek(static_cast<unsigned>(bits_needed - 1), low)) {
            if (static_cast<std::int32_t>(low) < maximum) {
                if (!reader.read(static_cast<unsigned>(bits_needed - 1), bits)) {
                    return fail("truncated FSE probability");
                }
                count = static_cast<std::int32_t>(bits);
            } else {
                if (!reader.read(static_cast<unsigned>(bits_needed), bits)) {
                    return fail("truncated FSE probability");
                }
                std::int32_t value = static_cast<std::int32_t>(bits);
                if (value >= threshold) {
                    value -= maximum;
                }
                count = value;
            }
        } else {
            return fail("truncated FSE probability");
        }
        count -= 1;
        if (count >= 0) {
            remaining -= count;
        } else {
            remaining -= 1;
        }
        if (symbol > max_symbol) {
            return fail("FSE symbol overflow");
        }
        norm[symbol] = static_cast<std::int16_t>(count);
        symbol += 1U;
        previous_zero = count == 0;
        while (remaining < threshold) {
            bits_needed -= 1;
            threshold >>= 1;
        }
    }

    if (remaining != 1) {
        return fail("FSE probabilities do not terminate");
    }
    for (; symbol <= max_symbol; ++symbol) {
        norm[symbol] = 0;
    }

    offset += reader.byte_position();
    if (table != nullptr) {
        if (!build_table(norm, max_symbol, accuracy_log, *table, error)) {
            return false;
        }
    }
    return true;
}

const Table& predefined_literal_length_table() {
    static const Table table = [] {
        Table built;
        Error ignored;
        (void)build_table(kLiteralDistribution, kLiteralMaxSymbol, 6, built,
                          &ignored);
        return built;
    }();
    return table;
}

const Table& predefined_offset_table() {
    static const Table table = [] {
        Table built;
        Error ignored;
        (void)build_table(kOffsetDistribution, kOffsetMaxSymbol, 5, built,
                          &ignored);
        return built;
    }();
    return table;
}

const Table& predefined_match_length_table() {
    static const Table table = [] {
        Table built;
        Error ignored;
        (void)build_table(kMatchDistribution, kMatchMaxSymbol, 6, built,
                          &ignored);
        return built;
    }();
    return table;
}

}  // namespace fse
}  // namespace zstd_lite
