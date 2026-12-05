#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "error.hpp"
#include "frame.hpp"
#include "pointer.hpp"
#include "traversal.hpp"
#include "word.hpp"

namespace capnp_lite {

struct SegmentView {
  std::uint64_t byteOffset = 0;
  std::uint32_t wordCount = 0;
};

// Owns (or borrows) a framed message and exposes its segments. All word reads
// use little-endian decoding and tolerate unaligned buffers.
class MessageCore {
 public:
  MessageCore(const std::uint8_t* external, std::size_t size)
      : external_(external), owned_(), segments_() {
    ParsedFrame parsed = parseFrame(external, size);
    adopt(parsed);
  }

  explicit MessageCore(std::vector<std::uint8_t> owned)
      : external_(nullptr), owned_(std::move(owned)), segments_() {
    ParsedFrame parsed = parseFrame(owned_.data(), owned_.size());
    adopt(parsed);
  }

  MessageCore(const MessageCore&) = default;
  MessageCore(MessageCore&&) = default;
  MessageCore& operator=(const MessageCore&) = default;
  MessageCore& operator=(MessageCore&&) = default;
  ~MessageCore() = default;

  [[nodiscard]] std::uint32_t segmentCount() const noexcept {
    return static_cast<std::uint32_t>(segments_.size());
  }

  [[nodiscard]] std::uint32_t segmentWords(std::uint32_t segment) const {
    if (segment >= segments_.size()) {
      throw ValidationError(ErrorCode::SegmentOutOfRange,
                            "segment id " + std::to_string(segment) +
                                " is outside the message");
    }
    return segments_[static_cast<std::size_t>(segment)].wordCount;
  }

  [[nodiscard]] bool hasSegment(std::uint32_t segment) const noexcept {
    return segment < segments_.size();
  }

  // Bounds-checked word load. Used by public readers and tests.
  [[nodiscard]] std::uint64_t loadWord(std::uint32_t segment,
                                       std::uint32_t wordIndex) const {
    if (segment >= segments_.size()) {
      throw ValidationError(ErrorCode::SegmentOutOfRange,
                            "segment id " + std::to_string(segment) +
                                " is outside the message");
    }
    const SegmentView& view = segments_[static_cast<std::size_t>(segment)];
    if (wordIndex >= view.wordCount) {
      throw ValidationError(ErrorCode::PointerOutOfBounds,
                            "word " + std::to_string(wordIndex) +
                                " is outside segment " +
                                std::to_string(segment));
    }
    const std::uint8_t* address =
        base() + static_cast<std::size_t>(view.byteOffset) +
        static_cast<std::size_t>(wordIndex) * 8u;
    return loadLE64(address);
  }

  // Requires the caller to have validated (segment, wordIndex) already.
  [[nodiscard]] std::uint64_t loadWordUnchecked(std::uint32_t segment,
                                                std::uint32_t wordIndex) const {
    const SegmentView& view = segments_[static_cast<std::size_t>(segment)];
    const std::uint8_t* address =
        base() + static_cast<std::size_t>(view.byteOffset) +
        static_cast<std::size_t>(wordIndex) * 8u;
    return loadLE64(address);
  }

 private:
  void adopt(const ParsedFrame& parsed) {
    segments_.reserve(parsed.segments.size());
    for (const SegmentDescriptor& descriptor : parsed.segments) {
      segments_.push_back(
          SegmentView{descriptor.byteOffset, descriptor.wordCount});
    }
  }

  [[nodiscard]] const std::uint8_t* base() const noexcept {
    return external_ != nullptr ? external_ : owned_.data();
  }

  const std::uint8_t* external_;
  std::vector<std::uint8_t> owned_;
  std::vector<SegmentView> segments_;
};

enum class TargetKind : std::uint8_t {
  Null = 0,
  Struct = 1,
  List = 2,
};

struct PointerTarget {
  TargetKind kind = TargetKind::Null;
  std::uint32_t segment = 0;
  std::uint32_t word = 0;

  // Struct targets.
  std::uint16_t dataWords = 0;
  std::uint16_t pointerWords = 0;

  // List targets.
  ElementSize elementSize = ElementSize::Void;
  std::uint32_t elementCount = 0;
  std::uint16_t elementDataWords = 0;
  std::uint16_t elementPointerWords = 0;
  bool composite = false;
  std::uint64_t listWordCount = 0;
};

[[nodiscard]] inline std::uint64_t checkedAddWords(std::uint64_t a,
                                                   std::uint64_t b) {
  if (a > std::numeric_limits<std::uint64_t>::max() - b) {
    throw ValidationError(ErrorCode::ArithmeticOverflow,
                          "word-count addition overflow");
  }
  return a + b;
}

[[nodiscard]] inline std::uint64_t checkedMultiplyWords(std::uint64_t a,
                                                        std::uint64_t b) {
  if (a != 0u && b > std::numeric_limits<std::uint64_t>::max() / a) {
    throw ValidationError(ErrorCode::ArithmeticOverflow,
                          "word-count multiplication overflow");
  }
  return a * b;
}

struct ListShape {
  std::uint64_t wordCount;
  std::uint16_t elementDataWords;
  std::uint16_t elementPointerWords;
  bool composite;
};

// Computes and validates the footprint of a list whose first word is
// `startWord`. For composite lists `startWord` points at the tag word.
[[nodiscard]] inline ListShape inspectList(const MessageCore& message,
                                          std::uint32_t segment,
                                          std::uint32_t startWord,
                                          ElementSize elementSize,
                                          std::uint32_t elementCount) {
  const std::uint32_t segmentWords = message.segmentWords(segment);

  ListShape shape{};
  shape.composite = elementSize == ElementSize::Composite;
  shape.elementDataWords = 0;
  shape.elementPointerWords = 0;

  if (shape.composite) {
    const std::uint64_t tagWord = static_cast<std::uint64_t>(startWord);
    if (tagWord >= segmentWords) {
      throw ValidationError(ErrorCode::PointerOutOfBounds,
                            "composite list tag word is outside the segment");
    }
    const std::uint64_t tag = message.loadWordUnchecked(segment, startWord);
    if ((tag & 0x3u) != 0u) {
      throw ValidationError(ErrorCode::BadCompositeTag,
                            "composite list tag is not a struct pointer");
    }
    if (((tag >> 2) & 0x3FFFFFFFu) != 0u) {
      throw ValidationError(ErrorCode::BadCompositeTag,
                            "composite list tag offset must be zero");
    }
    shape.elementDataWords =
        static_cast<std::uint16_t>((tag >> 32) & 0xFFFFu);
    shape.elementPointerWords =
        static_cast<std::uint16_t>((tag >> 48) & 0xFFFFu);
    const std::uint64_t elementWords =
        checkedAddWords(static_cast<std::uint64_t>(shape.elementDataWords),
                        static_cast<std::uint64_t>(shape.elementPointerWords));
    shape.wordCount = checkedAddWords(
        1u, checkedMultiplyWords(static_cast<std::uint64_t>(elementCount),
                                 elementWords));
  } else {
    const unsigned bitWidth = elementBitWidth(elementSize);
    const std::uint64_t bits =
        checkedMultiplyWords(static_cast<std::uint64_t>(elementCount),
                             static_cast<std::uint64_t>(bitWidth));
    shape.wordCount = (bits + 63u) / 64u;
  }

  const std::uint64_t end =
      checkedAddWords(static_cast<std::uint64_t>(startWord), shape.wordCount);
  if (end > segmentWords) {
    throw ValidationError(
        ErrorCode::PointerOutOfBounds,
        "list of " + std::to_string(elementCount) + " " +
            elementSizeName(elementSize) +
            " elements extends past segment " + std::to_string(segment));
  }
  return shape;
}

[[nodiscard]] inline PointerTarget makeStructTarget(
    std::uint32_t segment, std::uint32_t word, std::uint16_t dataWords,
    std::uint16_t pointerWords) {
  PointerTarget target{};
  target.kind = TargetKind::Struct;
  target.segment = segment;
  target.word = word;
  target.dataWords = dataWords;
  target.pointerWords = pointerWords;
  return target;
}

[[nodiscard]] inline PointerTarget makeListTarget(
    std::uint32_t segment, std::uint32_t word, ElementSize elementSize,
    std::uint32_t elementCount, const ListShape& shape) {
  PointerTarget target{};
  target.kind = TargetKind::List;
  target.segment = segment;
  target.word = word;
  target.elementSize = elementSize;
  target.elementCount = elementCount;
  target.elementDataWords = shape.elementDataWords;
  target.elementPointerWords = shape.elementPointerWords;
  target.composite = shape.composite;
  target.listWordCount = shape.wordCount;
  return target;
}

// Resolves a word that holds a struct, list, far, or null pointer into a
// concrete target. Every non-null target immediately consumes its footprint
// from the shared traversal budget.
[[nodiscard]] inline PointerTarget resolvePointer(
    const MessageCore& message, TraversalState& traversal,
    std::uint32_t segment, std::uint32_t pointerWord, std::uint16_t depth) {
  const std::uint64_t raw = message.loadWord(segment, pointerWord);
  if (isNullPointer(raw)) {
    return PointerTarget{};
  }

  const PointerKind kind = pointerKind(raw);

  if (kind == PointerKind::Far) {
    const FarPointerFields far = decodeFarPointer(raw);
    if (!message.hasSegment(far.segmentId)) {
      throw ValidationError(ErrorCode::SegmentOutOfRange,
                            "far pointer names segment " +
                                std::to_string(far.segmentId));
    }
    const std::uint32_t padSegmentWords = message.segmentWords(far.segmentId);
    const std::uint64_t padWordsRequired = far.doubleFar ? 2u : 1u;
    if (checkedAddWords(static_cast<std::uint64_t>(far.wordOffset),
                        padWordsRequired) > padSegmentWords) {
      throw ValidationError(ErrorCode::BadLandingPad,
                            "far pointer landing pad is outside segment " +
                                std::to_string(far.segmentId));
    }

    if (!far.doubleFar) {
      const std::uint64_t landingPad =
          message.loadWordUnchecked(far.segmentId, far.wordOffset);
      if (isNullPointer(landingPad)) {
        return PointerTarget{};
      }
      const PointerKind padKind = pointerKind(landingPad);
      if (padKind == PointerKind::Far) {
        throw ValidationError(
            ErrorCode::BadLandingPad,
            "single far landing pad must not contain another far pointer");
      }
      if (padKind == PointerKind::Other) {
        throw ValidationError(ErrorCode::UnsupportedPointer,
                              "landing pad holds an unsupported pointer kind");
      }
      const std::uint32_t targetSegment = far.segmentId;
      const std::uint32_t targetBaseWord = far.wordOffset;
      const std::uint32_t targetSegmentWords = padSegmentWords;
      if (padKind == PointerKind::Struct) {
        const StructPointerFields fields = decodeStructPointer(landingPad);
        const std::int64_t target =
            static_cast<std::int64_t>(targetBaseWord) + 1 +
            static_cast<std::int64_t>(fields.offset);
        if (target < 0 ||
            static_cast<std::uint64_t>(target) > targetSegmentWords) {
          throw ValidationError(ErrorCode::PointerOutOfBounds,
                                "far landing pad struct target is outside segment");
        }
        const std::uint32_t targetWord = static_cast<std::uint32_t>(target);
        const std::uint64_t objectWords = checkedAddWords(
            static_cast<std::uint64_t>(fields.dataWords),
            static_cast<std::uint64_t>(fields.pointerWords));
        if (checkedAddWords(static_cast<std::uint64_t>(targetWord),
                            objectWords) > targetSegmentWords) {
          throw ValidationError(
              ErrorCode::PointerOutOfBounds,
              "far landing pad struct body extends past its segment");
        }
        traversal.consume(objectWords, depth);
        return makeStructTarget(targetSegment, targetWord, fields.dataWords,
                                fields.pointerWords);
      }

      const ListPointerFields fields = decodeListPointer(landingPad);
      const std::int64_t target =
          static_cast<std::int64_t>(targetBaseWord) + 1 +
          static_cast<std::int64_t>(fields.offset);
      if (target < 0 ||
          static_cast<std::uint64_t>(target) > targetSegmentWords) {
        throw ValidationError(ErrorCode::PointerOutOfBounds,
                              "far landing pad list target is outside segment");
      }
      const std::uint32_t targetWord = static_cast<std::uint32_t>(target);
      const ListShape shape =
          inspectList(message, targetSegment, targetWord,
                      fields.elementSize, fields.elementCount);
      traversal.consume(shape.wordCount, depth);
      return makeListTarget(targetSegment, targetWord, fields.elementSize,
                            fields.elementCount, shape);
    }

    // Double-far: word 0 is a single far pointer to the object body, word 1 is
    // a tag pointer (struct/list) whose offset field must be zero.
    const std::uint64_t objectFarWord =
        message.loadWordUnchecked(far.segmentId, far.wordOffset);
    if (pointerKind(objectFarWord) != PointerKind::Far ||
        decodeFarPointer(objectFarWord).doubleFar) {
      throw ValidationError(
          ErrorCode::BadLandingPad,
          "double far landing pad word 0 must be a single far pointer");
    }
    const FarPointerFields objectFar = decodeFarPointer(objectFarWord);
    if (!message.hasSegment(objectFar.segmentId)) {
      throw ValidationError(ErrorCode::SegmentOutOfRange,
                            "double far object segment is out of range");
    }
    const std::uint64_t tagWord =
        message.loadWordUnchecked(far.segmentId, far.wordOffset + 1u);
    const PointerKind tagKind = pointerKind(tagWord);
    if (tagKind != PointerKind::Struct && tagKind != PointerKind::List) {
      throw ValidationError(ErrorCode::BadLandingPad,
                            "double far tag must be a struct or list pointer");
    }
    if (((tagWord >> 2) & 0x3FFFFFFFu) != 0u) {
      throw ValidationError(ErrorCode::BadLandingPad,
                            "double far tag offset must be zero");
    }

    const std::uint32_t objectSegment = objectFar.segmentId;
    const std::uint32_t objectSegmentWords = message.segmentWords(objectSegment);
    if (static_cast<std::uint64_t>(objectFar.wordOffset) >
        objectSegmentWords) {
      throw ValidationError(ErrorCode::PointerOutOfBounds,
                            "double far object offset is outside its segment");
    }
    const std::uint32_t objectWord = objectFar.wordOffset;

    if (tagKind == PointerKind::Struct) {
      const std::uint16_t dataWords =
          static_cast<std::uint16_t>((tagWord >> 32) & 0xFFFFu);
      const std::uint16_t pointerWords =
          static_cast<std::uint16_t>((tagWord >> 48) & 0xFFFFu);
      const std::uint64_t objectWords = checkedAddWords(
          static_cast<std::uint64_t>(dataWords),
          static_cast<std::uint64_t>(pointerWords));
      if (checkedAddWords(static_cast<std::uint64_t>(objectWord),
                          objectWords) > objectSegmentWords) {
        throw ValidationError(
            ErrorCode::PointerOutOfBounds,
            "double far struct body extends past its segment");
      }
      traversal.consume(objectWords, depth);
      return makeStructTarget(objectSegment, objectWord, dataWords, pointerWords);
    }

    const ElementSize elementSize =
        static_cast<ElementSize>(static_cast<std::uint8_t>((tagWord >> 32) & 0x7u));
    const std::uint32_t elementCount =
        static_cast<std::uint32_t>((tagWord >> 35) & 0x1FFFFFFFu);
    const ListShape shape =
        inspectList(message, objectSegment, objectWord,
                    elementSize, elementCount);
    traversal.consume(shape.wordCount, depth);
    return makeListTarget(objectSegment, objectWord, elementSize,
                          elementCount, shape);
  }

  if (kind == PointerKind::Struct) {
    const StructPointerFields fields = decodeStructPointer(raw);
    const std::int64_t target = static_cast<std::int64_t>(pointerWord) + 1 +
                                static_cast<std::int64_t>(fields.offset);
    const std::uint32_t segmentWords = message.segmentWords(segment);
    if (target < 0 ||
        static_cast<std::uint64_t>(target) > segmentWords) {
      throw ValidationError(ErrorCode::PointerOutOfBounds,
                            "struct pointer target is outside its segment");
    }
    const std::uint32_t targetWord = static_cast<std::uint32_t>(target);
    const std::uint64_t objectWords = checkedAddWords(
        static_cast<std::uint64_t>(fields.dataWords),
        static_cast<std::uint64_t>(fields.pointerWords));
    if (checkedAddWords(static_cast<std::uint64_t>(targetWord), objectWords) >
        segmentWords) {
      throw ValidationError(ErrorCode::PointerOutOfBounds,
                            "struct body extends past the end of its segment");
    }
    traversal.consume(objectWords, depth);
    return makeStructTarget(segment, targetWord, fields.dataWords,
                            fields.pointerWords);
  }

  if (kind == PointerKind::List) {
    const ListPointerFields fields = decodeListPointer(raw);
    const std::int64_t target = static_cast<std::int64_t>(pointerWord) + 1 +
                                static_cast<std::int64_t>(fields.offset);
    const std::uint32_t segmentWords = message.segmentWords(segment);
    if (target < 0 ||
        static_cast<std::uint64_t>(target) > segmentWords) {
      throw ValidationError(ErrorCode::PointerOutOfBounds,
                            "list pointer target is outside its segment");
    }
    const std::uint32_t targetWord = static_cast<std::uint32_t>(target);
    const ListShape shape =
        inspectList(message, segment, targetWord, fields.elementSize,
                    fields.elementCount);
    traversal.consume(shape.wordCount, depth);
    return makeListTarget(segment, targetWord, fields.elementSize,
                          fields.elementCount, shape);
  }

  throw ValidationError(ErrorCode::UnsupportedPointer,
                        "pointer kind 3 (capability/other) is not supported");
}

}  // namespace capnp_lite
