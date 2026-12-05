#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core.hpp"
#include "error.hpp"
#include "frame.hpp"
#include "pointer.hpp"
#include "word.hpp"

namespace capnp_lite {

struct Location {
  std::uint32_t segment = 0;
  std::uint32_t word = 0;
};

[[nodiscard]] inline Location addWords(Location location,
                                       std::uint32_t words) {
  const std::uint64_t result =
      static_cast<std::uint64_t>(location.word) +
      static_cast<std::uint64_t>(words);
  if (result > static_cast<std::uint64_t>(
                   std::numeric_limits<std::uint32_t>::max())) {
    throw ValidationError(ErrorCode::ArithmeticOverflow,
                          "builder location overflow");
  }
  location.word = static_cast<std::uint32_t>(result);
  return location;
}

class MessageBuilder {
 public:
  enum class LinkMode {
    Auto = 0,
    Direct = 1,
    SingleFar = 2,
    DoubleFar = 3,
  };

  explicit MessageBuilder(std::uint32_t defaultSegmentWords = 4096u,
                          std::uint32_t maxSegments = 512u)
      : defaultSegmentWords_(defaultSegmentWords == 0u ? 1u
                                                       : defaultSegmentWords),
        maxSegments_(maxSegments),
        currentSegment_(0u),
        segments_(),
        used_() {}

  [[nodiscard]] std::uint32_t segmentCount() const noexcept {
    return static_cast<std::uint32_t>(segments_.size());
  }

  std::uint32_t addSegment(std::uint32_t capacityWords) {
    if (segments_.size() >= static_cast<std::size_t>(maxSegments_)) {
      throw ValidationError(ErrorCode::BadSegmentCount,
                            "message builder segment limit reached");
    }
    segments_.emplace_back(static_cast<std::size_t>(capacityWords), 0u);
    used_.push_back(0u);
    return static_cast<std::uint32_t>(segments_.size() - 1u);
  }

  [[nodiscard]] std::uint32_t segmentCapacity(std::uint32_t segment) const {
    requireSegment(segment);
    return static_cast<std::uint32_t>(
        segments_[static_cast<std::size_t>(segment)].size());
  }

  [[nodiscard]] std::uint32_t segmentUsed(std::uint32_t segment) const {
    requireSegment(segment);
    return used_[static_cast<std::size_t>(segment)];
  }

  [[nodiscard]] std::uint32_t currentSegment() const noexcept {
    return currentSegment_;
  }

  [[nodiscard]] std::uint32_t defaultSegmentWords() const noexcept {
    return defaultSegmentWords_;
  }

  void setCurrentSegment(std::uint32_t segment) {
    requireSegment(segment);
    currentSegment_ = segment;
  }

  // Bump-allocates exactly `words` zero-initialized words in a chosen segment.
  Location allocate(std::uint32_t segment, std::uint32_t words) {
    requireSegment(segment);
    const std::uint32_t used = used_[static_cast<std::size_t>(segment)];
    const std::uint32_t capacity = segmentCapacity(segment);
    if (words > capacity - used) {
      throw ValidationError(
          ErrorCode::IndexOutOfRange,
          "segment " + std::to_string(segment) + " has only " +
              std::to_string(capacity - used) + " words remaining");
    }
    used_[static_cast<std::size_t>(segment)] = used + words;
    return Location{segment, used};
  }

  // Allocates in the current segment, or opens a new segment when full.
  Location allocateAuto(std::uint32_t words) {
    if (segments_.empty()) {
      addSegment(std::max(defaultSegmentWords_, words));
      currentSegment_ = 0u;
      return allocate(0u, words);
    }
    if (words <= segmentCapacity(currentSegment_) -
                     segmentUsed(currentSegment_)) {
      return allocate(currentSegment_, words);
    }
    const std::uint32_t newSegment =
        addSegment(std::max(defaultSegmentWords_, words));
    currentSegment_ = newSegment;
    return allocate(newSegment, words);
  }

  void putWord(Location location, std::uint64_t value) {
    *wordPointer(location) = value;
  }

  [[nodiscard]] std::uint64_t getWord(Location location) const {
    requireSegment(location.segment);
    if (location.word >= segmentUsed(location.segment)) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "builder word is outside allocated space");
    }
    return segments_[static_cast<std::size_t>(location.segment)]
                    [static_cast<std::size_t>(location.word)];
  }

  [[nodiscard]] std::uint64_t* wordPointer(Location location) {
    requireSegment(location.segment);
    if (location.word >= segmentUsed(location.segment)) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "builder word is outside allocated space");
    }
    return &segments_[static_cast<std::size_t>(location.segment)]
                     [static_cast<std::size_t>(location.word)];
  }

  // Mutable reference to `base.word + relativeWord`, with an exact bounds
  // check. Used by the typed field/list writers.
  [[nodiscard]] std::uint64_t& wordReference(Location base,
                                             std::uint64_t relativeWord) {
    requireSegment(base.segment);
    const std::uint64_t absolute =
        static_cast<std::uint64_t>(base.word) + relativeWord;
    if (absolute >= segmentUsed(base.segment)) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "builder word is outside allocated space");
    }
    return segments_[static_cast<std::size_t>(base.segment)]
                    [static_cast<std::size_t>(absolute)];
  }

  // Low-level pointer writers. The target must be in the same segment for the
  // direct struct/list forms.
  void putStructPointer(Location at, Location target,
                        std::uint16_t dataWords,
                        std::uint16_t pointerWords) {
    if (at.segment != target.segment) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "direct struct pointer requires one segment");
    }
    const std::int64_t offset =
        static_cast<std::int64_t>(target.word) -
        static_cast<std::int64_t>(at.word) - 1;
    if (offset < -536870912 || offset > 536870911) {
      throw ValidationError(ErrorCode::PointerOffsetOutOfRange,
                            "direct struct pointer offset exceeds 30 bits");
    }
    putWord(at, makeStructPointer(static_cast<std::int32_t>(offset),
                                  dataWords, pointerWords));
  }

  void putListPointer(Location at, Location target, ElementSize elementSize,
                      std::uint32_t elementCount) {
    if (at.segment != target.segment) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "direct list pointer requires one segment");
    }
    const std::int64_t offset =
        static_cast<std::int64_t>(target.word) -
        static_cast<std::int64_t>(at.word) - 1;
    if (offset < -536870912 || offset > 536870911) {
      throw ValidationError(ErrorCode::PointerOffsetOutOfRange,
                            "direct list pointer offset exceeds 30 bits");
    }
    putWord(at, makeListPointer(static_cast<std::int32_t>(offset), elementSize,
                                elementCount));
  }

  void putFarPointer(Location at, std::uint32_t targetSegment,
                     std::uint32_t targetWord, bool doubleFar) {
    requireSegment(targetSegment);
    putWord(at, makeFarPointer(targetSegment, targetWord, doubleFar));
  }

  // Writes a two-word double-far landing pad: word 0 is a single far pointer
  // to the object, word 1 is a zero-offset tag describing that object.
  void putDoubleFarStructPad(Location pad, Location target,
                             std::uint16_t dataWords,
                             std::uint16_t pointerWords) {
    requireWords(pad, 2u);
    putWord(pad, makeFarPointer(target.segment, target.word, false));
    putWord(addWords(pad, 1u),
            makeStructPointer(0, dataWords, pointerWords));
  }

  void putDoubleFarListPad(Location pad, Location target,
                           ElementSize elementSize,
                           std::uint32_t elementCount) {
    requireWords(pad, 2u);
    putWord(pad, makeFarPointer(target.segment, target.word, false));
    putWord(addWords(pad, 1u),
            makeListPointer(0, elementSize, elementCount));
  }

  // Links an already-allocated struct body from a pointer slot. Auto uses a
  // direct pointer when possible, otherwise a single far pointer, and falls
  // back to a double far pointer when the target segment cannot host a landing
  // pad.
  void linkStruct(Location at, Location target, std::uint16_t dataWords,
                  std::uint16_t pointerWords,
                  LinkMode mode = LinkMode::Auto,
                  std::uint32_t padSegment =
                      std::numeric_limits<std::uint32_t>::max()) {
    if (mode == LinkMode::Direct ||
        (mode == LinkMode::Auto && at.segment == target.segment)) {
      const std::int64_t offset =
          static_cast<std::int64_t>(target.word) -
          static_cast<std::int64_t>(at.word) - 1;
      if (offset >= -536870912 && offset <= 536870911) {
        putStructPointer(at, target, dataWords, pointerWords);
        return;
      }
      if (mode == LinkMode::Direct) {
        throw ValidationError(ErrorCode::PointerOffsetOutOfRange,
                              "direct struct pointer offset exceeds 30 bits");
      }
    }

    if (mode == LinkMode::SingleFar ||
        (mode == LinkMode::Auto && canAllocate(target.segment, 1u))) {
      const Location pad = allocate(target.segment, 1u);
      const std::int64_t offset =
          static_cast<std::int64_t>(target.word) -
          static_cast<std::int64_t>(pad.word) - 1;
      putWord(pad, makeStructPointer(static_cast<std::int32_t>(offset),
                                     dataWords, pointerWords));
      putFarPointer(at, target.segment, pad.word, false);
      return;
    }

    const Location pad = allocatePadding(padSegment, 2u);
    putDoubleFarStructPad(pad, target, dataWords, pointerWords);
    putFarPointer(at, pad.segment, pad.word, true);
  }

  void linkList(Location at, Location target, ElementSize elementSize,
                std::uint32_t elementCount,
                LinkMode mode = LinkMode::Auto,
                std::uint32_t padSegment =
                    std::numeric_limits<std::uint32_t>::max()) {
    if (mode == LinkMode::Direct ||
        (mode == LinkMode::Auto && at.segment == target.segment)) {
      const std::int64_t offset =
          static_cast<std::int64_t>(target.word) -
          static_cast<std::int64_t>(at.word) - 1;
      if (offset >= -536870912 && offset <= 536870911) {
        putListPointer(at, target, elementSize, elementCount);
        return;
      }
      if (mode == LinkMode::Direct) {
        throw ValidationError(ErrorCode::PointerOffsetOutOfRange,
                              "direct list pointer offset exceeds 30 bits");
      }
    }

    if (mode == LinkMode::SingleFar ||
        (mode == LinkMode::Auto && canAllocate(target.segment, 1u))) {
      const Location pad = allocate(target.segment, 1u);
      const std::int64_t offset =
          static_cast<std::int64_t>(target.word) -
          static_cast<std::int64_t>(pad.word) - 1;
      putWord(pad, makeListPointer(static_cast<std::int32_t>(offset),
                                   elementSize, elementCount));
      putFarPointer(at, target.segment, pad.word, false);
      return;
    }

    const Location pad = allocatePadding(padSegment, 2u);
    putDoubleFarListPad(pad, target, elementSize, elementCount);
    putFarPointer(at, pad.segment, pad.word, true);
  }

  [[nodiscard]] std::vector<std::vector<std::uint64_t>> usedSegments() const {
    std::vector<std::vector<std::uint64_t>> out;
    out.reserve(segments_.size());
    for (std::size_t i = 0; i < segments_.size(); ++i) {
      const std::uint32_t used = used_[i];
      out.emplace_back(segments_[i].begin(),
                       segments_[i].begin() +
                           static_cast<std::ptrdiff_t>(used));
    }
    return out;
  }

  [[nodiscard]] std::vector<std::uint8_t> finish() const {
    return buildFrame(usedSegments());
  }

 private:
  void requireSegment(std::uint32_t segment) const {
    if (segment >= segments_.size()) {
      throw ValidationError(ErrorCode::SegmentOutOfRange,
                            "builder segment " + std::to_string(segment) +
                                " does not exist");
    }
  }

  void requireWords(Location location, std::uint32_t words) const {
    requireSegment(location.segment);
    const std::uint64_t end =
        static_cast<std::uint64_t>(location.word) +
        static_cast<std::uint64_t>(words);
    if (end > segmentUsed(location.segment)) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "location does not have the requested words");
    }
  }

  [[nodiscard]] bool canAllocate(std::uint32_t segment,
                                 std::uint32_t words) const {
    if (segment >= segments_.size()) {
      return false;
    }
    return words <= segmentCapacity(segment) - segmentUsed(segment);
  }

  [[nodiscard]] Location allocatePadding(std::uint32_t preferredSegment,
                                         std::uint32_t words) {
    if (preferredSegment != std::numeric_limits<std::uint32_t>::max()) {
      return allocate(preferredSegment, words);
    }
    if (segments_.empty()) {
      addSegment(std::max(defaultSegmentWords_, words));
      currentSegment_ = 0u;
      return allocate(0u, words);
    }
    if (canAllocate(currentSegment_, words)) {
      return allocate(currentSegment_, words);
    }
    for (std::uint32_t i = 0; i < segmentCount(); ++i) {
      if (canAllocate(i, words)) {
        return allocate(i, words);
      }
    }
    const std::uint32_t segment =
        addSegment(std::max(defaultSegmentWords_, words));
    currentSegment_ = segment;
    return allocate(segment, words);
  }

  std::uint32_t defaultSegmentWords_;
  std::uint32_t maxSegments_;
  std::uint32_t currentSegment_;
  std::vector<std::vector<std::uint64_t>> segments_;
  std::vector<std::uint32_t> used_;
};

class ListBuilder;

class StructBuilder {
 public:
  StructBuilder() = default;

  StructBuilder(MessageBuilder* builder, Location location,
                std::uint16_t dataWords, std::uint16_t pointerWords)
      : builder_(builder),
        location_(location),
        dataWords_(dataWords),
        pointerWords_(pointerWords),
        valid_(builder != nullptr) {}

  [[nodiscard]] bool valid() const noexcept { return valid_; }
  [[nodiscard]] Location location() const noexcept { return location_; }
  [[nodiscard]] std::uint16_t dataWordCount() const noexcept {
    return dataWords_;
  }
  [[nodiscard]] std::uint16_t pointerWordCount() const noexcept {
    return pointerWords_;
  }

  // Stored bits are ALWAYS the desired value XOR the schema default. The low
  // `bitCount` bits of defaultValueBits are the default's bit pattern.
  void setUInt(std::uint64_t bitOffset, unsigned bitCount,
               std::uint64_t defaultValueBits, std::uint64_t value) {
    const std::uint64_t stored =
        (value & maskBits(bitCount)) ^ (defaultValueBits & maskBits(bitCount));
    writeDataBits(bitOffset, bitCount, stored);
  }

  void setInt(std::uint64_t bitOffset, unsigned bitCount,
              std::int64_t defaultValue, std::int64_t value) {
    setUInt(bitOffset, bitCount,
            static_cast<std::uint64_t>(defaultValue) & maskBits(bitCount),
            static_cast<std::uint64_t>(value) & maskBits(bitCount));
  }

  void setBool(std::uint64_t bitOffset, bool defaultValue, bool value) {
    setUInt(bitOffset, 1u, defaultValue ? 1u : 0u, value ? 1u : 0u);
  }

  void setFloat32(std::uint64_t bitOffset, float defaultValue, float value) {
    std::uint32_t defaultBits = 0;
    std::uint32_t valueBits = 0;
    std::memcpy(&defaultBits, &defaultValue, sizeof(defaultBits));
    std::memcpy(&valueBits, &value, sizeof(valueBits));
    setUInt(bitOffset, 32u, defaultBits, valueBits);
  }

  void setFloat64(std::uint64_t bitOffset, double defaultValue, double value) {
    std::uint64_t defaultBits = 0;
    std::uint64_t valueBits = 0;
    std::memcpy(&defaultBits, &defaultValue, sizeof(defaultBits));
    std::memcpy(&valueBits, &value, sizeof(valueBits));
    setUInt(bitOffset, 64u, defaultBits, valueBits);
  }

  [[nodiscard]] std::uint64_t getUInt(std::uint64_t bitOffset,
                                      unsigned bitCount,
                                      std::uint64_t defaultValueBits = 0) const {
    return readDataBits(bitOffset, bitCount) ^
           (defaultValueBits & maskBits(bitCount));
  }

  [[nodiscard]] Location pointerLocation(std::uint16_t pointerIndex) const {
    if (!valid_ || pointerIndex >= pointerWords_) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "pointer field index is out of range");
    }
    return addWords(location_, static_cast<std::uint32_t>(dataWords_) +
                                   static_cast<std::uint32_t>(pointerIndex));
  }

  // Allocates a child struct and links it from this struct's pointer slot.
  StructBuilder initStructField(std::uint16_t pointerIndex,
                                std::uint16_t dataWords,
                                std::uint16_t pointerWords,
                                MessageBuilder::LinkMode mode =
                                    MessageBuilder::LinkMode::Auto,
                                std::uint32_t padSegment =
                                    std::numeric_limits<std::uint32_t>::max()) {
    if (!valid_) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "cannot initialize a field on a null struct");
    }
    const Location slot = pointerLocation(pointerIndex);
    const std::uint32_t totalWords =
        static_cast<std::uint32_t>(dataWords) +
        static_cast<std::uint32_t>(pointerWords);
    const Location target = builder_->allocateAuto(totalWords);
    builder_->linkStruct(slot, target, dataWords, pointerWords, mode,
                         padSegment);
    return StructBuilder(builder_, target, dataWords, pointerWords);
  }

  ListBuilder initListField(std::uint16_t pointerIndex,
                            ElementSize elementSize,
                            std::uint32_t elementCount,
                            std::uint16_t elementDataWords = 0,
                            std::uint16_t elementPointerWords = 0,
                            MessageBuilder::LinkMode mode =
                                MessageBuilder::LinkMode::Auto,
                            std::uint32_t padSegment =
                                std::numeric_limits<std::uint32_t>::max());

 private:
  friend class ListBuilder;

  [[nodiscard]] std::uint64_t readDataWord(std::uint16_t index) const {
    if (!valid_ || index >= dataWords_) {
      return 0;
    }
    return builder_->getWord(
        addWords(location_, static_cast<std::uint32_t>(index)));
  }

  [[nodiscard]] std::uint64_t readDataBits(std::uint64_t bitOffset,
                                            unsigned bitCount) const {
    if (bitCount > 64u) {
      throw ValidationError(ErrorCode::BadListElement,
                            "struct data field wider than 64 bits");
    }
    if (bitCount == 0u || !valid_) {
      return 0;
    }
    const std::uint64_t wordIndex = bitOffset / 64u;
    if (wordIndex >= static_cast<std::uint64_t>(dataWords_)) {
      return 0;
    }
    const unsigned shift = static_cast<unsigned>(bitOffset % 64u);
    const std::uint64_t low =
        readDataWord(static_cast<std::uint16_t>(wordIndex));
    if (shift + bitCount <= 64u) {
      return (low >> shift) & maskBits(bitCount);
    }
    const unsigned lowBits = 64u - shift;
    const unsigned highBits = bitCount - lowBits;
    const std::uint64_t high =
        (wordIndex + 1u < static_cast<std::uint64_t>(dataWords_))
            ? readDataWord(static_cast<std::uint16_t>(wordIndex + 1u))
            : 0u;
    return ((low >> shift) | ((high & maskBits(highBits)) << lowBits)) &
           maskBits(bitCount);
  }

  void writeDataBits(std::uint64_t bitOffset, unsigned bitCount,
                     std::uint64_t value) {
    if (bitCount > 64u) {
      throw ValidationError(ErrorCode::BadListElement,
                            "struct data field wider than 64 bits");
    }
    if (!valid_) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "cannot write a field on a null struct");
    }
    const std::uint64_t wordIndex = bitOffset / 64u;
    if (wordIndex >= static_cast<std::uint64_t>(dataWords_)) {
      throw ValidationError(
          ErrorCode::IndexOutOfRange,
          "data field is outside the allocated data section");
    }
    const unsigned shift = static_cast<unsigned>(bitOffset % 64u);
    if (bitCount == 0u) {
      return;
    }
    if (shift + bitCount <= 64u) {
      std::uint64_t& word =
          builder_->wordReference(location_, wordIndex);
      const std::uint64_t mask = maskBits(bitCount) << shift;
      word = (word & ~mask) |
             ((value & maskBits(bitCount)) << shift);
      return;
    }
    const unsigned lowBits = 64u - shift;
    const unsigned highBits = bitCount - lowBits;
    if (wordIndex + 1u >= static_cast<std::uint64_t>(dataWords_)) {
      throw ValidationError(
          ErrorCode::IndexOutOfRange,
          "data field crosses past the end of the data section");
    }
    std::uint64_t& lowWord =
        builder_->wordReference(location_, wordIndex);
    const std::uint64_t lowMask = maskBits(lowBits) << shift;
    lowWord = (lowWord & ~lowMask) |
              ((value & maskBits(lowBits)) << shift);
    std::uint64_t& highWord =
        builder_->wordReference(location_, wordIndex + 1u);
    const std::uint64_t highMask = maskBits(highBits);
    highWord = (highWord & ~highMask) |
               ((value >> lowBits) & highMask);
  }

  MessageBuilder* builder_ = nullptr;
  Location location_{};
  std::uint16_t dataWords_ = 0;
  std::uint16_t pointerWords_ = 0;
  bool valid_ = false;
};

class ListBuilder {
 public:
  ListBuilder() = default;

  ListBuilder(MessageBuilder* builder, Location location,
              ElementSize elementSize, std::uint32_t elementCount,
              std::uint16_t elementDataWords,
              std::uint16_t elementPointerWords, bool composite)
      : builder_(builder),
        location_(location),
        elementSize_(elementSize),
        elementCount_(elementCount),
        elementDataWords_(elementDataWords),
        elementPointerWords_(elementPointerWords),
        composite_(composite),
        valid_(builder != nullptr) {}

  [[nodiscard]] bool valid() const noexcept { return valid_; }
  [[nodiscard]] std::uint32_t size() const noexcept { return elementCount_; }
  [[nodiscard]] ElementSize elementSize() const noexcept {
    return elementSize_;
  }
  [[nodiscard]] bool isComposite() const noexcept { return composite_; }
  [[nodiscard]] Location location() const noexcept { return location_; }

  void setUInt(std::uint32_t index, std::uint64_t value) {
    if (!valid_) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "cannot write to a null list");
    }
    if (index >= elementCount_) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "list index is out of range");
    }
    const unsigned width = elementBitWidth(elementSize_);
    if (width == 0u || width > 64u) {
      throw ValidationError(
          ErrorCode::BadListElement,
          "setUInt() requires a scalar list element of at most 64 bits");
    }
    writeElementBits(index, width, value & maskBits(width));
  }

  void setBool(std::uint32_t index, bool value) {
    if (elementSize_ != ElementSize::Bit) {
      throw ValidationError(ErrorCode::BadListElement,
                            "setBool() requires a bit list");
    }
    setUInt(index, value ? 1u : 0u);
  }

  // For sixteen-byte elements: `which` is 0 (low) or 1 (high). For eight-byte
  // elements: `which` must be 0.
  void setWord(std::uint32_t index, unsigned which, std::uint64_t value) {
    if (!valid_) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "cannot write to a null list");
    }
    if (index >= elementCount_) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "list index is out of range");
    }
    std::uint64_t relative = 0;
    if (elementSize_ == ElementSize::SixteenBytes) {
      if (which > 1u) {
        throw ValidationError(ErrorCode::IndexOutOfRange,
                              "sixteen-byte element has only two words");
      }
      relative = static_cast<std::uint64_t>(index) * 2u +
                 static_cast<std::uint64_t>(which);
    } else if (elementSize_ == ElementSize::EightBytes) {
      if (which != 0u) {
        throw ValidationError(ErrorCode::IndexOutOfRange,
                              "eight-byte element has only one word");
      }
      relative = static_cast<std::uint64_t>(index);
    } else {
      throw ValidationError(
          ErrorCode::BadListElement,
          "setWord() requires an eight- or sixteen-byte list");
    }
    builder_->putWord(
        addWords(location_, static_cast<std::uint32_t>(relative)), value);
  }

  [[nodiscard]] StructBuilder getStructElement(std::uint32_t index) const {
    if (!valid_ || !composite_) {
      throw ValidationError(ErrorCode::BadListElement,
                            "composite element access requires a composite list");
    }
    if (index >= elementCount_) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "composite list index is out of range");
    }
    const std::uint64_t elementWords =
        static_cast<std::uint64_t>(elementDataWords_) +
        static_cast<std::uint64_t>(elementPointerWords_);
    const std::uint64_t relative =
        1u + static_cast<std::uint64_t>(index) * elementWords;
    return StructBuilder(
        builder_,
        addWords(location_, static_cast<std::uint32_t>(relative)),
        elementDataWords_, elementPointerWords_);
  }

 private:
  void writeElementBits(std::uint32_t index, unsigned bitCount,
                        std::uint64_t value) {
    const std::uint64_t bitOffset =
        static_cast<std::uint64_t>(index) *
        static_cast<std::uint64_t>(elementBitWidth(elementSize_));
    const std::uint64_t relativeWord = bitOffset / 64u;
    const unsigned shift = static_cast<unsigned>(bitOffset % 64u);
    if (shift + bitCount <= 64u) {
      std::uint64_t& word =
          builder_->wordReference(location_, relativeWord);
      const std::uint64_t mask = maskBits(bitCount) << shift;
      word = (word & ~mask) | ((value & maskBits(bitCount)) << shift);
      return;
    }
    const unsigned lowBits = 64u - shift;
    const unsigned highBits = bitCount - lowBits;
    std::uint64_t& lowWord =
        builder_->wordReference(location_, relativeWord);
    const std::uint64_t lowMask = maskBits(lowBits) << shift;
    lowWord = (lowWord & ~lowMask) |
              ((value & maskBits(lowBits)) << shift);
    std::uint64_t& highWord =
        builder_->wordReference(location_, relativeWord + 1u);
    const std::uint64_t highMask = maskBits(highBits);
    highWord = (highWord & ~highMask) |
               ((value >> lowBits) & highMask);
  }

  MessageBuilder* builder_ = nullptr;
  Location location_{};
  ElementSize elementSize_ = ElementSize::Void;
  std::uint32_t elementCount_ = 0;
  std::uint16_t elementDataWords_ = 0;
  std::uint16_t elementPointerWords_ = 0;
  bool composite_ = false;
  bool valid_ = false;
};

inline ListBuilder StructBuilder::initListField(
    std::uint16_t pointerIndex, ElementSize elementSize,
    std::uint32_t elementCount, std::uint16_t elementDataWords,
    std::uint16_t elementPointerWords, MessageBuilder::LinkMode mode,
    std::uint32_t padSegment) {
  if (!valid_) {
    throw ValidationError(ErrorCode::BadPointerKind,
                          "cannot initialize a field on a null struct");
  }
  const Location slot = pointerLocation(pointerIndex);

  std::uint64_t totalWords = 0;
  if (elementSize == ElementSize::Composite) {
    const std::uint64_t elementWords =
        static_cast<std::uint64_t>(elementDataWords) +
        static_cast<std::uint64_t>(elementPointerWords);
    totalWords = checkedAddWords(
        1u, checkedMultiplyWords(static_cast<std::uint64_t>(elementCount),
                                 elementWords));
  } else {
    const std::uint64_t bits =
        checkedMultiplyWords(static_cast<std::uint64_t>(elementCount),
                             static_cast<std::uint64_t>(
                                 elementBitWidth(elementSize)));
    totalWords = (bits + 63u) / 64u;
  }
  if (totalWords > static_cast<std::uint64_t>(
                       std::numeric_limits<std::uint32_t>::max())) {
    throw ValidationError(ErrorCode::InvalidListSize,
                          "list exceeds 32-bit word addressing");
  }
  const Location target =
      builder_->allocateAuto(static_cast<std::uint32_t>(totalWords));
  if (elementSize == ElementSize::Composite) {
    builder_->putWord(target,
                      makeStructPointer(0, elementDataWords,
                                        elementPointerWords));
  }
  builder_->linkList(slot, target, elementSize, elementCount, mode,
                     padSegment);
  return ListBuilder(builder_, target, elementSize, elementCount,
                     elementDataWords, elementPointerWords,
                     elementSize == ElementSize::Composite);
}

// Builder-side root construction: reserve segment 0 word 0 for the root
// pointer, allocate the root body, and link them.
inline StructBuilder initRootStruct(MessageBuilder& builder,
                                    std::uint16_t dataWords,
                                    std::uint16_t pointerWords) {
  if (builder.segmentCount() == 0u) {
    builder.addSegment(builder.defaultSegmentWords());
  }
  if (builder.segmentUsed(0u) != 0u) {
    throw ValidationError(ErrorCode::BadPointerKind,
                          "root pointer must be the first word of segment 0");
  }
  const Location rootPointer = builder.allocate(0u, 1u);
  const std::uint32_t totalWords =
      static_cast<std::uint32_t>(dataWords) +
      static_cast<std::uint32_t>(pointerWords);
  const Location body = builder.allocateAuto(totalWords);
  builder.linkStruct(rootPointer, body, dataWords, pointerWords);
  return StructBuilder(&builder, body, dataWords, pointerWords);
}

}  // namespace capnp_lite
