#include "per/per_codec.hpp"

#include <cctype>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <algorithm>

namespace {

std::string hexByte(uint8_t value) {
    std::ostringstream stream;
    stream << "0x" << std::hex << std::setw(2) << std::setfill('0')
           << static_cast<unsigned>(value);
    return stream.str();
}

}  // namespace

namespace per {

const char* modeName(Mode mode) {
    return mode == Mode::Aligned ? "ALIGNED" : "UNALIGNED";
}

Mode modeFromString(const std::string& text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (char ch : text) {
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    if (normalized == "aligned" || normalized == "aper" || normalized == "ap") {
        return Mode::Aligned;
    }
    if (normalized == "unaligned" || normalized == "uper" || normalized == "up") {
        return Mode::Unaligned;
    }
    throw PerError("unknown PER mode (expected 'aligned' or 'unaligned'): " + text);
}

unsigned ceilLog2(uint64_t range) {
    if (range == 0) {
        throw PerError("ceilLog2: range must be at least 1");
    }
    unsigned width = 0;
    uint64_t power = 1;
    while (power < range) {
        power <<= 1;
        ++width;
    }
    return width;
}

unsigned minimalOctetCount(uint64_t value) {
    unsigned count = 1;
    while (value >= 256ULL) {
        value >>= 8;
        ++count;
    }
    return count;
}

namespace {

uint64_t constraintRange(int64_t lower, int64_t upper) {
    if (lower > upper) {
        throw PerError("constrained integer: lower bound exceeds upper bound");
    }
    return static_cast<uint64_t>(upper) - static_cast<uint64_t>(lower) + 1ULL;
}

uint64_t constrainedOffset(int64_t value, int64_t lower, int64_t upper) {
    if (value < lower || value > upper) {
        throw PerError("constrained integer: value " + std::to_string(value) +
                       " outside range [" + std::to_string(lower) + ", " +
                       std::to_string(upper) + "]");
    }
    return static_cast<uint64_t>(value) - static_cast<uint64_t>(lower);
}

int64_t restoreConstrainedValue(uint64_t offset, int64_t lower, uint64_t range) {
    if (offset >= range) {
        throw PerError("constrained integer: decoded offset " + std::to_string(offset) +
                       " exceeds range span " + std::to_string(range));
    }
    return static_cast<int64_t>(static_cast<uint64_t>(lower) + offset);
}

std::vector<uint8_t> toBigEndian(uint64_t value, unsigned octet_count) {
    std::vector<uint8_t> bytes(octet_count);
    for (unsigned i = 0; i < octet_count; ++i) {
        bytes[octet_count - 1 - i] = static_cast<uint8_t>((value >> (8 * i)) & 0xFFULL);
    }
    return bytes;
}

uint64_t fromBigEndian(const std::vector<uint8_t>& bytes) {
    uint64_t value = 0;
    for (uint8_t octet : bytes) {
        value = (value << 8) | static_cast<uint64_t>(octet);
    }
    return value;
}

// Encodes the tail determinant once all 16K fragment markers have been emitted.
void writeTailLength(BitWriter& writer, uint64_t length) {
    if (length < 128ULL) {
        writer.writeBits(length, 8);  // 0xxxxxxx
    } else if (length < 16384ULL) {
        writer.writeBits(0x8000ULL | length, 16);  // 10xxxxxx xxxxxxxx
    } else {
        throw PerError("internal error: writeTailLength received fragment-sized length");
    }
}

}  // namespace

void writeConstrainedInteger(BitWriter& writer, Mode mode,
                             int64_t value, int64_t lower, int64_t upper) {
    const uint64_t range = constraintRange(lower, upper);
    const uint64_t offset = constrainedOffset(value, lower, upper);

    if (range == 1ULL) {
        return;  // The single permitted value is implicit.
    }

    if (mode == Mode::Unaligned) {
        writer.writeBits(offset, ceilLog2(range));
        return;
    }

    // ALIGNED variant.
    if (range <= 255ULL) {
        // Minimal bit width, packed without octet alignment.
        writer.writeBits(offset, ceilLog2(range));
    } else if (range == 256ULL) {
        writer.alignToOctet();
        writer.writeBits(offset, 8);
    } else if (range <= 65536ULL) {
        writer.alignToOctet();
        writer.writeBits(offset, 16);
    } else {
        const unsigned octet_count = minimalOctetCount(offset);
        writeLengthDeterminant(writer, octet_count);
        writer.alignToOctet();
        writer.writeOctets(toBigEndian(offset, octet_count));
    }
}

int64_t readConstrainedInteger(BitReader& reader, Mode mode,
                                int64_t lower, int64_t upper) {
    const uint64_t range = constraintRange(lower, upper);

    if (range == 1ULL) {
        return lower;
    }

    uint64_t offset = 0;

    if (mode == Mode::Unaligned) {
        offset = reader.readBits(ceilLog2(range));
        return restoreConstrainedValue(offset, lower, range);
    }

    if (range <= 255ULL) {
        offset = reader.readBits(ceilLog2(range));
        return restoreConstrainedValue(offset, lower, range);
    }

    if (range == 256ULL) {
        reader.alignToOctet();
        offset = reader.readBits(8);
        return restoreConstrainedValue(offset, lower, range);
    }

    if (range <= 65536ULL) {
        reader.alignToOctet();
        offset = reader.readBits(16);
        return restoreConstrainedValue(offset, lower, range);
    }

    // range > 65536: byte length determinant, alignment, minimal BE integer.
    const uint64_t octet_count = readLengthDeterminant(reader);
    reader.alignToOctet();
    if (octet_count == 0 || octet_count > 8ULL) {
        throw PerError("constrained integer: invalid encoded octet count " +
                       std::to_string(octet_count));
    }
    const std::vector<uint8_t> raw = reader.readOctets(static_cast<std::size_t>(octet_count));
    offset = fromBigEndian(raw);
    return restoreConstrainedValue(offset, lower, range);
}

void writeLengthDeterminant(BitWriter& writer, uint64_t length) {
    if (length < 128ULL) {
        writer.writeBits(length, 8);
        return;
    }
    if (length < 16384ULL) {
        writer.writeBits(0x8000ULL | length, 16);
        return;
    }

    // Fragmented form: batch full 16384-octet units into markers m = 1..4.
    while (length >= 16384ULL) {
        const uint64_t units = length / 16384ULL;
        const unsigned m = units >= 4ULL ? 4u : static_cast<unsigned>(units);
        writer.writeBits(static_cast<uint64_t>(0xC0u | m), 8);
        length -= static_cast<uint64_t>(m) * 16384ULL;
    }
    writeTailLength(writer, length);
}

uint64_t readLengthDeterminant(BitReader& reader) {
    const uint8_t first = static_cast<uint8_t>(reader.readBits(8));

    if ((first & 0x80u) == 0) {
        // 0xxxxxxx short form.
        return static_cast<uint64_t>(first & 0x7Fu);
    }

    if ((first & 0xC0u) == 0x80u) {
        // 10xxxxxx xxxxxxxx long form (14-bit count).
        const uint8_t second = static_cast<uint8_t>(reader.readBits(8));
        return (static_cast<uint64_t>(first & 0x3Fu) << 8) |
               static_cast<uint64_t>(second);
    }

    // 11xxxxxx fragmented sequence: one or more 16K markers followed by the
    // terminal ordinary determinant.
    uint64_t total = 0;
    uint8_t marker = first;
    for (;;) {
        const unsigned m = marker & 0x3Fu;
        if (m < 1u || m > 4u) {
            throw PerError("PER length determinant: illegal 16K fragment marker " +
                           hexByte(marker));
        }
        total += static_cast<uint64_t>(m) * 16384ULL;

        const uint8_t next = static_cast<uint8_t>(reader.readBits(8));
        if ((next & 0x80u) == 0) {
            total += static_cast<uint64_t>(next & 0x7Fu);
            return total;
        }
        if ((next & 0xC0u) == 0x80u) {
            const uint8_t second = static_cast<uint8_t>(reader.readBits(8));
            total += (static_cast<uint64_t>(next & 0x3Fu) << 8) |
                     static_cast<uint64_t>(second);
            return total;
        }
        marker = next;  // Another fragment marker.
    }
}

void writeSmallNonNegative(BitWriter& writer, Mode mode, uint64_t value) {
    if (value <= 63ULL) {
        writer.writeBit(false);  // marker 0: small form
        writer.writeBits(value, 6);
        return;
    }
    writer.writeBit(true);  // marker 1: semi-constrained non-negative integer
    const unsigned octet_count = minimalOctetCount(value);
    writeLengthDeterminant(writer, octet_count);
    if (mode == Mode::Aligned) {
        writer.alignToOctet();
    }
    writer.writeOctets(toBigEndian(value, octet_count));
}

uint64_t readSmallNonNegative(BitReader& reader, Mode mode) {
    if (!reader.readBit()) {
        return reader.readBits(6);  // raw 6-bit value, 0..63
    }
    const uint64_t octet_count = readLengthDeterminant(reader);
    if (mode == Mode::Aligned) {
        reader.alignToOctet();
    }
    if (octet_count == 0 || octet_count > 8ULL) {
        throw PerError("normally small non-negative whole number: invalid octet count " +
                       std::to_string(octet_count));
    }
    return fromBigEndian(reader.readOctets(static_cast<std::size_t>(octet_count)));
}

void writeSmallLength(BitWriter& writer, uint64_t length) {
    if (length == 0) {
        throw PerError("normally small length requires a length of at least 1");
    }
    if (length <= 64ULL) {
        writer.writeBit(false);  // marker 0
        writer.writeBits(length - 1ULL, 6);  // biased by the lower bound 1
        return;
    }
    writer.writeBit(true);  // marker 1: general length determinant
    writeLengthDeterminant(writer, length);
}

uint64_t readSmallLength(BitReader& reader) {
    if (!reader.readBit()) {
        return reader.readBits(6) + 1ULL;  // 1..64
    }
    return readLengthDeterminant(reader);
}

void writeOpenType(BitWriter& writer, Mode mode,
                   const std::vector<uint8_t>& payload) {
    writeLengthDeterminant(writer, payload.size());
    if (mode == Mode::Aligned) {
        writer.alignToOctet();
    }
    writer.writeOctets(payload);
}

std::vector<uint8_t> readOpenType(BitReader& reader, Mode mode) {
    const uint64_t length = readLengthDeterminant(reader);
    if (mode == Mode::Aligned) {
        reader.alignToOctet();
    }
    if (length > reader.remainingBits() / 8ULL) {
        throw PerError("open type: declared length " + std::to_string(length) +
                       " octets exceeds remaining stream");
    }
    return reader.readOctets(static_cast<std::size_t>(length));
}

void skipOpenType(BitReader& reader, Mode mode) {
    const uint64_t length = readLengthDeterminant(reader);
    if (mode == Mode::Aligned) {
        reader.alignToOctet();
    }
    if (length > reader.remainingBits() / 8ULL) {
        throw PerError("extension block: declared length " + std::to_string(length) +
                       " octets exceeds remaining stream (truncated)");
    }
    reader.skipBits(static_cast<std::size_t>(length) * 8u);
}

}  // namespace per
