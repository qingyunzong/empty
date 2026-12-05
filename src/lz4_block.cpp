#include "lz4_block.hpp"

#include <cstring>

namespace lz4f::detail {

namespace {

constexpr std::size_t kMaxWindow = 64U * 1024U;
constexpr std::size_t kMinMatch = 4U;
constexpr std::size_t kLastLiterals = 5U;

std::uint32_t readLe32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

void writeLe16(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFU));
}

void writeLengthExtension(std::vector<std::uint8_t>& out, std::size_t extra) {
    while (extra >= 255U) {
        out.push_back(0xFFU);
        extra -= 255U;
    }
    out.push_back(static_cast<std::uint8_t>(extra));
}

}  // namespace

BlockDecodeError decodeBlock(const std::uint8_t* src, std::size_t srcSize,
                             std::vector<std::uint8_t>& dst,
                             std::size_t historySize,
                             std::size_t maxOutputSize) {
    std::size_t ip = 0;
    std::size_t op = dst.size();
    if (op < historySize) {
        return BlockDecodeError::Malformed;
    }

    while (ip < srcSize) {
        const std::uint8_t token = src[ip++];

        // ---- literal length ----
        std::size_t litLen = static_cast<std::size_t>(token >> 4);
        if (litLen == 15U) {
            std::uint8_t b;
            do {
                if (ip >= srcSize) {
                    return BlockDecodeError::Malformed;
                }
                b = src[ip++];
                litLen += b;
            } while (b == 0xFFU);
        }
        if (litLen > srcSize - ip) {
            return BlockDecodeError::Malformed;
        }
        const std::size_t produced = op - historySize;
        if (litLen > maxOutputSize - produced) {
            return BlockDecodeError::OutputTooSmall;
        }
        dst.resize(op + litLen);
        std::memcpy(dst.data() + op, src + ip, litLen);
        ip += litLen;
        op += litLen;

        // The final sequence contains literals only: once the encoded input
        // is exhausted, no offset/match may follow.
        if (ip == srcSize) {
            break;
        }

        // ---- offset ----
        if (ip + 2U > srcSize) {
            return BlockDecodeError::Malformed;
        }
        const std::uint32_t offset =
            static_cast<std::uint32_t>(src[ip]) |
            (static_cast<std::uint32_t>(src[ip + 1]) << 8);
        ip += 2U;
        if (offset == 0U || offset > op) {
            return BlockDecodeError::OutOfRangeOffset;
        }

        // ---- match length ----
        std::size_t matchLen = static_cast<std::size_t>(token & 0x0FU);
        if (matchLen == 15U) {
            std::uint8_t b;
            do {
                if (ip >= srcSize) {
                    return BlockDecodeError::Malformed;
                }
                b = src[ip++];
                matchLen += b;
            } while (b == 0xFFU);
        }
        if (ip > srcSize) {
            return BlockDecodeError::Malformed;
        }
        matchLen += kMinMatch;
        if (matchLen > maxOutputSize - (op - historySize)) {
            return BlockDecodeError::OutputTooSmall;
        }

        // Overlapping copy. When matchLength < offset the source and target
        // ranges never overlap; otherwise (e.g. offset == 1 RLE expansion)
        // copy byte by byte so each read observes bytes just emitted.
        dst.resize(op + matchLen);
        const std::size_t matchSrc = op - offset;
        std::uint8_t* base = dst.data();
        if (matchLen < offset) {
            // Ranges do not overlap: a single safe copy.
            std::memcpy(base + op, base + matchSrc, matchLen);
        } else {
            // Overlapping copy (e.g. offset == 1 RLE). Copy byte by byte so
            // every newly written byte is visible to the next read; this is
            // exactly the LZ4 "output position - offset" semantics.
            for (std::size_t k = 0; k < matchLen; ++k) {
                base[op + k] = base[matchSrc + k];
            }
        }
        op += matchLen;
    }

    return BlockDecodeError::Ok;
}

std::uint32_t BlockEncoder::hash4(std::uint32_t v) noexcept {
    v *= 2654435761U;
    return v >> (32U - kHashLog);
}

void BlockEncoder::loadDictionary(const std::uint8_t* data, std::size_t size) {
    const std::size_t keep = size > kMaxWindow ? kMaxWindow : size;
    history_.assign(data + (size - keep), data + size);
    virtualPos_ = history_.size();
    table_.assign(kHashSize, 0);
    for (std::size_t i = 0; i + 4U <= history_.size(); ++i) {
        const std::uint32_t h = hash4(readLe32(history_.data() + i));
        table_[h] = static_cast<std::uint32_t>(i) + 1U;  // +1: 0 means empty
    }
}

std::uint8_t BlockEncoder::atVirtual(std::uint64_t vp, const std::uint8_t* src) const {
    if (vp >= virtualPos_) {
        const std::size_t idx = static_cast<std::size_t>(vp - virtualPos_);
        return src[idx];
    }
    const std::uint64_t base = virtualPos_ - history_.size();
    return history_[static_cast<std::size_t>(vp - base)];
}

void BlockEncoder::advanceHistory(const std::uint8_t* data, std::size_t size) {
    history_.insert(history_.end(), data, data + size);
    if (history_.size() > kMaxWindow) {
        history_.erase(history_.begin(),
                       history_.begin() +
                           static_cast<std::ptrdiff_t>(history_.size() - kMaxWindow));
    }
    virtualPos_ += size;
}

bool BlockEncoder::encode(const std::uint8_t* src, std::size_t srcSize,
                          std::vector<std::uint8_t>& out) {
    if (srcSize == 0U) {
        return true;
    }
    if (virtualPos_ + srcSize > 0xFFFFFFFFULL - kMaxWindow) {
        return false;
    }
    const std::uint64_t base = virtualPos_;

    // A match may only start when at least 12 bytes remain, guaranteeing the
    // final >= 5 bytes are emitted as pure literals (LZ4 block safety rule).
    const std::size_t mflimit = srcSize > 12U ? srcSize - 12U : 0U;
    std::size_t anchor = 0;
    std::size_t ip = 0;

    while (ip < mflimit) {
        const std::uint32_t h = hash4(readLe32(src + ip));
        const std::uint32_t stored = table_[h];
        table_[h] = static_cast<std::uint32_t>(base + ip) + 1U;

        std::size_t matchLen = 0;
        std::uint32_t matchOffset = 0;
        if (stored != 0U) {
            const std::uint64_t candidateVp = static_cast<std::uint64_t>(stored) - 1U;
            const std::uint64_t off = base + ip - candidateVp;
            if (off >= 1U && off <= kMaxWindow) {
                bool fourEqual = true;
                for (std::size_t k = 0; k < kMinMatch; ++k) {
                    if (atVirtual(candidateVp + k, src) != src[ip + k]) {
                        fourEqual = false;
                        break;
                    }
                }
                if (fourEqual) {
                    matchOffset = static_cast<std::uint32_t>(off);
                    matchLen = kMinMatch;
                    const std::size_t maxMatch = srcSize - ip - kLastLiterals;
                    while (matchLen < maxMatch &&
                           atVirtual(candidateVp + matchLen, src) ==
                               src[ip + matchLen]) {
                        ++matchLen;
                    }
                }
            }
        }

        if (matchLen == 0U) {
            ++ip;
            continue;
        }

        // Emit: token, extended literal length, literals, LE16 offset,
        // extended match length.
        const std::size_t litLen = ip - anchor;
        const std::size_t matchExtra = matchLen - kMinMatch;
        const std::uint8_t token =
            static_cast<std::uint8_t>((litLen >= 15U ? 15U : litLen) << 4 |
                                      (matchExtra >= 15U ? 15U : matchExtra));
        out.push_back(token);
        if (litLen >= 15U) {
            writeLengthExtension(out, litLen - 15U);
        }
        out.insert(out.end(), src + anchor, src + ip);
        writeLe16(out, matchOffset);
        if (matchExtra >= 15U) {
            writeLengthExtension(out, matchExtra - 15U);
        }

        const std::size_t matchStart = ip;
        ip += matchLen;
        anchor = ip;

        // Index positions covered by the match (the next loop handles ip).
        for (std::size_t j = matchStart + 1U; j + 1U < ip && j < mflimit; ++j) {
            const std::uint32_t hh = hash4(readLe32(src + j));
            table_[hh] = static_cast<std::uint32_t>(base + j) + 1U;
        }
    }

    // Trailing literals: final sequence carries no offset/match.
    const std::size_t litLen = srcSize - anchor;
    const std::uint8_t token =
        static_cast<std::uint8_t>(litLen >= 15U ? 0xF0U : (litLen << 4));
    out.push_back(token);
    if (litLen >= 15U) {
        writeLengthExtension(out, litLen - 15U);
    }
    out.insert(out.end(), src + anchor, src + srcSize);
    return true;
}

}  // namespace lz4f::detail
