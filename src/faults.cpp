#include "metacsum/faults.hpp"

#include <algorithm>

namespace metacsum {

std::uint64_t FaultEngine::next_u64() {
    // SplitMix64: deterministic, self-contained pseudo-random source.
    std::uint64_t value = (state_ += 0x9E3779B97F4A7C15ull);
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
    return value ^ (value >> 31);
}

void FaultEngine::fill_random(std::uint8_t* block, std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) {
        block[i] = static_cast<std::uint8_t>(next_u64() & 0xFFu);
    }
}

void FaultEngine::inject_random_bit_flip(std::uint8_t* block,
                                         std::size_t size) {
    const std::uint64_t pick = next_u64();
    const std::size_t byte_index =
        static_cast<std::size_t>(pick % static_cast<std::uint64_t>(size));
    const unsigned bit_index =
        static_cast<unsigned>((pick / static_cast<std::uint64_t>(size)) & 7u);
    block[byte_index] = static_cast<std::uint8_t>(
        block[byte_index] ^ static_cast<std::uint8_t>(1u << bit_index));
}

void FaultEngine::inject_block_swap(std::uint8_t* a,
                                    std::uint8_t* b,
                                    std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) {
        std::swap(a[i], b[i]);
    }
}

void FaultEngine::inject_lost_write(std::uint8_t* current,
                                    const std::uint8_t* stale,
                                    std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) {
        current[i] = stale[i];
    }
}

}  // namespace metacsum
