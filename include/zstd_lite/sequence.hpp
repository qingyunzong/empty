#ifndef ZSTD_LITE_SEQUENCE_HPP
#define ZSTD_LITE_SEQUENCE_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

#include "zstd_lite/common.hpp"
#include "zstd_lite/fse.hpp"

namespace zstd_lite {
namespace seq {

constexpr unsigned kLiteralMaxSymbol = 35;
constexpr unsigned kOffsetMaxSymbol = 31;
constexpr unsigned kMatchMaxSymbol = 52;
constexpr std::uint32_t kMinMatchLength = 3;
constexpr std::uint32_t kMaxMatchLength = 131074;

struct Baseline {
    std::uint32_t value = 0;
    std::uint8_t extra_bits = 0;
};

Baseline literal_baseline(unsigned symbol);
Baseline offset_baseline(unsigned symbol);
Baseline match_baseline(unsigned symbol);

bool literal_code(std::uint32_t value, unsigned& symbol,
                  std::uint32_t& extra, unsigned& extra_bits);
bool match_code(std::uint32_t value, unsigned& symbol,
                std::uint32_t& extra, unsigned& extra_bits);
bool new_offset_code(std::uint32_t offset, unsigned& symbol,
                     std::uint32_t& extra, unsigned& extra_bits);

// RFC 8878 3.1.1.5 repeat-offset state.
struct RepeatOffsets {
    std::uint32_t r1 = 1;
    std::uint32_t r2 = 4;
    std::uint32_t r3 = 8;
};

// Apply repeat-code raw 1..4, including the Literal_Length == 0 bump.
std::uint32_t resolve_repeat_code(std::uint32_t raw_code,
                                  std::uint32_t literal_length,
                                  RepeatOffsets& offsets);

// Push an explicitly coded offset into the repeat history.
void push_new_offset(std::uint32_t offset, RepeatOffsets& offsets);

struct OffsetCode {
    unsigned symbol = 0;
    std::uint32_t extra = 0;
    unsigned extra_bits = 0;
    bool is_repeat = false;
};

// Choose the cheapest repeat code when possible, otherwise a new offset.
OffsetCode encode_offset(std::uint32_t offset, std::uint32_t literal_length,
                         RepeatOffsets& offsets);

struct StatePlan {
    std::uint16_t initial_state = 0;
    std::vector<std::uint32_t> transition_value;
    std::vector<std::uint8_t> transition_bits;
};

bool plan_states(const fse::Table& table,
                 const std::vector<std::uint8_t>& symbols,
                 StatePlan& plan, Error* error);

}  // namespace seq
}  // namespace zstd_lite

#endif
