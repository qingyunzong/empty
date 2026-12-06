#include "mga/delta.hpp"

#include <array>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace mga {

namespace {

constexpr std::array<std::uint8_t, 4> kDeltaMagic{{'M', 'G', 'D', '1'}};
constexpr std::uint8_t kDeltaVersion = 1;
constexpr std::size_t kHeaderSize = 13;
constexpr std::uint32_t kMaxEncodedPayload =
    std::numeric_limits<std::uint32_t>::max();

enum class TokenTag : std::uint8_t {
    CopyNewer = 0,
    LiteralOlder = 1
};

[[nodiscard]] std::uint32_t checkedU32(std::size_t value, const char* what) {
    if (value > static_cast<std::size_t>(kMaxEncodedPayload)) {
        throw std::length_error(std::string(what) + " exceeds the delta format limit");
    }
    return static_cast<std::uint32_t>(value);
}

void appendU32(std::vector<std::uint8_t>& destination, std::uint32_t value) {
    destination.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    destination.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    destination.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    destination.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
}

void replaceU32(std::vector<std::uint8_t>& destination,
                std::size_t offset,
                std::uint32_t value) {
    destination[offset] = static_cast<std::uint8_t>(value & 0xFFU);
    destination[offset + 1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    destination[offset + 2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    destination[offset + 3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

[[nodiscard]] std::uint32_t readU32(const std::vector<std::uint8_t>& source,
                                    std::size_t offset) {
    if (offset > source.size() || source.size() - offset < 4U) {
        throw std::runtime_error("truncated 32-bit field in delta");
    }
    return static_cast<std::uint32_t>(source[offset]) |
           (static_cast<std::uint32_t>(source[offset + 1]) << 8U) |
           (static_cast<std::uint32_t>(source[offset + 2]) << 16U) |
           (static_cast<std::uint32_t>(source[offset + 3]) << 24U);
}

void appendCopyToken(std::vector<std::uint8_t>& encoded,
                     std::uint32_t offset,
                     std::uint32_t length,
                     std::uint32_t& tokenCount) {
    if (length == 0U) {
        throw std::invalid_argument("delta copy token must be nonempty");
    }
    if (tokenCount == std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error("delta token count overflow");
    }
    encoded.push_back(static_cast<std::uint8_t>(TokenTag::CopyNewer));
    appendU32(encoded, offset);
    appendU32(encoded, length);
    ++tokenCount;
}

void appendLiteralToken(std::vector<std::uint8_t>& encoded,
                        const std::vector<std::uint8_t>& older,
                        std::uint32_t offset,
                        std::uint32_t length,
                        std::uint32_t& tokenCount) {
    if (length == 0U) {
        throw std::invalid_argument("delta literal token must be nonempty");
    }
    if (tokenCount == std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error("delta token count overflow");
    }
    const std::size_t begin = static_cast<std::size_t>(offset);
    const std::size_t end = begin + static_cast<std::size_t>(length);
    if (begin > older.size() || end > older.size()) {
        throw std::invalid_argument("delta literal range is outside the older image");
    }
    encoded.push_back(static_cast<std::uint8_t>(TokenTag::LiteralOlder));
    appendU32(encoded, length);
    encoded.insert(encoded.end(),
                   older.begin() + static_cast<std::ptrdiff_t>(begin),
                   older.begin() + static_cast<std::ptrdiff_t>(end));
    ++tokenCount;
}

void validateHeader(const std::vector<std::uint8_t>& encoded) {
    if (encoded.size() < kHeaderSize) {
        throw std::runtime_error("delta is smaller than its header");
    }
    for (std::size_t index = 0; index < kDeltaMagic.size(); ++index) {
        if (encoded[index] != kDeltaMagic[index]) {
            throw std::runtime_error("delta magic does not match");
        }
    }
    if (encoded[4] != kDeltaVersion) {
        throw std::runtime_error("unsupported delta format version");
    }
}

[[nodiscard]] std::size_t checkedOutputSize(std::size_t current,
                                            std::size_t addition,
                                            std::size_t oldSize) {
    if (addition > oldSize || current > oldSize - addition) {
        throw std::runtime_error("delta reconstruction exceeds the older image size");
    }
    return current + addition;
}

}

std::vector<std::uint8_t>
DeltaCodec::create(const std::vector<std::uint8_t>& older,
                   const std::vector<std::uint8_t>& newer) {
    const std::uint32_t oldSize = checkedU32(older.size(), "older image");
    (void)checkedU32(newer.size(), "newer image");

    std::vector<std::uint8_t> encoded;
    encoded.reserve(kHeaderSize + older.size());
    encoded.insert(encoded.end(), kDeltaMagic.begin(), kDeltaMagic.end());
    encoded.push_back(kDeltaVersion);
    appendU32(encoded, oldSize);
    const std::size_t tokenCountOffset = encoded.size();
    appendU32(encoded, 0U);

    std::uint32_t tokenCount = 0;
    if (older.size() == newer.size()) {
        std::size_t position = 0;
        while (position < older.size()) {
            const bool equal = older[position] == newer[position];
            const std::size_t runBegin = position;
            ++position;
            while (position < older.size() &&
                   (older[position] == newer[position]) == equal) {
                ++position;
            }
            const std::uint32_t runLength =
                checkedU32(position - runBegin, "delta run");
            if (equal) {
                appendCopyToken(encoded,
                                checkedU32(runBegin, "copy offset"),
                                runLength,
                                tokenCount);
            } else {
                appendLiteralToken(encoded,
                                   older,
                                   checkedU32(runBegin, "literal offset"),
                                   runLength,
                                   tokenCount);
            }
        }
    } else {
        const std::size_t commonLimit = older.size() < newer.size() ? older.size() : newer.size();
        std::size_t prefix = 0;
        while (prefix < commonLimit && older[prefix] == newer[prefix]) {
            ++prefix;
        }
        std::size_t suffix = 0;
        while (suffix < commonLimit - prefix &&
               older[older.size() - 1U - suffix] == newer[newer.size() - 1U - suffix]) {
            ++suffix;
        }

        if (prefix > 0U) {
            appendCopyToken(encoded,
                            0U,
                            checkedU32(prefix, "prefix length"),
                            tokenCount);
        }
        const std::size_t oldMiddleBegin = prefix;
        const std::size_t oldMiddleLength = older.size() - prefix - suffix;
        if (oldMiddleLength > 0U) {
            appendLiteralToken(encoded,
                               older,
                               checkedU32(oldMiddleBegin, "literal offset"),
                               checkedU32(oldMiddleLength, "literal length"),
                               tokenCount);
        }
        if (suffix > 0U) {
            const std::size_t suffixBegin = newer.size() - suffix;
            appendCopyToken(encoded,
                            checkedU32(suffixBegin, "copy offset"),
                            checkedU32(suffix, "copy length"),
                            tokenCount);
        }
    }

    replaceU32(encoded, tokenCountOffset, tokenCount);
    return encoded;
}

std::vector<std::uint8_t>
DeltaCodec::apply(const std::vector<std::uint8_t>& encoded,
                  const std::vector<std::uint8_t>& newer) {
    validateHeader(encoded);
    const std::uint32_t oldSize32 = readU32(encoded, 5U);
    const std::uint32_t tokenCount = readU32(encoded, 9U);
    const std::size_t oldSize = static_cast<std::size_t>(oldSize32);
    std::vector<std::uint8_t> reconstructed;
    reconstructed.reserve(oldSize);

    std::size_t position = kHeaderSize;
    for (std::uint32_t tokenIndex = 0; tokenIndex < tokenCount; ++tokenIndex) {
        if (position >= encoded.size()) {
            throw std::runtime_error("delta ended before all tokens were decoded");
        }
        const std::uint8_t rawTag = encoded[position];
        ++position;
        if (rawTag == static_cast<std::uint8_t>(TokenTag::CopyNewer)) {
            const std::uint32_t offset = readU32(encoded, position);
            position += 4U;
            const std::uint32_t length = readU32(encoded, position);
            position += 4U;
            if (length == 0U) {
                throw std::runtime_error("delta contains an empty copy token");
            }
            const std::uint64_t end = static_cast<std::uint64_t>(offset) +
                                      static_cast<std::uint64_t>(length);
            if (end > static_cast<std::uint64_t>(newer.size())) {
                throw std::runtime_error("delta copy token exceeds the newer image");
            }
            const std::size_t copyBegin = static_cast<std::size_t>(offset);
            const std::size_t copyEnd = static_cast<std::size_t>(end);
            (void)checkedOutputSize(reconstructed.size(),
                                    static_cast<std::size_t>(length),
                                    oldSize);
            reconstructed.insert(
                reconstructed.end(),
                newer.begin() + static_cast<std::ptrdiff_t>(copyBegin),
                newer.begin() + static_cast<std::ptrdiff_t>(copyEnd));
        } else if (rawTag == static_cast<std::uint8_t>(TokenTag::LiteralOlder)) {
            const std::uint32_t length = readU32(encoded, position);
            position += 4U;
            if (length == 0U) {
                throw std::runtime_error("delta contains an empty literal token");
            }
            const std::size_t literalLength = static_cast<std::size_t>(length);
            if (position > encoded.size() || encoded.size() - position < literalLength) {
                throw std::runtime_error("delta literal token is truncated");
            }
            (void)checkedOutputSize(reconstructed.size(), literalLength, oldSize);
            reconstructed.insert(
                reconstructed.end(),
                encoded.begin() + static_cast<std::ptrdiff_t>(position),
                encoded.begin() + static_cast<std::ptrdiff_t>(position + literalLength));
            position += literalLength;
        } else {
            throw std::runtime_error("delta contains an unknown token tag");
        }
    }

    if (position != encoded.size()) {
        throw std::runtime_error("delta contains trailing bytes");
    }
    if (reconstructed.size() != oldSize) {
        throw std::runtime_error("delta reconstruction produced the wrong size");
    }
    return reconstructed;
}

DeltaInfo DeltaCodec::inspect(const std::vector<std::uint8_t>& encoded) {
    validateHeader(encoded);
    DeltaInfo info;
    info.oldSize = static_cast<std::size_t>(readU32(encoded, 5U));
    info.tokenCount = static_cast<std::size_t>(readU32(encoded, 9U));
    info.encodedSize = encoded.size();

    std::size_t position = kHeaderSize;
    for (std::size_t tokenIndex = 0; tokenIndex < info.tokenCount; ++tokenIndex) {
        if (position >= encoded.size()) {
            throw std::runtime_error("delta ended before all tokens were inspected");
        }
        const std::uint8_t rawTag = encoded[position];
        ++position;
        if (rawTag == static_cast<std::uint8_t>(TokenTag::CopyNewer)) {
            const std::uint32_t length = readU32(encoded, position + 4U);
            info.copiedBytes += static_cast<std::size_t>(length);
            position += 8U;
        } else if (rawTag == static_cast<std::uint8_t>(TokenTag::LiteralOlder)) {
            const std::uint32_t length = readU32(encoded, position);
            position += 4U;
            const std::size_t literalLength = static_cast<std::size_t>(length);
            if (position > encoded.size() || encoded.size() - position < literalLength) {
                throw std::runtime_error("delta literal token is truncated");
            }
            info.literalBytes += literalLength;
            position += literalLength;
        } else {
            throw std::runtime_error("delta contains an unknown token tag");
        }
    }
    if (position != encoded.size()) {
        throw std::runtime_error("delta contains trailing bytes");
    }
    return info;
}

DeltaPatch::DeltaPatch(std::vector<std::uint8_t> encoded)
    : encoded_(std::move(encoded)) {
}

DeltaPatch DeltaPatch::create(const std::vector<std::uint8_t>& older,
                              const std::vector<std::uint8_t>& newer) {
    return DeltaPatch(DeltaCodec::create(older, newer));
}

std::vector<std::uint8_t>
DeltaPatch::apply(const std::vector<std::uint8_t>& newer) const {
    return DeltaCodec::apply(encoded_, newer);
}

DeltaInfo DeltaPatch::info() const {
    return DeltaCodec::inspect(encoded_);
}

bool DeltaPatch::empty() const noexcept {
    return encoded_.empty();
}

std::size_t DeltaPatch::size() const noexcept {
    return encoded_.size();
}

const std::vector<std::uint8_t>& DeltaPatch::encoded() const noexcept {
    return encoded_;
}

}
