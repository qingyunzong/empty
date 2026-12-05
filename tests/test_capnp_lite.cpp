#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "capnp_lite/capnp_lite.hpp"

namespace {

int g_failures = 0;

#define CHECK_TRUE(expr)                                                     \
  do {                                                                       \
    if (!(expr)) {                                                           \
      std::cerr << "  FAIL " << __FILE__ << ":" << __LINE__ << ": " #expr    \
                << "\n";                                                     \
      ++g_failures;                                                          \
    }                                                                        \
  } while (false)

#define CHECK_EQ(actual, expected)                                           \
  do {                                                                       \
    const auto& checkActual = (actual);                                      \
    const auto& checkExpected = (expected);                                  \
    if (!(checkActual == checkExpected)) {                                   \
      std::cerr << "  FAIL " << __FILE__ << ":" << __LINE__ << ": " #actual  \
                << " == " #expected << " (" << checkActual << " vs "         \
                << checkExpected << ")\n";                                   \
      ++g_failures;                                                          \
    }                                                                        \
  } while (false)

template <typename Function>
void expectError(capnp_lite::ErrorCode expected, Function&& function,
                 const char* label) {
  try {
    function();
  } catch (const capnp_lite::ValidationError& error) {
    if (error.code() != expected) {
      std::cerr << "  FAIL " << label << ": expected "
                << capnp_lite::errorCodeName(expected) << " but got "
                << capnp_lite::errorCodeName(error.code()) << " ("
                << error.what() << ")\n";
      ++g_failures;
    }
    return;
  } catch (const std::exception& error) {
    std::cerr << "  FAIL " << label << ": unexpected exception "
              << error.what() << "\n";
    ++g_failures;
    return;
  }
  std::cerr << "  FAIL " << label << ": expected "
            << capnp_lite::errorCodeName(expected) << " but nothing threw\n";
  ++g_failures;
}

std::uint32_t reserve(capnp_lite::MessageBuilder& builder,
                      std::uint32_t words) {
  const std::uint32_t segment = builder.addSegment(words);
  builder.allocate(segment, words);
  return segment;
}

void testFrameHeader() {
  const std::vector<std::vector<std::uint64_t>> segments{
      {0x1111111111111111ull, 0x2222222222222222ull},
      {0x3333333333333333ull}};
  const std::vector<std::uint8_t> frame = capnp_lite::buildFrame(segments);

  // Two segments: 4-byte count + 8-byte size table = 12, padded to 16.
  CHECK_EQ(frame.size(), static_cast<std::size_t>(40u));
  CHECK_EQ(capnp_lite::loadLE32(frame.data()), 1u);
  CHECK_EQ(capnp_lite::loadLE32(frame.data() + 4u), 2u);
  CHECK_EQ(capnp_lite::loadLE32(frame.data() + 8u), 1u);
  for (std::size_t i = 12u; i < 16u; ++i) {
    CHECK_EQ(frame[i], static_cast<std::uint8_t>(0u));
  }

  const capnp_lite::ParsedFrame parsed =
      capnp_lite::parseFrame(frame.data(), frame.size());
  CHECK_EQ(parsed.segments.size(), static_cast<std::size_t>(2u));
  CHECK_EQ(parsed.headerBytes, static_cast<std::uint64_t>(16u));
  CHECK_EQ(parsed.segments[0].byteOffset, static_cast<std::uint64_t>(16u));
  CHECK_EQ(parsed.segments[0].wordCount, 2u);
  CHECK_EQ(parsed.segments[1].byteOffset, static_cast<std::uint64_t>(32u));
  CHECK_EQ(parsed.segments[1].wordCount, 1u);

  // Three segments: 4 + 12 = 16 bytes, already aligned.
  const std::vector<std::vector<std::uint64_t>> three{{1ull}, {2ull}, {3ull}};
  const std::vector<std::uint8_t> frame3 = capnp_lite::buildFrame(three);
  CHECK_EQ(frame3.size(), static_cast<std::size_t>(40u));
  CHECK_EQ(capnp_lite::loadLE32(frame3.data()), 2u);
  const capnp_lite::ParsedFrame parsed3 =
      capnp_lite::parseFrame(frame3.data(), frame3.size());
  CHECK_EQ(parsed3.headerBytes, static_cast<std::uint64_t>(16u));
  CHECK_EQ(parsed3.segments.size(), static_cast<std::size_t>(3u));

  expectError(
      capnp_lite::ErrorCode::FrameTooSmall,
      [&]() { capnp_lite::parseFrame(frame.data(), 3u); }, "short frame");

  expectError(
      capnp_lite::ErrorCode::BadSegmentCount,
      [&]() { capnp_lite::parseFrame(frame.data(), 6u); }, "short size table");

  std::vector<std::uint8_t> truncated(frame.begin(), frame.end() - 8u);
  expectError(
      capnp_lite::ErrorCode::FrameTooSmall,
      [&]() { capnp_lite::parseFrame(truncated.data(), truncated.size()); },
      "truncated segment data");
}

void testPointerEncoding() {
  CHECK_EQ(capnp_lite::makeStructPointer(0, 3u, 2u), 0x0002000300000000ull);
  const capnp_lite::StructPointerFields fields =
      capnp_lite::decodeStructPointer(capnp_lite::makeStructPointer(-7, 5u, 1u));
  CHECK_EQ(fields.offset, -7);
  CHECK_EQ(fields.dataWords, 5u);
  CHECK_EQ(fields.pointerWords, 1u);

  const std::uint64_t minOffset =
      capnp_lite::makeStructPointer(-536870912, 0u, 0u);
  CHECK_EQ(capnp_lite::decodeStructPointer(minOffset).offset, -536870912);
  const std::uint64_t maxOffset =
      capnp_lite::makeStructPointer(536870911, 0u, 0u);
  CHECK_EQ(capnp_lite::decodeStructPointer(maxOffset).offset, 536870911);
  expectError(
      capnp_lite::ErrorCode::PointerOffsetOutOfRange,
      []() {
        (void)capnp_lite::makeStructPointer(536870912, 0u, 0u);
      },
      "struct offset overflow");

  for (std::uint8_t code = 0u; code < 8u; ++code) {
    const capnp_lite::ElementSize size =
        static_cast<capnp_lite::ElementSize>(code);
    const std::uint64_t raw =
        capnp_lite::makeListPointer(-3, size, 12345u);
    const capnp_lite::ListPointerFields list = capnp_lite::decodeListPointer(raw);
    CHECK_EQ(list.offset, -3);
    CHECK_EQ(static_cast<std::uint8_t>(list.elementSize), code);
    CHECK_EQ(list.elementCount, 12345u);
  }
  expectError(
      capnp_lite::ErrorCode::InvalidListSize,
      []() {
        (void)capnp_lite::makeListPointer(0, capnp_lite::ElementSize::Byte,
                                          0x20000000u);
      },
      "list count overflow");

  const std::uint64_t single =
      capnp_lite::makeFarPointer(7u, 123u, false);
  const capnp_lite::FarPointerFields singleFields =
      capnp_lite::decodeFarPointer(single);
  CHECK_EQ(singleFields.segmentId, 7u);
  CHECK_EQ(singleFields.wordOffset, 123u);
  CHECK_TRUE(!singleFields.doubleFar);

  const std::uint64_t dbl = capnp_lite::makeFarPointer(3u, 4u, true);
  const capnp_lite::FarPointerFields doubleFields =
      capnp_lite::decodeFarPointer(dbl);
  CHECK_EQ(doubleFields.segmentId, 3u);
  CHECK_EQ(doubleFields.wordOffset, 4u);
  CHECK_TRUE(doubleFields.doubleFar);
  CHECK_EQ(dbl & 0x4u, 0x4u);

  CHECK_TRUE(capnp_lite::isNullPointer(0u));
  CHECK_TRUE(capnp_lite::pointerKind(0u) == capnp_lite::PointerKind::Struct);
}

void testBuilderRoundTrip() {
  capnp_lite::MessageBuilder builder(64u);
  capnp_lite::StructBuilder root =
      capnp_lite::initRootStruct(builder, 3u, 2u);

  root.setUInt(0u, 32u, 42u, 0xDEADBEEFull);
  root.setUInt(32u, 16u, 7u, 1234u);
  root.setInt(48u, 8u, -1, -5);
  root.setBool(56u, true, false);
  root.setFloat32(64u, 1.5f, 2.5f);
  root.setFloat64(128u, -3.25, 9.5);

  capnp_lite::StructBuilder child = root.initStructField(0u, 1u, 1u);
  child.setUInt(0u, 8u, 9u, 200u);

  capnp_lite::ListBuilder text =
      child.initListField(0u, capnp_lite::ElementSize::Byte, 5u);
  const char* hello = "hello";
  for (std::uint32_t i = 0u; i < 5u; ++i) {
    text.setUInt(i, static_cast<std::uint64_t>(
                        static_cast<std::uint8_t>(hello[i])));
  }

  capnp_lite::ListBuilder numbers =
      root.initListField(1u, capnp_lite::ElementSize::FourBytes, 4u);
  numbers.setUInt(0u, 10u);
  numbers.setUInt(1u, 20u);
  numbers.setUInt(2u, 30u);
  numbers.setUInt(3u, 40u);

  const std::vector<std::uint8_t> frame = builder.finish();
  CHECK_EQ(builder.segmentCount(), 1u);

  capnp_lite::MessageReader reader(frame.data(), frame.size());
  capnp_lite::StructReader rootReader = reader.root();
  CHECK_TRUE(!rootReader.isNull());
  CHECK_EQ(rootReader.dataWordCount(), 3u);
  CHECK_EQ(rootReader.pointerWordCount(), 2u);
  CHECK_EQ(rootReader.getUInt(0u, 32u, 42u), 0xDEADBEEFull);
  CHECK_EQ(rootReader.getUInt(32u, 16u, 7u), 1234u);
  CHECK_EQ(rootReader.getInt(48u, 8u, -1), -5);
  CHECK_TRUE(rootReader.getBool(56u, true) == false);
  CHECK_TRUE(rootReader.getFloat32(64u, 1.5f) == 2.5f);
  CHECK_TRUE(rootReader.getFloat64(128u, -3.25) == 9.5);

  capnp_lite::StructReader childReader = rootReader.getStructField(0u);
  CHECK_TRUE(!childReader.isNull());
  CHECK_EQ(childReader.getUInt(0u, 8u, 9u), 200u);

  capnp_lite::ListReader textReader = childReader.getListField(0u);
  CHECK_EQ(textReader.size(), 5u);
  CHECK_TRUE(textReader.elementSize() == capnp_lite::ElementSize::Byte);
  for (std::uint32_t i = 0u; i < 5u; ++i) {
    CHECK_EQ(textReader.getUInt(i),
             static_cast<std::uint64_t>(static_cast<std::uint8_t>(hello[i])));
  }

  capnp_lite::ListReader numberReader = rootReader.getListField(1u);
  CHECK_EQ(numberReader.size(), 4u);
  CHECK_EQ(numberReader.getUInt(0u), 10u);
  CHECK_EQ(numberReader.getUInt(1u), 20u);
  CHECK_EQ(numberReader.getUInt(2u), 30u);
  CHECK_EQ(numberReader.getUInt(3u), 40u);

  expectError(
      capnp_lite::ErrorCode::IndexOutOfRange,
      [&]() { (void)numberReader.getUInt(4u); }, "list index");
}

void testXorDefaultsAndEvolution() {
  // Zero-filled data sections read as the schema defaults.
  capnp_lite::MessageBuilder zeroBuilder(16u);
  capnp_lite::StructBuilder zeroRoot =
      capnp_lite::initRootStruct(zeroBuilder, 2u, 0u);
  (void)zeroRoot;
  const std::vector<std::uint8_t> zeroFrame = zeroBuilder.finish();
  capnp_lite::MessageReader zeroReader(zeroFrame.data(), zeroFrame.size());
  capnp_lite::StructReader zero = zeroReader.root();
  CHECK_EQ(zero.getDataWord(0u), 0u);
  CHECK_EQ(zero.getUInt(0u, 32u, 42u), 42u);
  CHECK_EQ(zero.getInt(32u, 16u, -7), -7);
  CHECK_TRUE(zero.getBool(48u, true) == true);
  CHECK_TRUE(zero.getFloat32(64u, 1.5f) == 1.5f);

  // Writing the default value stores zero (XOR encoding).
  capnp_lite::MessageBuilder defaultsBuilder(16u);
  capnp_lite::StructBuilder defaultsRoot =
      capnp_lite::initRootStruct(defaultsBuilder, 1u, 0u);
  defaultsRoot.setUInt(0u, 32u, 42u, 42u);
  defaultsRoot.setUInt(32u, 16u, 7u, 7u);
  defaultsRoot.setInt(48u, 8u, -1, -1);
  defaultsRoot.setBool(56u, true, true);
  const std::vector<std::uint8_t> defaultsFrame = defaultsBuilder.finish();
  capnp_lite::MessageReader defaultsReader(defaultsFrame.data(),
                                           defaultsFrame.size());
  capnp_lite::StructReader defaults = defaultsReader.root();
  CHECK_EQ(defaults.getDataWord(0u), 0u);
  CHECK_EQ(defaults.getUInt(0u, 32u, 42u), 42u);

  // v1 message: one data word and one pointer word.
  capnp_lite::MessageBuilder v1Builder(64u);
  capnp_lite::StructBuilder v1Root =
      capnp_lite::initRootStruct(v1Builder, 1u, 1u);
  v1Root.setUInt(0u, 32u, 42u, 100u);
  v1Root.setInt(32u, 8u, -1, -5);
  capnp_lite::StructBuilder v1Child =
      v1Root.initStructField(0u, 1u, 0u);
  v1Child.setUInt(0u, 32u, 5u, 77u);
  const std::vector<std::uint8_t> v1Frame = v1Builder.finish();

  // v2 schema expects more fields than the old message carries. Missing data
  // words and pointer slots must read as defaults/null, not as errors.
  capnp_lite::MessageReader v1Reader(v1Frame.data(), v1Frame.size());
  capnp_lite::StructReader old = v1Reader.root();
  CHECK_EQ(old.getUInt(0u, 32u, 42u), 100u);
  CHECK_EQ(old.getInt(32u, 8u, -1), -5);
  CHECK_EQ(old.getUInt(64u, 32u, 5u), 5u);
  CHECK_EQ(old.getUInt(96u, 8u, 200u), 200u);
  CHECK_TRUE(old.getBool(160u, true) == true);
  CHECK_TRUE(old.getStructField(0u).isNull() == false);
  CHECK_TRUE(old.getStructField(1u).isNull());
  CHECK_TRUE(old.getListField(1u).isNull());

  // v2 message carries extra data words; a v1 reader ignores them safely.
  capnp_lite::MessageBuilder v2Builder(64u);
  capnp_lite::StructBuilder v2Root =
      capnp_lite::initRootStruct(v2Builder, 4u, 1u);
  v2Root.setUInt(0u, 32u, 42u, 321u);
  v2Root.setInt(32u, 8u, -1, -9);
  v2Root.setUInt(64u, 32u, 5u, 0xABCDEF01u);
  v2Root.setUInt(192u, 64u, 0u, 0x0123456789ABCDEFull);
  const std::vector<std::uint8_t> v2Frame = v2Builder.finish();
  capnp_lite::MessageReader v2Reader(v2Frame.data(), v2Frame.size());
  capnp_lite::StructReader larger = v2Reader.root();
  CHECK_EQ(larger.dataWordCount(), 4u);
  CHECK_EQ(larger.getUInt(0u, 32u, 42u), 321u);
  CHECK_EQ(larger.getInt(32u, 8u, -1), -9);
}

void testAllListElementSizes() {
  // Void list.
  {
    capnp_lite::MessageBuilder builder(32u);
    capnp_lite::StructBuilder root =
        capnp_lite::initRootStruct(builder, 0u, 1u);
    capnp_lite::ListBuilder list = root.initListField(
        0u, capnp_lite::ElementSize::Void, 100u);
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    capnp_lite::ListReader listReader = reader.root().getListField(0u);
    CHECK_EQ(listReader.size(), 100u);
    CHECK_TRUE(listReader.elementSize() == capnp_lite::ElementSize::Void);
    listReader.getVoidElement(0u);
    expectError(
        capnp_lite::ErrorCode::IndexOutOfRange,
        [&]() { listReader.getVoidElement(100u); },
        "void list index");
    expectError(
        capnp_lite::ErrorCode::BadListElement,
        [&]() { (void)listReader.getUInt(0u); }, "void list scalar");
    (void)list;
  }

  // Bit list: packed LSB-first and crossing word boundaries.
  {
    capnp_lite::MessageBuilder builder(32u);
    capnp_lite::StructBuilder root =
        capnp_lite::initRootStruct(builder, 0u, 1u);
    capnp_lite::ListBuilder list =
        root.initListField(0u, capnp_lite::ElementSize::Bit, 70u);
    for (std::uint32_t i = 0u; i < 70u; ++i) {
      list.setBool(i, i % 3u == 0u);
    }
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    capnp_lite::ListReader listReader = reader.root().getListField(0u);
    CHECK_EQ(listReader.size(), 70u);
    for (std::uint32_t i = 0u; i < 70u; ++i) {
      CHECK_TRUE(listReader.getBool(i) == (i % 3u == 0u));
    }
  }

  // Byte, two-byte, four-byte, eight-byte lists.
  {
    capnp_lite::MessageBuilder builder(32u);
    capnp_lite::StructBuilder root =
        capnp_lite::initRootStruct(builder, 0u, 4u);
    capnp_lite::ListBuilder bytes =
        root.initListField(0u, capnp_lite::ElementSize::Byte, 5u);
    for (std::uint32_t i = 0u; i < 5u; ++i) {
      bytes.setUInt(i, i * 3u + 1u);
    }
    capnp_lite::ListBuilder words16 =
        root.initListField(1u, capnp_lite::ElementSize::TwoBytes, 6u);
    for (std::uint32_t i = 0u; i < 6u; ++i) {
      words16.setUInt(i, 0x1000u + i);
    }
    capnp_lite::ListBuilder words32 =
        root.initListField(2u, capnp_lite::ElementSize::FourBytes, 5u);
    for (std::uint32_t i = 0u; i < 5u; ++i) {
      words32.setUInt(i, 0xABCD0000u + i);
    }
    capnp_lite::ListBuilder words64 =
        root.initListField(3u, capnp_lite::ElementSize::EightBytes, 4u);
    for (std::uint32_t i = 0u; i < 4u; ++i) {
      words64.setUInt(i, 0x1111222233334444ull + i);
    }
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    capnp_lite::StructReader rootReader = reader.root();
    capnp_lite::ListReader bytesReader = rootReader.getListField(0u);
    capnp_lite::ListReader words16Reader = rootReader.getListField(1u);
    capnp_lite::ListReader words32Reader = rootReader.getListField(2u);
    capnp_lite::ListReader words64Reader = rootReader.getListField(3u);
    CHECK_EQ(bytesReader.size(), 5u);
    CHECK_EQ(words16Reader.size(), 6u);
    CHECK_EQ(words32Reader.size(), 5u);
    CHECK_EQ(words64Reader.size(), 4u);
    for (std::uint32_t i = 0u; i < 5u; ++i) {
      CHECK_EQ(bytesReader.getUInt(i), i * 3u + 1u);
      CHECK_EQ(words32Reader.getUInt(i), 0xABCD0000u + i);
    }
    for (std::uint32_t i = 0u; i < 6u; ++i) {
      CHECK_EQ(words16Reader.getUInt(i), 0x1000u + i);
    }
    for (std::uint32_t i = 0u; i < 4u; ++i) {
      CHECK_EQ(words64Reader.getUInt(i), 0x1111222233334444ull + i);
    }
  }

  // Sixteen-byte elements.
  {
    capnp_lite::MessageBuilder builder(32u);
    capnp_lite::StructBuilder root =
        capnp_lite::initRootStruct(builder, 0u, 1u);
    capnp_lite::ListBuilder list = root.initListField(
        0u, capnp_lite::ElementSize::SixteenBytes, 3u);
    for (std::uint32_t i = 0u; i < 3u; ++i) {
      list.setWord(i, 0u, 0xAAAA000000000000ull + i);
      list.setWord(i, 1u, 0xBBBB000000000000ull + i);
    }
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    capnp_lite::ListReader listReader = reader.root().getListField(0u);
    CHECK_EQ(listReader.size(), 3u);
    for (std::uint32_t i = 0u; i < 3u; ++i) {
      CHECK_EQ(listReader.getWord(i, 0u), 0xAAAA000000000000ull + i);
      CHECK_EQ(listReader.getWord(i, 1u), 0xBBBB000000000000ull + i);
    }
  }

  // Composite list with tag word and per-element data/pointer sections.
  {
    capnp_lite::MessageBuilder builder(128u);
    capnp_lite::StructBuilder root =
        capnp_lite::initRootStruct(builder, 0u, 1u);
    capnp_lite::ListBuilder list = root.initListField(
        0u, capnp_lite::ElementSize::Composite, 4u, 2u, 1u);
    CHECK_EQ(builder.getWord(list.location()),
             capnp_lite::makeStructPointer(0, 2u, 1u));
    for (std::uint32_t i = 0u; i < 4u; ++i) {
      capnp_lite::StructBuilder element = list.getStructElement(i);
      element.setUInt(0u, 32u, 777u, 1000u + i);
      element.setUInt(32u, 16u, 5u, 10u + i);
      if (i == 0u) {
        capnp_lite::ListBuilder tag =
            element.initListField(0u, capnp_lite::ElementSize::Byte, 2u);
        tag.setUInt(0u, static_cast<std::uint64_t>('o'));
        tag.setUInt(1u, static_cast<std::uint64_t>('k'));
      }
    }
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    capnp_lite::ListReader listReader = reader.root().getListField(0u);
    CHECK_EQ(listReader.size(), 4u);
    CHECK_TRUE(listReader.isComposite());
    CHECK_EQ(listReader.elementDataWordCount(), 2u);
    CHECK_EQ(listReader.elementPointerWordCount(), 1u);
    for (std::uint32_t i = 0u; i < 4u; ++i) {
      capnp_lite::StructReader element = listReader.getStructElement(i);
      CHECK_EQ(element.getUInt(0u, 32u, 777u), 1000u + i);
      CHECK_EQ(element.getUInt(32u, 16u, 5u), 10u + i);
    }
    capnp_lite::ListReader tagReader =
        listReader.getStructElement(0u).getListField(0u);
    CHECK_EQ(tagReader.size(), 2u);
    CHECK_EQ(tagReader.getUInt(0u), static_cast<std::uint64_t>('o'));
    CHECK_EQ(tagReader.getUInt(1u), static_cast<std::uint64_t>('k'));
  }
}

void testSingleFarAcrossThreeSegments() {
  capnp_lite::MessageBuilder builder(1u);
  const std::uint32_t s0 = reserve(builder, 1u);
  const std::uint32_t s1 = reserve(builder, 5u);
  const std::uint32_t s2 = reserve(builder, 3u);

  // Segment 0 root pointer -> single-word landing pad at segment 1 word 0.
  builder.putFarPointer({s0, 0u}, s1, 0u, false);
  // Landing pad holds a struct pointer to segment 1 word 3 (data=1, ptr=1).
  builder.putWord({s1, 0u}, capnp_lite::makeStructPointer(2, 1u, 1u));
  builder.putWord({s1, 3u}, 0xAAAA5555AAAA5555ull);
  // The object's pointer slot -> single-word landing pad at segment 2 word 0.
  builder.putFarPointer({s1, 4u}, s2, 0u, false);
  // Segment 2 landing pad -> struct at segment 2 word 2.
  builder.putWord({s2, 0u}, capnp_lite::makeStructPointer(1, 1u, 0u));
  builder.putWord({s2, 2u}, 0xBBBB3333BBBB3333ull);

  const std::vector<std::uint8_t> frame = builder.finish();
  capnp_lite::MessageReader reader(frame.data(), frame.size());
  CHECK_EQ(reader.segmentCount(), 3u);
  capnp_lite::StructReader root = reader.root();
  CHECK_TRUE(!root.isNull());
  CHECK_EQ(root.dataWordCount(), 1u);
  CHECK_EQ(root.pointerWordCount(), 1u);
  CHECK_EQ(root.getUInt(0u, 64u, 0u), 0xAAAA5555AAAA5555ull);
  capnp_lite::StructReader child = root.getStructField(0u);
  CHECK_EQ(child.getUInt(0u, 64u, 0u), 0xBBBB3333BBBB3333ull);

  // Root struct (2 words) + child struct (1 word). Landing pads are pointers,
  // not object storage, so they are not charged.
  CHECK_EQ(reader.usedTraversalWords(), 3u);
}

void testDoubleFarAcrossThreeSegments() {
  capnp_lite::MessageBuilder builder(1u);
  const std::uint32_t s0 = reserve(builder, 1u);
  const std::uint32_t s1 = reserve(builder, 2u);
  const std::uint32_t s2 = reserve(builder, 4u);

  builder.putFarPointer({s0, 0u}, s1, 0u, true);
  builder.putDoubleFarStructPad({s1, 0u}, {s2, 1u}, 2u, 1u);
  builder.putWord({s2, 1u}, 0x0123456789ABCDEFull);
  builder.putWord({s2, 2u}, 0xFEDCBA9876543210ull);
  builder.putWord({s2, 3u}, 0u);

  const std::vector<std::uint8_t> frame = builder.finish();
  capnp_lite::MessageReader reader(frame.data(), frame.size());
  CHECK_EQ(reader.segmentCount(), 3u);
  capnp_lite::StructReader root = reader.root();
  CHECK_TRUE(!root.isNull());
  CHECK_EQ(root.dataWordCount(), 2u);
  CHECK_EQ(root.pointerWordCount(), 1u);
  CHECK_EQ(root.getDataWord(0u), 0x0123456789ABCDEFull);
  CHECK_EQ(root.getDataWord(1u), 0xFEDCBA9876543210ull);
  CHECK_TRUE(root.getStructField(0u).isNull());
  CHECK_EQ(reader.usedTraversalWords(), 3u);

  // Double-far landing pad tag must describe the object.
  CHECK_EQ(builder.getWord({s1, 1u}),
           capnp_lite::makeStructPointer(0, 2u, 1u));
}

void testDoubleFarListAcrossThreeSegments() {
  capnp_lite::MessageBuilder builder(1u);
  const std::uint32_t s0 = reserve(builder, 2u);
  const std::uint32_t s1 = reserve(builder, 2u);
  const std::uint32_t s2 = reserve(builder, 4u);

  // Segment 0 word 0: root struct pointer to word 1.
  builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(0, 0u, 1u));
  // Root struct's single pointer field: double-far pointer into segment 1.
  builder.putFarPointer({s0, 1u}, s1, 0u, true);
  builder.putDoubleFarListPad({s1, 0u}, {s2, 0u},
                              capnp_lite::ElementSize::Composite, 3u);
  // Composite list: tag at word 0, three one-data-word elements.
  builder.putWord({s2, 0u}, capnp_lite::makeStructPointer(0, 1u, 0u));
  builder.putWord({s2, 1u}, 111u);
  builder.putWord({s2, 2u}, 222u);
  builder.putWord({s2, 3u}, 333u);

  const std::vector<std::uint8_t> frame = builder.finish();
  capnp_lite::MessageReader reader(frame.data(), frame.size());
  capnp_lite::StructReader root = reader.root();
  capnp_lite::ListReader list = root.getListField(0u);
  CHECK_EQ(list.size(), 3u);
  CHECK_TRUE(list.isComposite());
  CHECK_EQ(list.getStructElement(0u).getUInt(0u, 64u, 0u), 111u);
  CHECK_EQ(list.getStructElement(1u).getUInt(0u, 64u, 0u), 222u);
  CHECK_EQ(list.getStructElement(2u).getUInt(0u, 64u, 0u), 333u);
  // Root struct (1 word) + list (tag + 3 elements = 4 words).
  CHECK_EQ(reader.usedTraversalWords(), 5u);
}

void testFarNullAndPrimitiveList() {
  // A single-far landing pad containing the all-zero word means null.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    const std::uint32_t s1 = reserve(builder, 1u);
    builder.putFarPointer({s0, 0u}, s1, 0u, false);
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    CHECK_TRUE(reader.root().isNull());
    CHECK_EQ(reader.usedTraversalWords(), 0u);
  }

  // Single-far landing pad holding a primitive list pointer.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 2u);
    const std::uint32_t s1 = reserve(builder, 3u);
    builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(0, 0u, 1u));
    builder.putFarPointer({s0, 1u}, s1, 0u, false);
    builder.putWord({s1, 0u},
                    capnp_lite::makeListPointer(
                        0, capnp_lite::ElementSize::EightBytes, 2u));
    builder.putWord({s1, 1u}, 0x6000000000000000ull);
    builder.putWord({s1, 2u}, 0x7000000000000000ull);
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    capnp_lite::StructReader root = reader.root();
    capnp_lite::ListReader list = root.getListField(0u);
    CHECK_EQ(list.size(), 2u);
    CHECK_EQ(list.getUInt(0u), 0x6000000000000000ull);
    CHECK_EQ(list.getUInt(1u), 0x7000000000000000ull);
    CHECK_EQ(reader.usedTraversalWords(), 3u);
  }
}

void testAutoFarBuilder() {
  capnp_lite::MessageBuilder builder(5u);
  capnp_lite::StructBuilder root =
      capnp_lite::initRootStruct(builder, 0u, 3u);
  capnp_lite::StructBuilder first = root.initStructField(0u, 2u, 1u);
  first.setUInt(0u, 32u, 11u, 0x11111111u);
  first.setUInt(32u, 32u, 22u, 0x22222222u);
  capnp_lite::StructBuilder second = root.initStructField(1u, 2u, 1u);
  second.setUInt(0u, 32u, 33u, 0x33333333u);

  const std::vector<std::uint8_t> frame = builder.finish();
  CHECK_TRUE(builder.segmentCount() >= 2u);
  capnp_lite::MessageReader reader(frame.data(), frame.size());
  capnp_lite::StructReader rootReader = reader.root();
  capnp_lite::StructReader firstReader = rootReader.getStructField(0u);
  capnp_lite::StructReader secondReader = rootReader.getStructField(1u);
  CHECK_EQ(firstReader.getUInt(0u, 32u, 11u), 0x11111111u);
  CHECK_EQ(firstReader.getUInt(32u, 32u, 22u), 0x22222222u);
  CHECK_EQ(secondReader.getUInt(0u, 32u, 33u), 0x33333333u);
}

void testExplicitHighLevelFarModes() {
  capnp_lite::MessageBuilder builder(16u);
  const std::uint32_t s0 = builder.addSegment(16u);
  capnp_lite::StructBuilder root =
      capnp_lite::initRootStruct(builder, 0u, 2u);
  CHECK_EQ(root.location().segment, s0);

  const std::uint32_t s1 = builder.addSegment(16u);
  const capnp_lite::Location target1 = builder.allocate(s1, 3u);
  builder.linkStruct(root.pointerLocation(0u), target1, 1u, 2u,
                     capnp_lite::MessageBuilder::LinkMode::SingleFar);
  builder.putWord(target1, 0x1111222233334444ull);

  const std::uint32_t s2 = builder.addSegment(16u);
  const capnp_lite::Location target2 = builder.allocate(s2, 3u);
  builder.linkStruct(root.pointerLocation(1u), target2, 1u, 2u,
                     capnp_lite::MessageBuilder::LinkMode::DoubleFar, s1);
  builder.putWord(target2, 0xAAAABBBBCCCCDDDDull);

  const std::vector<std::uint8_t> frame = builder.finish();
  capnp_lite::MessageReader reader(frame.data(), frame.size());
  CHECK_EQ(reader.segmentCount(), 3u);
  capnp_lite::StructReader rootReader = reader.root();
  capnp_lite::StructReader child1 = rootReader.getStructField(0u);
  capnp_lite::StructReader child2 = rootReader.getStructField(1u);
  CHECK_EQ(child1.dataWordCount(), 1u);
  CHECK_EQ(child2.dataWordCount(), 1u);
  CHECK_EQ(child1.getUInt(0u, 64u, 0u), 0x1111222233334444ull);
  CHECK_EQ(child2.getUInt(0u, 64u, 0u), 0xAAAABBBBCCCCDDDDull);
  CHECK_EQ(reader.usedTraversalWords(), 8u);
}

void testAutoDoubleFarFallback() {
  // Segment capacity exactly fits the child body, leaving no room for a
  // single-word landing pad. The builder must fall back to a double-far pad in
  // a separate segment.
  capnp_lite::MessageBuilder builder(3u);
  capnp_lite::StructBuilder root =
      capnp_lite::initRootStruct(builder, 0u, 1u);
  capnp_lite::StructBuilder child = root.initStructField(0u, 2u, 1u);
  child.setUInt(0u, 32u, 0u, 0x12345678u);
  child.setUInt(32u, 32u, 0u, 0x9ABCDEF0u);

  const std::vector<std::uint8_t> frame = builder.finish();
  CHECK_TRUE(builder.segmentCount() >= 3u);
  capnp_lite::MessageReader reader(frame.data(), frame.size());
  capnp_lite::StructReader rootReader = reader.root();
  capnp_lite::StructReader childReader = rootReader.getStructField(0u);
  CHECK_EQ(childReader.dataWordCount(), 2u);
  CHECK_EQ(childReader.getUInt(0u, 32u, 0u), 0x12345678u);
  CHECK_EQ(childReader.getUInt(32u, 32u, 0u), 0x9ABCDEF0u);
  CHECK_EQ(reader.usedTraversalWords(), 4u);
}

void testCycleNestingLimit() {
  capnp_lite::MessageBuilder builder(1u);
  const std::uint32_t s0 = reserve(builder, 2u);
  builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(0, 0u, 1u));
  builder.putWord({s0, 1u}, capnp_lite::makeStructPointer(-1, 0u, 1u));
  const std::vector<std::uint8_t> frame = builder.finish();

  // The self-referential struct must be stopped by depth, not by a hang.
  capnp_lite::TraversalLimits limits{};
  limits.maxWords = 1000u;
  limits.maxDepth = 3u;
  capnp_lite::MessageReader reader(frame.data(), frame.size(), limits);
  expectError(
      capnp_lite::ErrorCode::NestingLimitExceeded,
      [&]() {
        capnp_lite::StructReader current = reader.root();
        for (unsigned i = 0; i < 10u; ++i) {
          current = current.getStructField(0u);
        }
      },
      "pointer cycle depth");

  capnp_lite::MessageReader validator(frame.data(), frame.size(), limits);
  expectError(
      capnp_lite::ErrorCode::NestingLimitExceeded,
      [&]() { validator.validate(); }, "pointer cycle validation");
}

void testAmplificationTraversalLimit() {
  capnp_lite::MessageBuilder builder(103u);
  const std::uint32_t s0 = reserve(builder, 103u);
  // Root struct: zero data words, two pointer words at words 1 and 2.
  builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(0, 0u, 2u));
  builder.putWord({s0, 1u}, capnp_lite::makeListPointer(1, capnp_lite::ElementSize::EightBytes, 100u));
  builder.putWord({s0, 2u}, capnp_lite::makeListPointer(0, capnp_lite::ElementSize::EightBytes, 100u));
  for (std::uint32_t i = 0u; i < 100u; ++i) {
    builder.putWord({s0, 3u + i}, 0x5000000000000000ull + i);
  }
  const std::vector<std::uint8_t> frame = builder.finish();

  // Exact budget: 2 words for the shared root + 100 for the same list read
  // twice = 202. Re-reading must count again even though the region is shared.
  capnp_lite::TraversalLimits exact{};
  exact.maxWords = 202u;
  exact.maxDepth = 64u;
  capnp_lite::MessageReader reader(frame.data(), frame.size(), exact);
  capnp_lite::StructReader root = reader.root();
  CHECK_EQ(reader.usedTraversalWords(), 2u);
  capnp_lite::ListReader first = root.getListField(0u);
  CHECK_EQ(first.size(), 100u);
  CHECK_EQ(reader.usedTraversalWords(), 102u);
  capnp_lite::ListReader second = root.getListField(1u);
  CHECK_EQ(second.size(), 100u);
  CHECK_EQ(reader.usedTraversalWords(), 202u);
  CHECK_EQ(reader.remainingTraversalWords(), 0u);
  CHECK_EQ(second.getUInt(0u), 0x5000000000000000ull);

  capnp_lite::TraversalLimits oneShort{};
  oneShort.maxWords = 201u;
  oneShort.maxDepth = 64u;
  capnp_lite::MessageReader tight(frame.data(), frame.size(), oneShort);
  capnp_lite::StructReader tightRoot = tight.root();
  (void)tightRoot.getListField(0u);
  expectError(
      capnp_lite::ErrorCode::TraversalLimitExceeded,
      [&]() { (void)tightRoot.getListField(1u); },
      "shared list amplification");

  capnp_lite::TraversalLimits tooSmall{};
  tooSmall.maxWords = 101u;
  tooSmall.maxDepth = 64u;
  capnp_lite::MessageReader tiny(frame.data(), frame.size(), tooSmall);
  capnp_lite::StructReader tinyRoot = tiny.root();
  expectError(
      capnp_lite::ErrorCode::TraversalLimitExceeded,
      [&]() { (void)tinyRoot.getListField(0u); },
      "single list over budget");
}

void testCompositeAmplification() {
  capnp_lite::MessageBuilder builder(135u);
  const std::uint32_t s0 = reserve(builder, 135u);
  builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(0, 0u, 1u));
  builder.putWord({s0, 1u}, capnp_lite::makeListPointer(
                               0, capnp_lite::ElementSize::Composite, 32u));
  builder.putWord({s0, 2u}, capnp_lite::makeStructPointer(0, 0u, 1u));
  for (std::uint32_t i = 0u; i < 32u; ++i) {
    // Every element points at the same 100-word struct at word 35.
    builder.putWord({s0, 3u + i},
                    capnp_lite::makeStructPointer(
                        static_cast<std::int32_t>(31u - i), 100u, 0u));
  }
  for (std::uint32_t i = 0u; i < 100u; ++i) {
    builder.putWord({s0, 35u + i}, 0x1000000000000000ull + i);
  }
  const std::vector<std::uint8_t> frame = builder.finish();

  // Root (1) + composite list (tag + 32 pointer words = 33) + 32 x 100.
  const std::uint64_t expectedCost = 1u + 33u + 32u * 100u;

  capnp_lite::TraversalLimits exact{};
  exact.maxWords = expectedCost;
  exact.maxDepth = 64u;
  capnp_lite::MessageReader ok(frame.data(), frame.size(), exact);
  ok.validate();

  capnp_lite::TraversalLimits oneShort{};
  oneShort.maxWords = expectedCost - 1u;
  oneShort.maxDepth = 64u;
  capnp_lite::MessageReader blocked(frame.data(), frame.size(), oneShort);
  expectError(
      capnp_lite::ErrorCode::TraversalLimitExceeded,
      [&]() { blocked.validate(); }, "composite amplification");

  // Incremental traversal follows the same accounting.
  capnp_lite::TraversalLimits incremental{};
  incremental.maxWords = 1u + 33u + 100u;
  incremental.maxDepth = 64u;
  capnp_lite::MessageReader reader(frame.data(), frame.size(), incremental);
  capnp_lite::ListReader list = reader.root().getListField(0u);
  CHECK_EQ(reader.usedTraversalWords(), 34u);
  (void)list.getStructElement(0u).getStructField(0u);
  CHECK_EQ(reader.usedTraversalWords(), 134u);
  expectError(
      capnp_lite::ErrorCode::TraversalLimitExceeded,
      [&]() { (void)list.getStructElement(1u).getStructField(0u); },
      "second element over budget");
}

void testMalformedFarAndComposite() {
  // A single-far landing pad may not itself contain a far pointer.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    const std::uint32_t s1 = reserve(builder, 1u);
    builder.putFarPointer({s0, 0u}, s1, 0u, false);
    builder.putWord({s1, 0u}, capnp_lite::makeFarPointer(s0, 0u, false));
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    expectError(
        capnp_lite::ErrorCode::BadLandingPad,
        [&]() { (void)reader.root(); }, "nested far landing pad");
  }

  // Double-far word 0 must be a single far pointer.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    const std::uint32_t s1 = reserve(builder, 2u);
    const std::uint32_t s2 = reserve(builder, 1u);
    builder.putFarPointer({s0, 0u}, s1, 0u, true);
    builder.putWord({s1, 0u}, capnp_lite::makeStructPointer(0, 1u, 0u));
    builder.putWord({s1, 1u}, capnp_lite::makeStructPointer(0, 1u, 0u));
    (void)s2;
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    expectError(
        capnp_lite::ErrorCode::BadLandingPad,
        [&]() { (void)reader.root(); }, "double far word 0");
  }

  // Double-far tag offset must be zero.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    const std::uint32_t s1 = reserve(builder, 2u);
    const std::uint32_t s2 = reserve(builder, 1u);
    builder.putFarPointer({s0, 0u}, s1, 0u, true);
    builder.putWord({s1, 0u}, capnp_lite::makeFarPointer(s2, 0u, false));
    builder.putWord({s1, 1u}, capnp_lite::makeStructPointer(1, 1u, 0u));
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    expectError(
        capnp_lite::ErrorCode::BadLandingPad,
        [&]() { (void)reader.root(); }, "double far tag offset");
  }

  // Far pointer naming a nonexistent segment.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    builder.putWord({s0, 0u}, capnp_lite::makeFarPointer(99u, 0u, false));
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    expectError(
        capnp_lite::ErrorCode::SegmentOutOfRange,
        [&]() { (void)reader.root(); }, "far segment");
  }

  // Far landing pad outside its segment.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    const std::uint32_t s1 = reserve(builder, 1u);
    builder.putFarPointer({s0, 0u}, s1, 1u, false);
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    expectError(
        capnp_lite::ErrorCode::BadLandingPad,
        [&]() { (void)reader.root(); }, "landing pad bounds");
  }

  // Composite tag with a nonzero offset is invalid.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 3u);
    builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(0, 0u, 1u));
    builder.putWord({s0, 1u}, capnp_lite::makeListPointer(
                                 0, capnp_lite::ElementSize::Composite, 1u));
    builder.putWord({s0, 2u}, capnp_lite::makeStructPointer(1, 1u, 0u));
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    capnp_lite::StructReader root = reader.root();
    expectError(
        capnp_lite::ErrorCode::BadCompositeTag,
        [&]() { (void)root.getListField(0u); }, "composite tag offset");
  }
}

void testBoundsRejections() {
  // Struct target beyond the segment.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(100, 1u, 0u));
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    expectError(
        capnp_lite::ErrorCode::PointerOutOfBounds,
        [&]() { (void)reader.root(); }, "struct target bounds");
  }

  // Struct body extends beyond the segment.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(0, 2u, 0u));
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    expectError(
        capnp_lite::ErrorCode::PointerOutOfBounds,
        [&]() { (void)reader.root(); }, "struct body bounds");
  }

  // List element count does not fit in the segment.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 2u);
    builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(0, 0u, 1u));
    builder.putWord({s0, 1u}, capnp_lite::makeListPointer(
                                 0, capnp_lite::ElementSize::EightBytes,
                                 0x1FFFFFFFu));
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    capnp_lite::StructReader root = reader.root();
    expectError(
        capnp_lite::ErrorCode::PointerOutOfBounds,
        [&]() { (void)root.getListField(0u); }, "list bounds");
  }

  // Negative offset before the start of a segment.
  {
    capnp_lite::MessageBuilder builder(1u);
    const std::uint32_t s0 = reserve(builder, 1u);
    builder.putWord({s0, 0u}, capnp_lite::makeStructPointer(-2, 0u, 0u));
    const std::vector<std::uint8_t> frame = builder.finish();
    capnp_lite::MessageReader reader(frame.data(), frame.size());
    expectError(
        capnp_lite::ErrorCode::PointerOutOfBounds,
        [&]() { (void)reader.root(); }, "negative target");
  }
}

void run(const char* name, void (*function)()) {
  const int before = g_failures;
  std::cout << "[ RUN      ] " << name << "\n";
  function();
  const int after = g_failures;
  if (before == after) {
    std::cout << "[       OK ] " << name << "\n";
  } else {
    std::cout << "[  FAILED  ] " << name << " (" << (after - before)
              << " checks)\n";
  }
}

}  // namespace

int main() {
  run("FrameHeader", testFrameHeader);
  run("PointerEncoding", testPointerEncoding);
  run("BuilderRoundTrip", testBuilderRoundTrip);
  run("XorDefaultsAndEvolution", testXorDefaultsAndEvolution);
  run("AllListElementSizes", testAllListElementSizes);
  run("SingleFarThreeSegments", testSingleFarAcrossThreeSegments);
  run("DoubleFarThreeSegments", testDoubleFarAcrossThreeSegments);
  run("DoubleFarListThreeSegments", testDoubleFarListAcrossThreeSegments);
  run("FarNullAndPrimitiveList", testFarNullAndPrimitiveList);
  run("AutoFarBuilder", testAutoFarBuilder);
  run("ExplicitHighLevelFarModes", testExplicitHighLevelFarModes);
  run("AutoDoubleFarFallback", testAutoDoubleFarFallback);
  run("CycleNestingLimit", testCycleNestingLimit);
  run("AmplificationTraversalLimit", testAmplificationTraversalLimit);
  run("CompositeAmplification", testCompositeAmplification);
  run("MalformedFarAndComposite", testMalformedFarAndComposite);
  run("BoundsRejections", testBoundsRejections);

  if (g_failures == 0) {
    std::cout << "All tests passed.\n";
    return 0;
  }
  std::cout << g_failures << " check(s) failed.\n";
  return 1;
}
