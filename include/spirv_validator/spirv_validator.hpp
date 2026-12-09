#ifndef SPIRV_VALIDATOR_SPIRV_VALIDATOR_HPP
#define SPIRV_VALIDATOR_SPIRV_VALIDATOR_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace spirv_validator {

inline constexpr std::uint32_t kSpirvMagic = 0x07230203u;
inline constexpr std::size_t kHeaderWordCount = 5u;

enum class Endianness : std::uint8_t {
  little,
  big,
};

enum class ErrorCode : std::uint8_t {
  ok = 0,
  input_too_short,
  input_size_not_word_aligned,
  bad_magic,
  unsupported_version,
  invalid_schema,
  invalid_bound,
  zero_word_count,
  instruction_out_of_bounds,
  missing_operand,
  result_id_zero,
  result_id_out_of_bounds,
  duplicate_result_id,
  string_missing_terminator,
  invalid_utf8,
  string_nonzero_padding,
  visitor_aborted,
  out_of_memory,
};

[[nodiscard]] std::string_view to_string(ErrorCode code) noexcept;
[[nodiscard]] std::string_view to_string(Endianness endianness) noexcept;

struct Header {
  std::uint32_t version = 0;
  std::uint32_t generator = 0;
  std::uint32_t bound = 0;
  std::uint32_t schema = 0;
  Endianness endianness = Endianness::little;
};

struct Diagnostic {
  ErrorCode code = ErrorCode::ok;
  std::size_t word_offset = 0;
  std::uint32_t opcode = 0;
  std::uint32_t id = 0;
  std::uint32_t operand_index = 0;
};

struct ValidationOptions {
  bool validate_version = true;
  bool validate_schema = true;
  bool check_result_id_bounds = true;
  bool require_unique_result_ids = true;
  bool validate_string_terminators = true;
  bool validate_utf8 = true;
};

class InstructionView {
 public:
  InstructionView() noexcept = default;

  // Absolute module word index of the instruction's first word (the five-word
  // header is included in this coordinate).
  [[nodiscard]] std::size_t word_offset() const noexcept {
    return word_offset_;
  }

  [[nodiscard]] std::uint32_t opcode() const noexcept {
    return static_cast<std::uint32_t>(first_word_ & 0xffffu);
  }

  [[nodiscard]] std::uint32_t word_count() const noexcept {
    return static_cast<std::uint32_t>(first_word_ >> 16u);
  }

  [[nodiscard]] std::uint32_t operand_count() const noexcept {
    return word_count() == 0u ? 0u : word_count() - 1u;
  }

  [[nodiscard]] bool is_big_endian() const noexcept { return big_endian_; }

  // Returns instruction word `index` in host byte order. Word 0 contains the
  // opcode and word count; operand `i` is word `i + 1`.
  [[nodiscard]] std::uint32_t word(std::uint32_t index) const noexcept;

  [[nodiscard]] std::uint32_t operand(std::uint32_t index) const noexcept {
    return word(index + 1u);
  }

  // Returns the instruction's bytes exactly as they appear in the module.
  [[nodiscard]] std::span<const std::byte> raw_bytes() const noexcept;

 private:
  friend struct InstructionFactory;

  InstructionView(const std::byte* module, std::size_t word_offset,
                  std::uint32_t first_word, bool swap, bool big_endian) noexcept
      : module_(module),
        word_offset_(word_offset),
        first_word_(first_word),
        swap_(swap),
        big_endian_(big_endian) {}

  const std::byte* module_ = nullptr;
  std::size_t word_offset_ = 0;
  std::uint32_t first_word_ = 0;
  bool swap_ = false;
  bool big_endian_ = false;
};

struct ValidationResult {
  Diagnostic diagnostic{};
  Header header{};
  std::size_t instruction_count = 0;
  std::size_t word_count = 0;

  [[nodiscard]] bool ok() const noexcept {
    return diagnostic.code == ErrorCode::ok;
  }

  explicit operator bool() const noexcept { return ok(); }
};

struct InstructionSink {
  void* context = nullptr;
  bool (*callback)(void* context, const InstructionView& instruction) = nullptr;

  explicit operator bool() const noexcept { return callback != nullptr; }
};

// Performs a read-only, allocation-free-for-ordinary-modules streaming pass.
// The source bytes are never retained after this call. Only a sparse hash set
// is allocated when result IDs are present and uniqueness checking is enabled.
//
// The callback, when supplied, runs after the current instruction has passed
// structural, string and result-ID checks. The view is valid only for the
// duration of the callback. Returning false (or throwing) stops validation
// with ErrorCode::visitor_aborted.
[[nodiscard]] ValidationResult validate(
    std::span<const std::byte> module,
    const ValidationOptions& options = {},
    InstructionSink sink = {}) noexcept;

}  // namespace spirv_validator

#endif
