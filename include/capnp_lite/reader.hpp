#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core.hpp"
#include "error.hpp"
#include "pointer.hpp"
#include "traversal.hpp"
#include "word.hpp"

namespace capnp_lite {

class ListReader;

[[nodiscard]] inline std::uint16_t checkedNextDepth(std::uint16_t depth) {
  if (depth >= 65535u) {
    throw ValidationError(ErrorCode::NestingLimitExceeded,
                          "pointer nesting depth overflow");
  }
  return static_cast<std::uint16_t>(depth + 1u);
}

class StructReader {
 public:
  StructReader() = default;

  StructReader(std::shared_ptr<const MessageCore> core,
               std::shared_ptr<TraversalState> traversal,
               const PointerTarget& target, std::uint16_t depth)
      : core_(std::move(core)),
        traversal_(std::move(traversal)),
        segment_(target.segment),
        word_(target.word),
        dataWords_(target.dataWords),
        pointerWords_(target.pointerWords),
        depth_(depth),
        valid_(target.kind == TargetKind::Struct) {
    if (target.kind != TargetKind::Struct && target.kind != TargetKind::Null) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "struct reader requires a struct pointer target");
    }
  }

  [[nodiscard]] bool isNull() const noexcept { return !valid_; }
  [[nodiscard]] std::uint16_t dataWordCount() const noexcept {
    return dataWords_;
  }
  [[nodiscard]] std::uint16_t pointerWordCount() const noexcept {
    return pointerWords_;
  }
  [[nodiscard]] std::shared_ptr<TraversalState> traversal() const noexcept {
    return traversal_;
  }

  // Raw little-endian data word, or zero when the schema field is newer than
  // the message (the missing-word default behavior).
  [[nodiscard]] std::uint64_t getDataWord(std::uint16_t index) const {
    if (!valid_ || index >= dataWords_) {
      return 0;
    }
    const std::uint64_t absolute =
        static_cast<std::uint64_t>(word_) + static_cast<std::uint64_t>(index);
    return core_->loadWord(segment_, static_cast<std::uint32_t>(absolute));
  }

  // Reads `bitCount` bits at `bitOffset` from the data section. Missing words
  // read as zero, enabling zero-initialized defaults and schema evolution.
  [[nodiscard]] std::uint64_t readBits(std::uint64_t bitOffset,
                                       unsigned bitCount) const {
    if (bitCount > 64u) {
      throw ValidationError(ErrorCode::BadListElement,
                            "data fields wider than 64 bits are not supported");
    }
    if (bitCount == 0u || !valid_) {
      return 0;
    }
    const std::uint64_t wordIndex = bitOffset / 64u;
    if (wordIndex >= static_cast<std::uint64_t>(dataWords_)) {
      return 0;
    }
    const unsigned shift =
        static_cast<unsigned>(bitOffset % 64u);
    const std::uint64_t low =
        getDataWord(static_cast<std::uint16_t>(wordIndex));
    if (shift + bitCount <= 64u) {
      return (low >> shift) & maskBits(bitCount);
    }
    const unsigned lowBits = 64u - shift;
    const unsigned highBits = bitCount - lowBits;
    const std::uint64_t high =
        (wordIndex + 1u < static_cast<std::uint64_t>(dataWords_))
            ? getDataWord(static_cast<std::uint16_t>(wordIndex + 1u))
            : 0u;
    return ((low >> shift) | ((high & maskBits(highBits)) << lowBits)) &
           maskBits(bitCount);
  }

  // Raw stored bits are XOR-encoded with the schema default. Therefore a
  // zero-filled struct reads as all defaults, and a message whose data section
  // is shorter than the schema also yields the default.
  [[nodiscard]] std::uint64_t getUInt(std::uint64_t bitOffset,
                                       unsigned bitCount,
                                       std::uint64_t defaultValue = 0) const {
    return readBits(bitOffset, bitCount) ^ (defaultValue & maskBits(bitCount));
  }

  [[nodiscard]] std::int64_t getInt(std::uint64_t bitOffset,
                                    unsigned bitCount,
                                    std::int64_t defaultValue = 0) const {
    const std::uint64_t stored = readBits(bitOffset, bitCount);
    const std::uint64_t value =
        stored ^ (static_cast<std::uint64_t>(defaultValue) &
                  maskBits(bitCount));
    return signExtend(value, bitCount);
  }

  [[nodiscard]] bool getBool(std::uint64_t bitOffset,
                             bool defaultValue = false) const {
    return (getUInt(bitOffset, 1u, defaultValue ? 1u : 0u) & 1u) != 0u;
  }

  [[nodiscard]] float getFloat32(std::uint64_t bitOffset,
                                 float defaultValue = 0.0f) const {
    std::uint32_t defaultBits = 0;
    std::memcpy(&defaultBits, &defaultValue, sizeof(defaultBits));
    const std::uint32_t bits = static_cast<std::uint32_t>(
        getUInt(bitOffset, 32u, defaultBits));
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  }

  [[nodiscard]] double getFloat64(std::uint64_t bitOffset,
                                  double defaultValue = 0.0) const {
    std::uint64_t defaultBits = 0;
    std::memcpy(&defaultBits, &defaultValue, sizeof(defaultBits));
    const std::uint64_t bits = getUInt(bitOffset, 64u, defaultBits);
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  }

  [[nodiscard]] StructReader getStructField(std::uint16_t pointerIndex) const;
  [[nodiscard]] ListReader getListField(std::uint16_t pointerIndex) const;

 private:
  friend class ListReader;
  friend class MessageReader;

  std::shared_ptr<const MessageCore> core_;
  std::shared_ptr<TraversalState> traversal_;
  std::uint32_t segment_ = 0;
  std::uint32_t word_ = 0;
  std::uint16_t dataWords_ = 0;
  std::uint16_t pointerWords_ = 0;
  std::uint16_t depth_ = 0;
  bool valid_ = false;
};

class ListReader {
 public:
  ListReader() = default;

  ListReader(std::shared_ptr<const MessageCore> core,
             std::shared_ptr<TraversalState> traversal,
             const PointerTarget& target, std::uint16_t depth)
      : core_(std::move(core)),
        traversal_(std::move(traversal)),
        segment_(target.segment),
        word_(target.word),
        elementSize_(target.elementSize),
        elementCount_(target.elementCount),
        elementDataWords_(target.elementDataWords),
        elementPointerWords_(target.elementPointerWords),
        composite_(target.composite),
        wordCount_(target.listWordCount),
        depth_(depth),
        valid_(target.kind == TargetKind::List) {
    if (target.kind != TargetKind::List && target.kind != TargetKind::Null) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "list reader requires a list pointer target");
    }
  }

  [[nodiscard]] bool isNull() const noexcept { return !valid_; }
  [[nodiscard]] std::uint32_t size() const noexcept {
    return valid_ ? elementCount_ : 0u;
  }
  [[nodiscard]] ElementSize elementSize() const noexcept {
    return elementSize_;
  }
  [[nodiscard]] bool isComposite() const noexcept { return composite_; }
  [[nodiscard]] std::uint16_t elementDataWordCount() const noexcept {
    return elementDataWords_;
  }
  [[nodiscard]] std::uint16_t elementPointerWordCount() const noexcept {
    return elementPointerWords_;
  }
  [[nodiscard]] std::shared_ptr<TraversalState> traversal() const noexcept {
    return traversal_;
  }

  // Primitive element value. Supports bit, byte, two-, four-, and eight-byte
  // element sizes. (Composite and sixteen-byte elements have their own APIs.)
  [[nodiscard]] std::uint64_t getUInt(std::uint32_t index) const {
    if (!valid_) {
      return 0;
    }
    if (index >= elementCount_) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "list index is out of range");
    }
    switch (elementSize_) {
      case ElementSize::Bit:
        return readElementBits(index, 1u);
      case ElementSize::Byte:
        return readElementBits(index, 8u);
      case ElementSize::TwoBytes:
        return readElementBits(index, 16u);
      case ElementSize::FourBytes:
        return readElementBits(index, 32u);
      case ElementSize::EightBytes:
        return readElementBits(index, 64u);
      case ElementSize::Void:
      case ElementSize::SixteenBytes:
      case ElementSize::Composite:
        throw ValidationError(ErrorCode::BadListElement,
                              "element size has no scalar getUInt() form");
    }
    throw ValidationError(ErrorCode::BadListElement,
                          "unknown list element size");
  }

  [[nodiscard]] bool getBool(std::uint32_t index) const {
    if (elementSize_ != ElementSize::Bit) {
      throw ValidationError(ErrorCode::BadListElement,
                            "getBool() requires a bit list");
    }
    return (getUInt(index) & 1u) != 0u;
  }

  // Bound-checks a void-list element. Void elements carry no payload.
  void getVoidElement(std::uint32_t index) const {
    if (elementSize_ != ElementSize::Void) {
      throw ValidationError(ErrorCode::BadListElement,
                            "getVoidElement() requires a void list");
    }
    if (index >= elementCount_) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "list index is out of range");
    }
  }

  // For sixteen-byte element lists, `which` selects the low (0) or high (1)
  // 64-bit word. For eight-byte lists, `which` must be 0.
  [[nodiscard]] std::uint64_t getWord(std::uint32_t index,
                                      unsigned which = 0) const {
    if (!valid_) {
      return 0;
    }
    if (index >= elementCount_) {
      throw ValidationError(ErrorCode::IndexOutOfRange,
                            "list index is out of range");
    }
    std::uint64_t relative = 0;
    if (elementSize_ == ElementSize::SixteenBytes) {
      if (which > 1u) {
        throw ValidationError(ErrorCode::IndexOutOfRange,
                              "sixteen-byte element has only words 0 and 1");
      }
      relative = static_cast<std::uint64_t>(index) * 2u +
                 static_cast<std::uint64_t>(which);
    } else if (elementSize_ == ElementSize::EightBytes) {
      if (which != 0u) {
        throw ValidationError(ErrorCode::IndexOutOfRange,
                              "eight-byte element has only word 0");
      }
      relative = static_cast<std::uint64_t>(index);
    } else {
      throw ValidationError(ErrorCode::BadListElement,
                            "getWord() requires an eight- or sixteen-byte list");
    }
    return loadListWord(relative);
  }

  // Composite list element. Elements are inline, so this does not consume a
  // second traversal charge; pointers inside the element are charged normally.
  [[nodiscard]] StructReader getStructElement(std::uint32_t index) const;

 private:
  friend class StructReader;

  [[nodiscard]] std::uint64_t loadListWord(std::uint64_t relativeWord) const {
    if (relativeWord >= wordCount_) {
      throw ValidationError(ErrorCode::PointerOutOfBounds,
                            "list word is outside the list footprint");
    }
    const std::uint64_t absolute =
        static_cast<std::uint64_t>(word_) + relativeWord;
    return core_->loadWord(segment_, static_cast<std::uint32_t>(absolute));
  }

  [[nodiscard]] std::uint64_t readElementBits(std::uint32_t index,
                                              unsigned bitCount) const {
    if (bitCount == 0u || bitCount > 64u) {
      throw ValidationError(ErrorCode::BadListElement,
                            "invalid primitive element bit width");
    }
    const std::uint64_t bitOffset =
        static_cast<std::uint64_t>(index) *
        static_cast<std::uint64_t>(elementBitWidth(elementSize_));
    const std::uint64_t relativeWord = bitOffset / 64u;
    const unsigned shift =
        static_cast<unsigned>(bitOffset % 64u);
    const std::uint64_t low = loadListWord(relativeWord);
    if (shift + bitCount <= 64u) {
      return (low >> shift) & maskBits(bitCount);
    }
    const unsigned lowBits = 64u - shift;
    const unsigned highBits = bitCount - lowBits;
    const std::uint64_t high =
        relativeWord + 1u < wordCount_ ? loadListWord(relativeWord + 1u) : 0u;
    return ((low >> shift) | ((high & maskBits(highBits)) << lowBits)) &
           maskBits(bitCount);
  }

  std::shared_ptr<const MessageCore> core_;
  std::shared_ptr<TraversalState> traversal_;
  std::uint32_t segment_ = 0;
  std::uint32_t word_ = 0;
  ElementSize elementSize_ = ElementSize::Void;
  std::uint32_t elementCount_ = 0;
  std::uint16_t elementDataWords_ = 0;
  std::uint16_t elementPointerWords_ = 0;
  bool composite_ = false;
  std::uint64_t wordCount_ = 0;
  std::uint16_t depth_ = 0;
  bool valid_ = false;
};

inline StructReader StructReader::getStructField(
    std::uint16_t pointerIndex) const {
  if (!valid_ || pointerIndex >= pointerWords_) {
    return StructReader{};
  }
  const std::uint64_t slot =
      static_cast<std::uint64_t>(word_) +
      static_cast<std::uint64_t>(dataWords_) +
      static_cast<std::uint64_t>(pointerIndex);
  const std::uint16_t nextDepth = checkedNextDepth(depth_);
  const PointerTarget target = resolvePointer(
      *core_, *traversal_, segment_, static_cast<std::uint32_t>(slot),
      nextDepth);
  if (target.kind == TargetKind::Null) {
    return StructReader{};
  }
  if (target.kind != TargetKind::Struct) {
    throw ValidationError(ErrorCode::BadPointerKind,
                          "struct field contains a list pointer");
  }
  return StructReader(core_, traversal_, target, nextDepth);
}

inline ListReader StructReader::getListField(
    std::uint16_t pointerIndex) const {
  if (!valid_ || pointerIndex >= pointerWords_) {
    return ListReader{};
  }
  const std::uint64_t slot =
      static_cast<std::uint64_t>(word_) +
      static_cast<std::uint64_t>(dataWords_) +
      static_cast<std::uint64_t>(pointerIndex);
  const std::uint16_t nextDepth = checkedNextDepth(depth_);
  const PointerTarget target = resolvePointer(
      *core_, *traversal_, segment_, static_cast<std::uint32_t>(slot),
      nextDepth);
  if (target.kind == TargetKind::Null) {
    return ListReader{};
  }
  if (target.kind != TargetKind::List) {
    throw ValidationError(ErrorCode::BadPointerKind,
                          "list field contains a struct pointer");
  }
  return ListReader(core_, traversal_, target, nextDepth);
}

inline StructReader ListReader::getStructElement(std::uint32_t index) const {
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
  const std::uint64_t absolute =
      static_cast<std::uint64_t>(word_) + relative;
  if (relative >= wordCount_) {
    throw ValidationError(ErrorCode::PointerOutOfBounds,
                          "composite element is outside the list footprint");
  }
  PointerTarget target = makeStructTarget(
      segment_, static_cast<std::uint32_t>(absolute), elementDataWords_,
      elementPointerWords_);
  return StructReader(core_, traversal_, target, depth_);
}

class MessageReader {
 public:
  MessageReader(const std::uint8_t* data, std::size_t size,
                TraversalLimits limits = TraversalLimits{})
      : core_(std::make_shared<const MessageCore>(data, size)),
        traversal_(std::make_shared<TraversalState>(limits)),
        limits_(limits) {}

  explicit MessageReader(std::vector<std::uint8_t> ownedFrame,
                         TraversalLimits limits = TraversalLimits{})
      : core_(std::make_shared<const MessageCore>(std::move(ownedFrame))),
        traversal_(std::make_shared<TraversalState>(limits)),
        limits_(limits) {}

  [[nodiscard]] std::uint32_t segmentCount() const noexcept {
    return core_->segmentCount();
  }
  [[nodiscard]] std::uint32_t segmentWords(std::uint32_t segment) const {
    return core_->segmentWords(segment);
  }
  [[nodiscard]] std::uint32_t segmentWordCount(std::uint32_t segment) const {
    return core_->segmentWords(segment);
  }
  [[nodiscard]] const std::shared_ptr<const MessageCore>& core() const noexcept {
    return core_;
  }
  [[nodiscard]] std::shared_ptr<TraversalState> traversal() const noexcept {
    return traversal_;
  }
  [[nodiscard]] std::uint64_t remainingTraversalWords() const noexcept {
    return traversal_->remainingWords();
  }
  [[nodiscard]] std::uint64_t usedTraversalWords() const noexcept {
    return traversal_->usedWords();
  }

  // The message root pointer lives at word 0 of segment 0.
  [[nodiscard]] StructReader root() const {
    if (core_->segmentCount() == 0u || core_->segmentWords(0u) == 0u) {
      throw ValidationError(ErrorCode::PointerOutOfBounds,
                            "segment 0 has no room for a root pointer");
    }
    const PointerTarget target =
        resolvePointer(*core_, *traversal_, 0u, 0u, 1u);
    if (target.kind == TargetKind::Null) {
      return StructReader{};
    }
    if (target.kind != TargetKind::Struct) {
      throw ValidationError(ErrorCode::BadPointerKind,
                            "message root is not a struct pointer");
    }
    return StructReader(core_, traversal_, target, 1u);
  }

  // Full recursive walk using a fresh traversal budget. This validates the
  // entire reachable graph without disturbing the incremental reader budget.
  void validate() const;

 private:
  std::shared_ptr<const MessageCore> core_;
  std::shared_ptr<TraversalState> traversal_;
  TraversalLimits limits_;
};

void validateStructTarget(const MessageCore& message, TraversalState& traversal,
                          const PointerTarget& target, std::uint16_t depth);

void validateListTarget(const MessageCore& message, TraversalState& traversal,
                        const PointerTarget& target, std::uint16_t depth);

inline void validateStructTarget(const MessageCore& message,
                                 TraversalState& traversal,
                                 const PointerTarget& target,
                                 std::uint16_t depth) {
  for (std::uint16_t i = 0; i < target.pointerWords; ++i) {
    const std::uint64_t slot =
        static_cast<std::uint64_t>(target.word) +
        static_cast<std::uint64_t>(target.dataWords) +
        static_cast<std::uint64_t>(i);
    const std::uint16_t nextDepth = checkedNextDepth(depth);
    const PointerTarget child = resolvePointer(
        message, traversal, target.segment,
        static_cast<std::uint32_t>(slot), nextDepth);
    if (child.kind == TargetKind::Struct) {
      validateStructTarget(message, traversal, child, nextDepth);
    } else if (child.kind == TargetKind::List) {
      validateListTarget(message, traversal, child, nextDepth);
    }
  }
}

inline void validateListTarget(const MessageCore& message,
                               TraversalState& traversal,
                               const PointerTarget& target,
                               std::uint16_t depth) {
  if (!target.composite || target.elementPointerWords == 0u) {
    return;
  }
  const std::uint64_t elementWords =
      static_cast<std::uint64_t>(target.elementDataWords) +
      static_cast<std::uint64_t>(target.elementPointerWords);
  for (std::uint32_t i = 0; i < target.elementCount; ++i) {
    const std::uint64_t elementWord =
        static_cast<std::uint64_t>(target.word) + 1u +
        static_cast<std::uint64_t>(i) * elementWords;
    for (std::uint16_t j = 0; j < target.elementPointerWords; ++j) {
      const std::uint64_t slot =
          elementWord + static_cast<std::uint64_t>(target.elementDataWords) +
          static_cast<std::uint64_t>(j);
      const std::uint16_t nextDepth = checkedNextDepth(depth);
      const PointerTarget child = resolvePointer(
          message, traversal, target.segment,
          static_cast<std::uint32_t>(slot), nextDepth);
      if (child.kind == TargetKind::Struct) {
        validateStructTarget(message, traversal, child, nextDepth);
      } else if (child.kind == TargetKind::List) {
        validateListTarget(message, traversal, child, nextDepth);
      }
    }
  }
}

inline void MessageReader::validate() const {
  TraversalState fresh(limits_);
  if (core_->segmentCount() == 0u || core_->segmentWords(0u) == 0u) {
    throw ValidationError(ErrorCode::PointerOutOfBounds,
                          "segment 0 has no room for a root pointer");
  }
  const PointerTarget rootTarget =
      resolvePointer(*core_, fresh, 0u, 0u, 1u);
  if (rootTarget.kind == TargetKind::Null) {
    return;
  }
  if (rootTarget.kind != TargetKind::Struct) {
    throw ValidationError(ErrorCode::BadPointerKind,
                          "message root is not a struct pointer");
  }
  validateStructTarget(*core_, fresh, rootTarget, 1u);
}

}  // namespace capnp_lite
