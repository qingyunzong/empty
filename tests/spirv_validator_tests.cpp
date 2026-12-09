#include "spirv_validator/spirv_validator.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using spirv_validator::Endianness;
using spirv_validator::ErrorCode;
using spirv_validator::InstructionView;
using spirv_validator::ValidationOptions;
using spirv_validator::ValidationResult;
using Words = std::vector<std::uint32_t>;
using Bytes = std::vector<std::byte>;

struct TestFailure : std::exception {};

int failures = 0;
int checks = 0;

#define REQUIRE(condition)                                                    \
  do {                                                                        \
    ++checks;                                                                 \
    if (!(condition)) {                                                       \
      std::cerr << __FILE__ << ':' << __LINE__ << ": requirement failed: "    \
                << #condition << '\n';                                        \
      throw TestFailure{};                                                    \
    }                                                                         \
  } while (false)

Words make_header(std::uint32_t bound) {
  return {spirv_validator::kSpirvMagic, 0x00010000u, 0u, bound, 0u};
}

void instruction(Words& module, std::uint16_t opcode,
                 std::initializer_list<std::uint32_t> operands) {
  const std::uint32_t word_count =
      static_cast<std::uint32_t>(operands.size()) + 1u;
  module.push_back((word_count << 16u) | opcode);
  module.insert(module.end(), operands.begin(), operands.end());
}

Words pack_string(std::string_view text) {
  Bytes bytes;
  bytes.reserve(text.size() + 4u);
  for (const char character : text) {
    bytes.push_back(static_cast<std::byte>(
        static_cast<unsigned char>(character)));
  }
  bytes.push_back(std::byte{0});
  while (bytes.size() % 4u != 0u) {
    bytes.push_back(std::byte{0});
  }

  Words words;
  words.reserve(bytes.size() / 4u);
  for (std::size_t offset = 0; offset < bytes.size(); offset += 4u) {
    std::uint32_t word = 0u;
    for (std::size_t index = 0; index < 4u; ++index) {
      word |= static_cast<std::uint32_t>(
                  std::to_integer<std::uint8_t>(bytes[offset + index]))
              << (index * 8u);
    }
    words.push_back(word);
  }
  return words;
}

void instruction_with_string(Words& module, std::uint16_t opcode,
                             std::initializer_list<std::uint32_t> prefix,
                             std::string_view text) {
  Words operands(prefix);
  const Words string_words = pack_string(text);
  operands.insert(operands.end(), string_words.begin(), string_words.end());
  const std::uint32_t word_count =
      static_cast<std::uint32_t>(operands.size()) + 1u;
  module.push_back((word_count << 16u) | opcode);
  module.insert(module.end(), operands.begin(), operands.end());
}

Bytes encode(const Words& words, Endianness endianness) {
  Bytes bytes;
  bytes.reserve(words.size() * 4u);
  for (const std::uint32_t word : words) {
    if (endianness == Endianness::little) {
      for (std::uint32_t shift = 0u; shift < 32u; shift += 8u) {
        bytes.push_back(
            static_cast<std::byte>((word >> shift) & 0xffu));
      }
    } else {
      for (std::uint32_t shift = 32u; shift > 0u; shift -= 8u) {
        bytes.push_back(
            static_cast<std::byte>((word >> (shift - 8u)) & 0xffu));
      }
    }
  }
  return bytes;
}

std::span<const std::byte> span_of(const Bytes& bytes) {
  return std::span<const std::byte>(bytes.data(), bytes.size());
}

Words make_valid_module() {
  Words module = make_header(6u);
  instruction(module, 15u, {1u});                    // OpCapability Shader
  instruction(module, 12u, {0u, 1u});                // OpMemoryModel Logical GLSL450
  instruction_with_string(module, 13u, {5u, 4u}, "main");  // OpEntryPoint
  instruction(module, 14u, {4u, 17u, 1u, 1u, 1u});  // OpExecutionMode LocalSize
  instruction(module, 16u, {2u});                    // OpTypeVoid
  instruction(module, 30u, {3u, 2u});                // OpTypeFunction
  instruction_with_string(module, 5u, {4u}, "main"); // OpName
  instruction(module, 54u, {2u, 4u, 0u, 3u});        // OpFunction
  instruction(module, 248u, {5u});                   // OpLabel
  instruction(module, 253u, {});                     // OpReturn
  instruction(module, 56u, {});                      // OpFunctionEnd
  return module;
}

ValidationResult run_validate(const Words& words,
                              Endianness endianness = Endianness::little,
                              const ValidationOptions& options = {},
                              spirv_validator::InstructionSink sink = {}) {
  const Bytes bytes = encode(words, endianness);
  return spirv_validator::validate(span_of(bytes), options, sink);
}

ValidationResult expect_ok(const Words& words,
                           Endianness endianness = Endianness::little) {
  const ValidationResult result = run_validate(words, endianness);
  REQUIRE(result.ok());
  REQUIRE(result.diagnostic.code == ErrorCode::ok);
  return result;
}

ValidationResult expect_error(const Words& words, ErrorCode code,
                              Endianness endianness = Endianness::little) {
  const ValidationResult result = run_validate(words, endianness);
  REQUIRE(!result.ok());
  REQUIRE(result.diagnostic.code == code);
  return result;
}

Bytes make_valid_bytes(Endianness endianness = Endianness::little) {
  return encode(make_valid_module(), endianness);
}

struct Capture {
  std::size_t count = 0u;
  std::uint16_t first_opcode = 0u;
  std::uint32_t first_operand = 0u;
  bool saw_big_endian = false;
  bool abort_on_first = false;
};

bool capture_instruction(void* context, const InstructionView& instruction) {
  auto& capture = *static_cast<Capture*>(context);
  if (capture.count == 0u) {
    capture.first_opcode = static_cast<std::uint16_t>(instruction.opcode());
    capture.first_operand = instruction.operand(0u);
  }
  capture.saw_big_endian = capture.saw_big_endian || instruction.is_big_endian();
  ++capture.count;
  return !(capture.abort_on_first && capture.count == 1u);
}

void test_valid_modules() {
  REQUIRE(make_valid_module().size() > spirv_validator::kHeaderWordCount);

  const ValidationResult little = expect_ok(make_valid_module());
  REQUIRE(little.instruction_count == 11u);
  REQUIRE(little.header.endianness == Endianness::little);
  REQUIRE(little.header.bound == 6u);
  REQUIRE(little.word_count == make_valid_module().size());

  const ValidationResult big =
      expect_ok(make_valid_module(), Endianness::big);
  REQUIRE(big.instruction_count == 11u);
  REQUIRE(big.header.endianness == Endianness::big);
  REQUIRE(big.header.version == 0x00010000u);

  Words version_16 = make_header(1u);
  version_16[1] = 0x00010600u;
  expect_ok(version_16);

  Words nop = make_header(1u);
  instruction(nop, 0u, {});
  expect_ok(nop);
}

void test_streaming_view_and_visitor() {
  const InstructionView empty_view;
  REQUIRE(empty_view.word(0u) == 0u);
  REQUIRE(empty_view.raw_bytes().empty());

  Capture little_capture;
  spirv_validator::InstructionSink sink{&little_capture,
                                        &capture_instruction};
  const ValidationResult result = run_validate(
      make_valid_module(), Endianness::little, {}, sink);
  REQUIRE(result.ok());
  REQUIRE(little_capture.count == 11u);
  REQUIRE(little_capture.first_opcode == 15u);
  REQUIRE(little_capture.first_operand == 1u);
  REQUIRE(!little_capture.saw_big_endian);

  Capture big_capture;
  spirv_validator::InstructionSink big_sink{&big_capture,
                                            &capture_instruction};
  const ValidationResult big = run_validate(
      make_valid_module(), Endianness::big, {}, big_sink);
  REQUIRE(big.ok());
  REQUIRE(big_capture.first_opcode == 15u);
  REQUIRE(big_capture.first_operand == 1u);
  REQUIRE(big_capture.saw_big_endian);

  Capture aborted;
  aborted.abort_on_first = true;
  spirv_validator::InstructionSink abort_sink{&aborted, &capture_instruction};
  const ValidationResult abort_result = run_validate(
      make_valid_module(), Endianness::little, {}, abort_sink);
  REQUIRE(abort_result.diagnostic.code == ErrorCode::visitor_aborted);
  REQUIRE(abort_result.instruction_count == 1u);
}

void test_header_rejections() {
  Words too_short = make_header(1u);
  too_short.resize(4u);
  expect_error(too_short, ErrorCode::input_too_short);

  Bytes unaligned = make_valid_bytes();
  unaligned.push_back(std::byte{0});
  const ValidationResult unaligned_result =
      spirv_validator::validate(span_of(unaligned));
  REQUIRE(unaligned_result.diagnostic.code ==
          ErrorCode::input_size_not_word_aligned);

  Words bad_magic = make_header(1u);
  bad_magic[0] = 0x12345678u;
  expect_error(bad_magic, ErrorCode::bad_magic);
  expect_error(bad_magic, ErrorCode::bad_magic, Endianness::big);

  Words bad_version = make_header(1u);
  bad_version[1] = 0x00020000u;
  expect_error(bad_version, ErrorCode::unsupported_version);
  bad_version[1] = 0x00010001u;
  expect_error(bad_version, ErrorCode::unsupported_version);

  Words bad_schema = make_header(1u);
  bad_schema[4] = 7u;
  expect_error(bad_schema, ErrorCode::invalid_schema);

  Words zero_bound = make_header(0u);
  expect_error(zero_bound, ErrorCode::invalid_bound);

  ValidationOptions relaxed;
  relaxed.validate_version = false;
  relaxed.validate_schema = false;
  const ValidationResult relaxed_result = run_validate(bad_version, {},
                                                        relaxed);
  REQUIRE(relaxed_result.header.version == 0x00010001u);
}

void test_instruction_extent_rejections() {
  Words zero_count = make_header(1u);
  zero_count.push_back(0u);
  expect_error(zero_count, ErrorCode::zero_word_count);
  expect_error(zero_count, ErrorCode::zero_word_count, Endianness::big);

  Words beyond_tail = make_header(1u);
  beyond_tail.push_back((2u << 16u) | 1u);
  expect_error(beyond_tail, ErrorCode::instruction_out_of_bounds);
  expect_error(beyond_tail, ErrorCode::instruction_out_of_bounds,
               Endianness::big);

  Words truncated_operands = make_header(2u);
  truncated_operands.push_back((5u << 16u) | 1u);
  truncated_operands.push_back(1u);
  truncated_operands.push_back(2u);
  expect_error(truncated_operands, ErrorCode::instruction_out_of_bounds);

  Words missing_result_operand = make_header(1u);
  instruction(missing_result_operand, 1u, {});
  expect_error(missing_result_operand, ErrorCode::missing_operand);

  // The loop must still make forward progress after rejecting the above.
  expect_ok(make_valid_module());
}

void test_result_id_checks() {
  Words result_zero = make_header(2u);
  instruction(result_zero, 1u, {1u, 0u});  // OpUndef type 1, result 0
  expect_error(result_zero, ErrorCode::result_id_zero);

  Words at_bound = make_header(2u);
  instruction(at_bound, 1u, {1u, 2u});  // OpUndef type 1, result 2
  expect_error(at_bound, ErrorCode::result_id_out_of_bounds);

  Words past_bound = make_header(2u);
  instruction(past_bound, 1u, {1u, 99u});
  expect_error(past_bound, ErrorCode::result_id_out_of_bounds);

  Words duplicate = make_header(3u);
  instruction(duplicate, 1u, {1u, 2u});
  instruction(duplicate, 1u, {1u, 2u});
  expect_error(duplicate, ErrorCode::duplicate_result_id);

  Words many_unique = make_header(10u);
  for (std::uint32_t id = 1u; id < 10u; ++id) {
    instruction(many_unique, 1u, {1u, id});
  }
  expect_ok(many_unique);

  Words high_sparse = make_header(0xffffffffu);
  instruction(high_sparse, 1u, {1u, 0xfffffffdu});
  expect_ok(high_sparse);

  ValidationOptions no_bounds = {};
  no_bounds.check_result_id_bounds = false;
  const ValidationResult no_bounds_result = run_validate(at_bound, {},
                                                          no_bounds);
  REQUIRE(no_bounds_result.ok());
  REQUIRE(no_bounds_result.header.bound == 2u);
}

void test_literal_strings() {
  Words missing_terminator = make_header(2u);
  missing_terminator.push_back((3u << 16u) | 5u);  // OpName target, "abcd"
  missing_terminator.push_back(1u);
  missing_terminator.push_back(0x64636261u);
  expect_error(missing_terminator, ErrorCode::string_missing_terminator);

  Words valid_name = make_header(2u);
  instruction_with_string(valid_name, 5u, {1u}, "main");
  expect_ok(valid_name);
  expect_ok(valid_name, Endianness::big);

  Words empty_name = make_header(2u);
  instruction_with_string(empty_name, 5u, {1u}, "");
  expect_ok(empty_name);

  Words utf8_name = make_header(2u);
  instruction_with_string(utf8_name, 5u, {1u}, "\xC3\xA9");
  expect_ok(utf8_name);
  expect_ok(utf8_name, Endianness::big);

  Words long_name = make_header(2u);
  instruction_with_string(long_name, 5u, {1u}, "hello world");
  expect_ok(long_name);
  expect_ok(long_name, Endianness::big);

  Words invalid_utf8 = make_header(2u);
  invalid_utf8.push_back((3u << 16u) | 5u);
  invalid_utf8.push_back(1u);
  invalid_utf8.push_back(0x000080c0u);  // overlong C0 80, then padded zero
  expect_error(invalid_utf8, ErrorCode::invalid_utf8);

  Words truncated_utf8 = make_header(2u);
  truncated_utf8.push_back((3u << 16u) | 5u);
  truncated_utf8.push_back(1u);
  truncated_utf8.push_back(0x000000f0u);  // 4-byte prefix followed by NUL
  expect_error(truncated_utf8, ErrorCode::invalid_utf8);

  Words nonzero_padding = make_header(2u);
  nonzero_padding.push_back((3u << 16u) | 5u);
  nonzero_padding.push_back(1u);
  nonzero_padding.push_back(0x00414200u);  // NUL, then B, A, NUL
  expect_error(nonzero_padding, ErrorCode::string_nonzero_padding);

  Words emoji = make_header(2u);
  instruction_with_string(emoji, 5u, {1u}, "\xF0\x9F\x98\x80");
  expect_ok(emoji);

  Words entry_with_interface = make_header(7u);
  instruction(entry_with_interface, 13u, {5u, 4u, 0u, 6u});
  expect_ok(entry_with_interface);

  Words entry_missing_terminator = make_header(7u);
  entry_missing_terminator.push_back((4u << 16u) | 13u);
  entry_missing_terminator.push_back(5u);
  entry_missing_terminator.push_back(4u);
  entry_missing_terminator.push_back(0x64636261u);
  expect_error(entry_missing_terminator, ErrorCode::string_missing_terminator);

  Words opaque = make_header(2u);
  instruction_with_string(opaque, 28u, {1u}, "opaque");
  expect_ok(opaque);

  Words opaque_missing_terminator = make_header(2u);
  opaque_missing_terminator.push_back((3u << 16u) | 28u);
  opaque_missing_terminator.push_back(1u);
  opaque_missing_terminator.push_back(0x64636261u);
  expect_error(opaque_missing_terminator,
               ErrorCode::string_missing_terminator);

  Words result_strings = make_header(4u);
  instruction_with_string(result_strings, 7u, {1u}, "string");
  instruction_with_string(result_strings, 10u, {2u}, "import");
  instruction_with_string(result_strings, 6u, {3u, 0u}, "member");
  expect_ok(result_strings);
  expect_ok(result_strings, Endianness::big);

  Words string_missing_terminator = make_header(2u);
  string_missing_terminator.push_back((3u << 16u) | 7u);
  string_missing_terminator.push_back(1u);
  string_missing_terminator.push_back(0x64636261u);
  expect_error(string_missing_terminator,
               ErrorCode::string_missing_terminator);

  Words source = make_header(3u);
  instruction_with_string(source, 3u, {1u, 100u, 2u}, "source text");
  expect_ok(source);

  Words linkage = make_header(2u);
  const Words linkage_name = pack_string("entry");
  const std::uint32_t linkage_word_count =
      static_cast<std::uint32_t>(4u + linkage_name.size());
  linkage.push_back((linkage_word_count << 16u) | 71u);
  linkage.push_back(1u);
  linkage.push_back(41u);
  linkage.insert(linkage.end(), linkage_name.begin(), linkage_name.end());
  linkage.push_back(0u);  // LinkageType Export
  expect_ok(linkage);
}

void run_test(std::string_view name, const std::function<void()>& test) {
  try {
    test();
    std::cout << "PASS " << name << '\n';
  } catch (const TestFailure&) {
    std::cout << "FAIL " << name << '\n';
    ++failures;
  } catch (const std::exception& exception) {
    std::cout << "FAIL " << name << ": " << exception.what() << '\n';
    ++failures;
  }
  std::cout.flush();
}

void test_random_malformed_modules() {
  std::mt19937 random(0x5a17c0deu);
  const Bytes valid = make_valid_bytes();

  for (std::size_t iteration = 0; iteration < 20000u; ++iteration) {
    Bytes input;
    if ((iteration & 1u) != 0u) {
      input = valid;
      const std::size_t mutations = 1u + (random() % 8u);
      for (std::size_t mutation = 0; mutation < mutations; ++mutation) {
        if (input.empty()) {
          break;
        }
        const std::size_t position = random() % input.size();
        input[position] = static_cast<std::byte>(random() & 0xffu);
      }
      if ((random() & 3u) == 0u) {
        input.resize(random() % (input.size() + 1u));
      }
    } else {
      const std::size_t word_count = random() % 160u;
      input.reserve(word_count * 4u);
      for (std::size_t index = 0; index < word_count * 4u; ++index) {
        input.push_back(static_cast<std::byte>(random() & 0xffu));
      }
      if (word_count >= 5u && (random() & 1u) != 0u) {
        Words header = make_header(1u + (random() % 1000u));
        Bytes header_bytes = encode(header, Endianness::little);
        for (std::size_t index = 0; index < header_bytes.size(); ++index) {
          input[index] = header_bytes[index];
        }
      }
    }

    const ValidationResult result = spirv_validator::validate(span_of(input));
    if (result.ok()) {
      REQUIRE(result.header.bound != 0u);
      REQUIRE(result.word_count == input.size() / 4u);
    }
  }
}

}  // namespace

int main() {
  run_test("valid modules and both byte orders", test_valid_modules);
  run_test("streaming view and visitor", test_streaming_view_and_visitor);
  run_test("header rejections", test_header_rejections);
  run_test("instruction extent rejections",
           test_instruction_extent_rejections);
  run_test("result id bounds and uniqueness", test_result_id_checks);
  run_test("literal strings", test_literal_strings);
  run_test("random malformed module stress", test_random_malformed_modules);

  std::cout << checks << " checks, " << failures << " failures\n";
  return failures == 0 ? 0 : 1;
}
