#include "frer/rtag.hpp"

#include <cstring>

namespace frer {

namespace {

void writeBe16(uint8_t* dst, uint16_t value) {
    dst[0] = static_cast<uint8_t>((value >> 8) & 0xFFU);
    dst[1] = static_cast<uint8_t>(value & 0xFFU);
}

uint16_t readBe16(const uint8_t* src) {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                                 static_cast<uint16_t>(src[1]));
}

} // namespace

RTag RTag::make(uint16_t sequenceNumber, uint16_t reservedField) {
    RTag tag;
    tag.etherType = kRtagEtherType;
    tag.reserved = reservedField;
    tag.sequence = sequenceNumber;
    return tag;
}

bool RTag::isValid() const {
    return etherType == kRtagEtherType;
}

bool RTag::isCanonical() const {
    return isValid() && reserved == 0;
}

std::vector<uint8_t> RTag::encode() const {
    std::vector<uint8_t> bytes(kRtagHeaderSize, 0);
    encodeInto(bytes.data(), bytes.size());
    return bytes;
}

std::size_t RTag::encodeInto(uint8_t* buffer, std::size_t capacity) const {
    if (buffer == nullptr || capacity < kRtagHeaderSize) {
        return 0;
    }
    writeBe16(buffer + 0, etherType);
    writeBe16(buffer + 2, reserved);
    writeBe16(buffer + 4, sequence);
    return kRtagHeaderSize;
}

bool RTag::decode(const uint8_t* data, std::size_t length, RTag& out) {
    if (data == nullptr || length < kRtagHeaderSize) {
        return false;
    }
    const uint16_t etherType = readBe16(data + 0);
    if (etherType != kRtagEtherType) {
        return false;
    }
    out.etherType = etherType;
    out.reserved = readBe16(data + 2);
    out.sequence = readBe16(data + 4);
    return true;
}

bool RTag::decode(const std::vector<uint8_t>& bytes, RTag& out) {
    return decode(bytes.data(), bytes.size(), out);
}

int signedSequenceDelta(uint16_t from, uint16_t to) {
    const uint16_t raw = static_cast<uint16_t>(static_cast<unsigned>(to) -
                                               static_cast<unsigned>(from));
    int delta = static_cast<int>(raw);
    if ((raw & 0x8000U) != 0) {
        delta -= static_cast<int>(kSequenceSpace);
    }
    return delta;
}

SequenceGenerator::SequenceGenerator(uint16_t initial) : current_(initial) {}

uint16_t SequenceGenerator::nextSequence() {
    const uint16_t issued = current_;
    current_ = static_cast<uint16_t>(static_cast<unsigned>(current_) + 1U);
    ++issued_;
    return issued;
}

uint16_t SequenceGenerator::current() const {
    return current_;
}

void SequenceGenerator::reset(uint16_t initial) {
    current_ = initial;
    issued_ = 0;
}

uint64_t SequenceGenerator::issuedCount() const {
    return issued_;
}

FrerTransmitter::FrerTransmitter(uint16_t initialSequence)
    : generator_(initialSequence) {}

SequenceGenerator& FrerTransmitter::generator() {
    return generator_;
}

const SequenceGenerator& FrerTransmitter::generator() const {
    return generator_;
}

uint16_t FrerTransmitter::allocateSequence() {
    return generator_.nextSequence();
}

RTag FrerTransmitter::buildTag(uint16_t sequence) const {
    return RTag::make(sequence);
}

std::vector<Replica> FrerTransmitter::fanOut(const std::vector<uint32_t>& pathIds) {
    const uint16_t sequence = allocateSequence();
    const RTag tag = buildTag(sequence);
    std::vector<Replica> replicas;
    replicas.reserve(pathIds.size());
    for (uint32_t pathId : pathIds) {
        Replica replica;
        replica.sequence = sequence;
        replica.pathId = pathId;
        replica.rtag = tag.encode();
        replicas.push_back(std::move(replica));
    }
    return replicas;
}

std::vector<Replica> FrerTransmitter::fanOut(uint32_t pathCount) {
    std::vector<uint32_t> pathIds;
    pathIds.reserve(pathCount);
    for (uint32_t pathId = 0; pathId < pathCount; ++pathId) {
        pathIds.push_back(pathId);
    }
    return fanOut(pathIds);
}

bool parseRTagFromEthernet(const uint8_t* frame, std::size_t frameLength,
                           RTag& out) {
    // DA(6) + SA(6) = 12 bytes; the R-TAG starts at offset 12.
    constexpr std::size_t kMacHeaderSize = 12U;
    return RTag::decode(frame + kMacHeaderSize,
                        frameLength >= kMacHeaderSize
                            ? frameLength - kMacHeaderSize
                            : 0U,
                        out);
}

bool parseRTagFromEthernet(const std::vector<uint8_t>& frame, RTag& out) {
    return parseRTagFromEthernet(frame.data(), frame.size(), out);
}

std::vector<uint8_t> insertRTagAfterMacs(const uint8_t* frame,
                                         std::size_t frameLength,
                                         const RTag& tag) {
    constexpr std::size_t kMacHeaderSize = 12U;
    std::vector<uint8_t> out;
    if (frame == nullptr || frameLength < kMacHeaderSize) {
        return out;
    }
    out.resize(frameLength + kRtagHeaderSize);
    std::memcpy(out.data(), frame, kMacHeaderSize);
    tag.encodeInto(out.data() + kMacHeaderSize, kRtagHeaderSize);
    std::memcpy(out.data() + kMacHeaderSize + kRtagHeaderSize,
                frame + kMacHeaderSize, frameLength - kMacHeaderSize);
    return out;
}

std::vector<uint8_t> insertRTagAfterMacs(const std::vector<uint8_t>& frame,
                                          const RTag& tag) {
    return insertRTagAfterMacs(frame.data(), frame.size(), tag);
}

} // namespace frer
