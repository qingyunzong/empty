#ifndef METACSUM_FAULTS_HPP
#define METACSUM_FAULTS_HPP

#include <cstddef>
#include <cstdint>

#include "metacsum/types.hpp"

namespace metacsum {

// Deterministic, dependency-free fault injection engine used to prove that the
// seeded checksum layer catches every failure class at read time.
class FaultEngine {
public:
    explicit FaultEngine(std::uint64_t seed = 0x9E3779B97F4A7C15ull)
        : state_(seed) {}

    // Flip one deterministic random bit inside the block.
    void inject_random_bit_flip(std::uint8_t* block, std::size_t size);

    // Swap the full byte images of two blocks in place: a misdirected write.
    static void inject_block_swap(std::uint8_t* a,
                                  std::uint8_t* b,
                                  std::size_t size);

    // Overwrite `current` with a residual image from a previous generation:
    // a lost write that resurrects stale on-disk metadata.
    static void inject_lost_write(std::uint8_t* current,
                                  const std::uint8_t* stale,
                                  std::size_t size);

    // Fill a block with pseudo-random bytes (payload generator for tests).
    void fill_random(std::uint8_t* block, std::size_t size);

    std::uint64_t next_u64();

private:
    std::uint64_t state_;
};

}  // namespace metacsum

#endif
