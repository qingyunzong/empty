#ifndef BSI_BITMAP_HPP
#define BSI_BITMAP_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bsi {

// Hybrid compressed bitmap.
//
// Rows are divided into 1024-row chunks.  A chunk with few set bits stores
// sorted 16-bit local row offsets (sparse container); denser chunks store
// sixteen 64-bit words (dense container).  All BSI logical operations are
// word/popcount based and automatically materialize sparse chunks.
class Bitmap {
public:
    static constexpr std::size_t kChunkRows = 1024;
    static constexpr std::size_t kWordsPerChunk = kChunkRows / 64;
    static constexpr std::size_t kSparseLimit = 64;

    Bitmap() noexcept = default;
    explicit Bitmap(std::size_t row_count, bool filled = false);

    std::size_t size() const noexcept { return rows_; }
    std::size_t chunkCount() const noexcept {
        return (rows_ + kChunkRows - static_cast<std::size_t>(1)) / kChunkRows;
    }
    bool empty() const;
    std::size_t cardinality() const;
    bool test(std::size_t row) const;

    Bitmap& set(std::size_t row);
    Bitmap& clear(std::size_t row);
    Bitmap& assign(std::size_t row, bool value);
    Bitmap& setAll();
    Bitmap& clearAll();
    void resize(std::size_t row_count);
    bool equals(const Bitmap& other) const;

    Bitmap& operator|=(const Bitmap& other);
    Bitmap& operator&=(const Bitmap& other);
    Bitmap& andNotAssign(const Bitmap& other);
    Bitmap& xorAssign(const Bitmap& other);

    Bitmap operator~() const;
    Bitmap operator&(const Bitmap& other) const;
    Bitmap operator|(const Bitmap& other) const;
    Bitmap andNot(const Bitmap& other) const;

    std::size_t intersectionCount(const Bitmap& other) const;

    template <typename Visitor>
    void forEachSetBit(Visitor&& visitor) const {
        for (std::size_t chunk_index = 0; chunk_index < chunks_.size(); ++chunk_index) {
            const Chunk& chunk = chunks_[chunk_index];
            const std::size_t base = chunk_index * kChunkRows;
            if (!chunk.dense) {
                for (std::uint16_t local : chunk.sparse) {
                    visitor(base + static_cast<std::size_t>(local));
                }
                continue;
            }
            for (std::size_t word_index = 0; word_index < kWordsPerChunk; ++word_index) {
                std::uint64_t word = chunk.words[word_index];
                while (word != 0) {
                    const int trailing = __builtin_ctzll(static_cast<unsigned long long>(word));
                    const std::size_t local =
                        word_index * 64U + static_cast<std::size_t>(trailing);
                    visitor(base + local);
                    word &= word - static_cast<std::uint64_t>(1);
                }
            }
        }
    }

    std::vector<std::size_t> setBits() const;
    void shiftOr(const Bitmap& source, std::size_t offset);
    void compact();
    std::size_t storedPayloadBytes() const;
    std::size_t denseChunkCount() const;
    std::string describe() const;

private:
    using Word = std::uint64_t;

    struct Chunk {
        std::vector<std::uint16_t> sparse;
        std::vector<Word> words;
        bool dense = false;
    };

    std::size_t rows_ = 0;
    std::vector<Chunk> chunks_;

    static std::size_t chunkOf(std::size_t row) noexcept { return row / kChunkRows; }
    static std::size_t localOf(std::size_t row) noexcept { return row % kChunkRows; }

    static void loadWords(const Chunk& chunk,
                         std::array<Word, kWordsPerChunk>& words);
    static void maskWordTail(std::array<Word, kWordsPerChunk>& words,
                             std::size_t valid_rows);
    static void maskChunkTail(Chunk& chunk, std::size_t valid_rows);
    static void convertToDense(Chunk& chunk);
    static void convertToSparse(Chunk& chunk);
    void storeWords(Chunk& chunk,
                     const std::array<Word, kWordsPerChunk>& words) const;
    void applyBinary(const Bitmap& other, int operation);
    void complementInPlace();
};

} // namespace bsi

#endif
