#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lz4f::detail {

// LZ4 block format decoding.
//
// Decodes one block into `dst`, which must contain the already available
// prefix (dictionary/history) at [0, historySize). New bytes are appended.
// `srcSize` must equal the block's exact encoded length; every input byte is
// required to be consumed.
enum class BlockDecodeError {
    Ok = 0,
    OutOfRangeOffset,
    Malformed,
    OutputTooSmall,
};

BlockDecodeError decodeBlock(const std::uint8_t* src, std::size_t srcSize,
                             std::vector<std::uint8_t>& dst,
                             std::size_t historySize,
                             std::size_t maxOutputSize);

// Greedy LZ4 block encoder with a 64 KiB match window.
//
// In dependent mode the hash table and virtual position counter persist across
// blocks; `history` holds up to 64 KiB of previously encoded bytes. In
// independent mode the table is reset per block and history is empty.
class BlockEncoder {
public:
    static constexpr std::uint32_t kHashLog = 16;
    static constexpr std::uint32_t kHashSize = 1U << kHashLog;

    BlockEncoder() { table_.assign(kHashSize, 0); }

    void resetIndependent() {
        table_.assign(kHashSize, 0);
        virtualPos_ = 0;
        history_.clear();
    }

    void resetDependent() {
        table_.assign(kHashSize, 0);
        virtualPos_ = 0;
        history_.clear();
    }

    // Seed history with an external dictionary (only the final 64 KiB is used).
    void loadDictionary(const std::uint8_t* data, std::size_t size);

    // Encode `src` (must be <= 4 MiB) appending the LZ4 block sequence to out.
    // Returns false only if the virtual position space is exhausted.
    bool encode(const std::uint8_t* src, std::size_t srcSize,
                std::vector<std::uint8_t>& out);

    // Keep the 64 KiB sliding window consistent after a block was emitted.
    void advanceHistory(const std::uint8_t* data, std::size_t size);

    std::uint64_t virtualPos() const noexcept { return virtualPos_; }

private:
    std::uint8_t atVirtual(std::uint64_t vp, const std::uint8_t* src) const;
    static std::uint32_t hash4(std::uint32_t v) noexcept;

    std::vector<std::uint32_t> table_;
    std::vector<std::uint8_t> history_;
    std::uint64_t virtualPos_ = 0;  // virtual position of next block's start
};

}  // namespace lz4f::detail
