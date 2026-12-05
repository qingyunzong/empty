#include "zstd_lite/sequence.hpp"

#include <array>
#include <cstdint>

namespace zstd_lite {
namespace seq {
namespace {

const std::array<std::uint32_t, 20> kLiteralBase = {
    16,   18,   20,   22,   24,    28,    32,    40,    48,    64,
    128,  256,  512,  1024, 2048,  4096,  8192,  16384, 32768, 65536};

const std::array<std::uint8_t, 20> kLiteralExtra = {
    1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

const std::array<std::uint32_t, 21> kMatchBase = {
    35,   37,    39,    41,    43,    47,    51,    59,    67,    83,    99,
    131,  259,   515,   1027,  2051,  4099,  8195,  16387, 32771, 65539};

const std::array<std::uint8_t, 21> kMatchExtra = {
    1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

unsigned highest_bit(std::uint64_t value) {
    unsigned result = 0;
    while (value > 1) {
        value >>= 1U;
        result += 1U;
    }
    return result;
}

template <std::size_t N>
bool find_code(std::uint32_t value, std::uint32_t offset_base,
               const std::array<std::uint32_t, N>& bases,
               const std::array<std::uint8_t, N>& extras, unsigned& symbol,
               std::uint32_t& extra, unsigned& extra_bits) {
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t low = bases[i];
        const std::uint64_t high =
            low + (std::uint64_t{1} << extras[i]) - 1U;
        if (value >= low && value <= high) {
            symbol = static_cast<unsigned>(offset_base + i);
            extra = value - bases[i];
            extra_bits = extras[i];
            return true;
        }
    }
    return false;
}

}  // namespace

Baseline literal_baseline(unsigned symbol) {
    if (symbol < 16U) {
        return Baseline{symbol, 0};
    }
    const unsigned index = symbol - 16U;
    if (index >= kLiteralBase.size()) {
        return Baseline{0, 0};
    }
    return Baseline{kLiteralBase[index], kLiteralExtra[index]};
}

Baseline match_baseline(unsigned symbol) {
    if (symbol < 32U) {
        return Baseline{symbol + 3U, 0};
    }
    const unsigned index = symbol - 32U;
    if (index >= kMatchBase.size()) {
        return Baseline{0, 0};
    }
    return Baseline{kMatchBase[index], kMatchExtra[index]};
}

Baseline offset_baseline(unsigned symbol) {
    if (symbol > 31U) {
        return Baseline{0, 0};
    }
    std::uint32_t base = 1U << symbol;
    if (symbol >= 2U) {
        base -= 3U;
    }
    return Baseline{base, static_cast<std::uint8_t>(symbol)};
}

bool literal_code(std::uint32_t value, unsigned& symbol,
                  std::uint32_t& extra, unsigned& extra_bits) {
    if (value < 16U) {
        symbol = value;
        extra = 0;
        extra_bits = 0;
        return true;
    }
    return find_code(value, 16U, kLiteralBase, kLiteralExtra, symbol, extra,
                     extra_bits);
}

bool match_code(std::uint32_t value, unsigned& symbol,
                std::uint32_t& extra, unsigned& extra_bits) {
    if (value >= 3U && value < 35U) {
        symbol = value - 3U;
        extra = 0;
        extra_bits = 0;
        return true;
    }
    return find_code(value, 32U, kMatchBase, kMatchExtra, symbol, extra,
                     extra_bits);
}

bool new_offset_code(std::uint32_t offset, unsigned& symbol,
                     std::uint32_t& extra, unsigned& extra_bits) {
    if (offset == 0) {
        return false;
    }
    const std::uint64_t probe = static_cast<std::uint64_t>(offset) + 3U;
    unsigned log = highest_bit(probe);
    if (log < 2U) {
        log = 2U;
    }
    if (log > 31U) {
        return false;
    }
    const std::uint32_t base = (1U << log) - 3U;
    if (offset < base) {
        return false;
    }
    symbol = log;
    extra = offset - base;
    extra_bits = log;
    return extra < (1U << log);
}

std::uint32_t resolve_repeat_code(std::uint32_t raw_code,
                                  std::uint32_t literal_length,
                                  RepeatOffsets& offsets) {
    if (literal_length == 0) {
        raw_code += 1U;
    }
    switch (raw_code) {
        case 1:
            return offsets.r1;
        case 2: {
            const std::uint32_t value = offsets.r2;
            offsets.r2 = offsets.r1;
            offsets.r1 = value;
            return value;
        }
        case 3: {
            const std::uint32_t value = offsets.r3;
            offsets.r3 = offsets.r2;
            offsets.r2 = offsets.r1;
            offsets.r1 = value;
            return value;
        }
        case 4: {
            const std::uint32_t value = offsets.r1 - 1U;
            offsets.r3 = offsets.r2;
            offsets.r2 = offsets.r1;
            offsets.r1 = value;
            return value;
        }
        default:
            return 0;
    }
}

void push_new_offset(std::uint32_t offset, RepeatOffsets& offsets) {
    offsets.r3 = offsets.r2;
    offsets.r2 = offsets.r1;
    offsets.r1 = offset;
}

OffsetCode encode_offset(std::uint32_t offset, std::uint32_t literal_length,
                         RepeatOffsets& offsets) {
    std::uint32_t raw_code = 0;
    if (literal_length > 0 && offset == offsets.r1) {
        raw_code = 1;
    } else if (offset == offsets.r2) {
        raw_code = literal_length > 0 ? 2U : 1U;
    } else if (offset == offsets.r3) {
        raw_code = literal_length > 0 ? 3U : 2U;
    } else if (literal_length == 0 && offsets.r1 >= 2U &&
               offset == offsets.r1 - 1U) {
        raw_code = 3;
    }

    OffsetCode result;
    if (raw_code != 0) {
        result.is_repeat = true;
        if (raw_code == 1U) {
            result.symbol = 0;
            result.extra = 0;
            result.extra_bits = 0;
        } else {
            result.symbol = 1;
            result.extra = raw_code - 2U;
            result.extra_bits = 1;
        }
        (void)resolve_repeat_code(raw_code, literal_length, offsets);
        return result;
    }

    result.is_repeat = false;
    if (!new_offset_code(offset, result.symbol, result.extra,
                         result.extra_bits)) {
        result.symbol = kOffsetMaxSymbol + 1U;
        return result;
    }
    push_new_offset(offset, offsets);
    return result;
}

bool plan_states(const fse::Table& table,
                 const std::vector<std::uint8_t>& symbols,
                 StatePlan& plan, Error* error) {
    if (symbols.empty()) {
        if (error != nullptr) {
            error->set("cannot plan FSE states for no symbols");
        }
        return false;
    }
    const unsigned last_symbol = symbols.back();
    if (!table.has_symbol(last_symbol)) {
        if (error != nullptr) {
            error->set("symbol missing from FSE table");
        }
        return false;
    }
    unsigned current = table.first_state[last_symbol];
    plan.transition_value.assign(symbols.size() - 1U, 0);
    plan.transition_bits.assign(symbols.size() - 1U, 0);
    for (std::size_t index = symbols.size() - 1U; index > 0; --index) {
        unsigned predecessor = 0;
        if (!table.encode_state(symbols[index - 1U], current, predecessor)) {
            if (error != nullptr) {
                error->set("cannot invert FSE transition");
            }
            return false;
        }
        const fse::DecodeEntry& entry = table.entries[predecessor];
        const std::uint32_t cover = 1U << entry.num_bits;
        if (current < entry.base || current - entry.base >= cover) {
            if (error != nullptr) {
                error->set("FSE transition outside encoding interval");
            }
            return false;
        }
        plan.transition_value[index - 1U] = current - entry.base;
        plan.transition_bits[index - 1U] = entry.num_bits;
        current = predecessor;
    }
    plan.initial_state = static_cast<std::uint16_t>(current);
    return true;
}

}  // namespace seq
}  // namespace zstd_lite
