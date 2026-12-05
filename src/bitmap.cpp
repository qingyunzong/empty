#include "bsi/bitmap.hpp"

#include <algorithm>
#include <stdexcept>
#include <sstream>

namespace bsi {

namespace {

enum BinaryOperation {
    kBinaryAnd = 0,
    kBinaryOr = 1,
    kBinaryAndNot = 2,
    kBinaryXor = 3,
};

int popcount64(std::uint64_t value) noexcept {
    return __builtin_popcountll(static_cast<unsigned long long>(value));
}

} // namespace

Bitmap::Bitmap(std::size_t row_count, bool filled)
    : rows_(row_count), chunks_(chunkCount()) {
    if (filled) {
        setAll();
    }
}

bool Bitmap::empty() const {
    return cardinality() == 0;
}

std::size_t Bitmap::cardinality() const {
    std::size_t result = 0;
    for (const Chunk& chunk : chunks_) {
        if (!chunk.dense) {
            result += chunk.sparse.size();
        } else {
            for (Word word : chunk.words) {
                result += static_cast<std::size_t>(popcount64(word));
            }
        }
    }
    return result;
}

bool Bitmap::test(std::size_t row) const {
    if (row >= rows_) {
        throw std::out_of_range("Bitmap::test: row is outside the bitmap");
    }
    const Chunk& chunk = chunks_[chunkOf(row)];
    const std::size_t local = localOf(row);
    if (!chunk.dense) {
        const auto position = static_cast<std::uint16_t>(local);
        return std::binary_search(chunk.sparse.begin(), chunk.sparse.end(), position);
    }
    const Word mask = Word(1) << static_cast<unsigned>(local % 64U);
    return (chunk.words[local / 64U] & mask) != 0;
}

Bitmap& Bitmap::set(std::size_t row) {
    if (row >= rows_) {
        throw std::out_of_range("Bitmap::set: row is outside the bitmap");
    }
    Chunk& chunk = chunks_[chunkOf(row)];
    const std::size_t local = localOf(row);
    const auto position = static_cast<std::uint16_t>(local);

    if (!chunk.dense) {
        auto it = std::lower_bound(chunk.sparse.begin(), chunk.sparse.end(), position);
        if (it != chunk.sparse.end() && *it == position) {
            return *this;
        }
        chunk.sparse.insert(it, position);
        if (chunk.sparse.size() > kSparseLimit) {
            convertToDense(chunk);
        }
        return *this;
    }

    const Word mask = Word(1) << static_cast<unsigned>(local % 64U);
    chunk.words[local / 64U] |= mask;
    return *this;
}

Bitmap& Bitmap::clear(std::size_t row) {
    if (row >= rows_) {
        throw std::out_of_range("Bitmap::clear: row is outside the bitmap");
    }
    Chunk& chunk = chunks_[chunkOf(row)];
    const std::size_t local = localOf(row);

    if (!chunk.dense) {
        const auto position = static_cast<std::uint16_t>(local);
        auto it = std::lower_bound(chunk.sparse.begin(), chunk.sparse.end(), position);
        if (it != chunk.sparse.end() && *it == position) {
            chunk.sparse.erase(it);
        }
        return *this;
    }

    const Word mask = Word(1) << static_cast<unsigned>(local % 64U);
    chunk.words[local / 64U] &= ~mask;
    return *this;
}

Bitmap& Bitmap::assign(std::size_t row, bool value) {
    return value ? set(row) : clear(row);
}

Bitmap& Bitmap::setAll() {
    for (std::size_t chunk_index = 0; chunk_index < chunks_.size(); ++chunk_index) {
        Chunk& chunk = chunks_[chunk_index];
        chunk.dense = true;
        chunk.sparse.clear();
        chunk.words.assign(kWordsPerChunk, ~Word(0));
        const std::size_t start = chunk_index * kChunkRows;
        const std::size_t valid_rows = std::min(kChunkRows, rows_ - start);
        maskChunkTail(chunk, valid_rows);
    }
    return *this;
}

Bitmap& Bitmap::clearAll() {
    chunks_.assign(chunkCount(), Chunk{});
    return *this;
}

void Bitmap::resize(std::size_t row_count) {
    if (row_count == rows_) {
        return;
    }
    const std::size_t new_chunk_count =
        (row_count + kChunkRows - static_cast<std::size_t>(1)) / kChunkRows;
    chunks_.resize(new_chunk_count);

    if (row_count < rows_ && new_chunk_count > 0) {
        const std::size_t last_chunk = new_chunk_count - 1;
        const std::size_t valid_rows = row_count - last_chunk * kChunkRows;
        maskChunkTail(chunks_[last_chunk], valid_rows);
    }
    rows_ = row_count;
}

bool Bitmap::equals(const Bitmap& other) const {
    if (rows_ != other.rows_) {
        return false;
    }
    std::array<Word, kWordsPerChunk> left{};
    std::array<Word, kWordsPerChunk> right{};
    for (std::size_t chunk_index = 0; chunk_index < chunks_.size(); ++chunk_index) {
        loadWords(chunks_[chunk_index], left);
        loadWords(other.chunks_[chunk_index], right);
        if (left != right) {
            return false;
        }
    }
    return true;
}

Bitmap& Bitmap::operator|=(const Bitmap& other) {
    applyBinary(other, kBinaryOr);
    return *this;
}

Bitmap& Bitmap::operator&=(const Bitmap& other) {
    applyBinary(other, kBinaryAnd);
    return *this;
}

Bitmap& Bitmap::andNotAssign(const Bitmap& other) {
    applyBinary(other, kBinaryAndNot);
    return *this;
}

Bitmap& Bitmap::xorAssign(const Bitmap& other) {
    applyBinary(other, kBinaryXor);
    return *this;
}

Bitmap Bitmap::operator~() const {
    Bitmap result = *this;
    result.complementInPlace();
    return result;
}

Bitmap Bitmap::operator&(const Bitmap& other) const {
    Bitmap result = *this;
    result &= other;
    return result;
}

Bitmap Bitmap::operator|(const Bitmap& other) const {
    Bitmap result = *this;
    result |= other;
    return result;
}

Bitmap Bitmap::andNot(const Bitmap& other) const {
    Bitmap result = *this;
    result.andNotAssign(other);
    return result;
}

std::size_t Bitmap::intersectionCount(const Bitmap& other) const {
    std::size_t result = 0;
    std::array<Word, kWordsPerChunk> left{};
    std::array<Word, kWordsPerChunk> right{};

    for (std::size_t chunk_index = 0; chunk_index < chunks_.size(); ++chunk_index) {
        loadWords(chunks_[chunk_index], left);
        right.fill(0);
        if (chunk_index < other.chunks_.size()) {
            loadWords(other.chunks_[chunk_index], right);
        }
        for (std::size_t word_index = 0; word_index < kWordsPerChunk; ++word_index) {
            result += static_cast<std::size_t>(
                popcount64(left[word_index] & right[word_index]));
        }
    }
    return result;
}

std::vector<std::size_t> Bitmap::setBits() const {
    std::vector<std::size_t> result;
    result.reserve(cardinality());
    forEachSetBit([&](std::size_t row) { result.push_back(row); });
    return result;
}

void Bitmap::shiftOr(const Bitmap& source, std::size_t offset) {
    const std::size_t required_rows = offset + source.size();
    if (required_rows > rows_) {
        resize(required_rows);
    }
    source.forEachSetBit([&](std::size_t row) { set(offset + row); });
}

void Bitmap::compact() {
    for (Chunk& chunk : chunks_) {
        if (chunk.dense) {
            std::size_t count = 0;
            for (Word word : chunk.words) {
                count += static_cast<std::size_t>(popcount64(word));
            }
            if (count <= kSparseLimit) {
                convertToSparse(chunk);
            }
        } else if (chunk.sparse.size() > kSparseLimit) {
            convertToDense(chunk);
        }
    }
}

std::size_t Bitmap::storedPayloadBytes() const {
    std::size_t result = 0;
    for (const Chunk& chunk : chunks_) {
        if (chunk.dense) {
            result += chunk.words.size() * sizeof(Word);
        } else {
            result += chunk.sparse.size() * sizeof(std::uint16_t);
        }
    }
    return result;
}

std::size_t Bitmap::denseChunkCount() const {
    std::size_t result = 0;
    for (const Chunk& chunk : chunks_) {
        if (chunk.dense) {
            ++result;
        }
    }
    return result;
}

std::string Bitmap::describe() const {
    std::ostringstream stream;
    stream << "Bitmap(rows=" << rows_ << ", set=" << cardinality()
           << ", chunks=" << chunks_.size() << ", dense_chunks=" << denseChunkCount()
           << ", payload_bytes=" << storedPayloadBytes() << ')';
    return stream.str();
}

void Bitmap::loadWords(const Chunk& chunk,
                       std::array<Word, kWordsPerChunk>& words) {
    words.fill(0);
    if (chunk.dense) {
        for (std::size_t word_index = 0; word_index < kWordsPerChunk; ++word_index) {
            words[word_index] = chunk.words[word_index];
        }
        return;
    }
    for (std::uint16_t local_position : chunk.sparse) {
        const std::size_t local = static_cast<std::size_t>(local_position);
        words[local / 64U] |= Word(1) << static_cast<unsigned>(local % 64U);
    }
}

void Bitmap::maskWordTail(std::array<Word, kWordsPerChunk>& words,
                          std::size_t valid_rows) {
    for (std::size_t word_index = 0; word_index < kWordsPerChunk; ++word_index) {
        const std::size_t start = word_index * 64U;
        if (start >= valid_rows) {
            words[word_index] = 0;
        } else {
            const std::size_t valid_bits = valid_rows - start;
            if (valid_bits < 64U) {
                words[word_index] &= (Word(1) << static_cast<unsigned>(valid_bits)) - 1;
            }
        }
    }
}

void Bitmap::maskChunkTail(Chunk& chunk, std::size_t valid_rows) {
    if (!chunk.dense) {
        const auto limit = static_cast<std::uint16_t>(valid_rows);
        auto it = std::lower_bound(chunk.sparse.begin(), chunk.sparse.end(), limit);
        chunk.sparse.erase(it, chunk.sparse.end());
        return;
    }

    for (std::size_t word_index = 0; word_index < kWordsPerChunk; ++word_index) {
        const std::size_t start = word_index * 64U;
        if (start >= valid_rows) {
            chunk.words[word_index] = 0;
        } else {
            const std::size_t valid_bits = valid_rows - start;
            if (valid_bits < 64U) {
                chunk.words[word_index] &=
                    (Word(1) << static_cast<unsigned>(valid_bits)) - 1;
            }
        }
    }
}

void Bitmap::convertToDense(Chunk& chunk) {
    chunk.words.assign(kWordsPerChunk, 0);
    for (std::uint16_t local_position : chunk.sparse) {
        const std::size_t local = static_cast<std::size_t>(local_position);
        chunk.words[local / 64U] |= Word(1) << static_cast<unsigned>(local % 64U);
    }
    chunk.sparse.clear();
    chunk.dense = true;
}

void Bitmap::convertToSparse(Chunk& chunk) {
    std::vector<std::uint16_t> sparse;
    std::size_t count = 0;
    for (Word word : chunk.words) {
        count += static_cast<std::size_t>(popcount64(word));
    }
    sparse.reserve(count);

    for (std::size_t word_index = 0; word_index < kWordsPerChunk; ++word_index) {
        Word word = chunk.words[word_index];
        while (word != 0) {
            const int trailing = __builtin_ctzll(static_cast<unsigned long long>(word));
            const std::size_t local = word_index * 64U + static_cast<std::size_t>(trailing);
            sparse.push_back(static_cast<std::uint16_t>(local));
            word &= word - static_cast<std::uint64_t>(1);
        }
    }

    std::vector<Word>().swap(chunk.words);
    chunk.sparse.swap(sparse);
    chunk.dense = false;
}

void Bitmap::storeWords(Chunk& chunk,
                        const std::array<Word, kWordsPerChunk>& words) const {
    std::size_t count = 0;
    for (Word word : words) {
        count += static_cast<std::size_t>(popcount64(word));
    }

    if (count <= kSparseLimit) {
        std::vector<std::uint16_t> sparse;
        sparse.reserve(count);
        for (std::size_t word_index = 0; word_index < kWordsPerChunk; ++word_index) {
            Word word = words[word_index];
            while (word != 0) {
                const int trailing = __builtin_ctzll(static_cast<unsigned long long>(word));
                const std::size_t local =
                    word_index * 64U + static_cast<std::size_t>(trailing);
                sparse.push_back(static_cast<std::uint16_t>(local));
                word &= word - static_cast<std::uint64_t>(1);
            }
        }
        std::vector<Word>().swap(chunk.words);
        chunk.sparse = std::move(sparse);
        chunk.dense = false;
        return;
    }

    chunk.sparse.clear();
    chunk.words.assign(words.begin(), words.end());
    chunk.dense = true;
}

void Bitmap::applyBinary(const Bitmap& other, int operation) {
    std::array<Word, kWordsPerChunk> left{};
    std::array<Word, kWordsPerChunk> right{};
    std::array<Word, kWordsPerChunk> result{};

    for (std::size_t chunk_index = 0; chunk_index < chunks_.size(); ++chunk_index) {
        loadWords(chunks_[chunk_index], left);
        right.fill(0);
        if (chunk_index < other.chunks_.size()) {
            loadWords(other.chunks_[chunk_index], right);
        }

        for (std::size_t word_index = 0; word_index < kWordsPerChunk; ++word_index) {
            const Word a = left[word_index];
            const Word b = right[word_index];
            switch (operation) {
                case kBinaryAnd:
                    result[word_index] = a & b;
                    break;
                case kBinaryOr:
                    result[word_index] = a | b;
                    break;
                case kBinaryAndNot:
                    result[word_index] = a & ~b;
                    break;
                case kBinaryXor:
                    result[word_index] = a ^ b;
                    break;
                default:
                    throw std::invalid_argument("Bitmap: unknown binary operation");
            }
        }
        storeWords(chunks_[chunk_index], result);
    }
}

void Bitmap::complementInPlace() {
    std::array<Word, kWordsPerChunk> words{};
    for (std::size_t chunk_index = 0; chunk_index < chunks_.size(); ++chunk_index) {
        loadWords(chunks_[chunk_index], words);
        for (Word& word : words) {
            word = ~word;
        }
        const std::size_t start = chunk_index * kChunkRows;
        const std::size_t valid_rows = std::min(kChunkRows, rows_ - start);
        maskWordTail(words, valid_rows);
        storeWords(chunks_[chunk_index], words);
    }
}

} // namespace bsi
