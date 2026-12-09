#include "spirv_validator/spirv_validator.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace spirv_validator {
struct InstructionFactory {
  static InstructionView make(const std::byte* module, std::size_t offset,
                              std::uint32_t first_word,
                              Endianness file_endianness) noexcept {
    const bool swap = (file_endianness == Endianness::little) !=
                      (std::endian::native == std::endian::little);
    return InstructionView(module, offset, first_word, swap,
                           file_endianness == Endianness::big);
  }
};

namespace {

constexpr std::uint32_t swap_bytes(std::uint32_t value) noexcept {
  return ((value & 0x000000ffu) << 24u) | ((value & 0x0000ff00u) << 8u) |
         ((value & 0x00ff0000u) >> 8u) | ((value & 0xff000000u) >> 24u);
}

constexpr bool host_is_little_endian() noexcept {
  return std::endian::native == std::endian::little;
}

template <Endianness FileEndianness>
std::uint32_t load_word(const std::byte* module,
                        std::size_t word_index) noexcept {
  std::uint32_t value = 0;
  const std::byte* source = module + word_index * sizeof(value);
  std::memcpy(&value, source, sizeof(value));
  if constexpr ((FileEndianness == Endianness::little) !=
                host_is_little_endian()) {
    value = swap_bytes(value);
  }
  return value;
}

std::uint32_t load_word_runtime(const std::byte* module,
                                std::size_t word_index,
                                bool swap) noexcept {
  std::uint32_t value = 0;
  const std::byte* source = module + word_index * sizeof(value);
  std::memcpy(&value, source, sizeof(value));
  return swap ? swap_bytes(value) : value;
}

constexpr bool is_supported_version(std::uint32_t version) noexcept {
  const std::uint32_t revision = version & 0x000000ffu;
  const std::uint32_t minor = (version >> 8u) & 0x000000ffu;
  const std::uint32_t major = (version >> 16u) & 0x000000ffu;
  const std::uint32_t reserved = version >> 24u;
  return reserved == 0u && major == 1u && minor <= 6u && revision == 0u;
}

Endianness detect_endianness(std::span<const std::byte> module,
                             bool& recognized) noexcept {
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(module.data());
  const std::uint32_t little_word =
      static_cast<std::uint32_t>(bytes[0]) |
      (static_cast<std::uint32_t>(bytes[1]) << 8u) |
      (static_cast<std::uint32_t>(bytes[2]) << 16u) |
      (static_cast<std::uint32_t>(bytes[3]) << 24u);
  if (little_word == kSpirvMagic) {
    recognized = true;
    return Endianness::little;
  }

  const std::uint32_t big_word =
      static_cast<std::uint32_t>(bytes[3]) |
      (static_cast<std::uint32_t>(bytes[2]) << 8u) |
      (static_cast<std::uint32_t>(bytes[1]) << 16u) |
      (static_cast<std::uint32_t>(bytes[0]) << 24u);
  recognized = big_word == kSpirvMagic;
  return Endianness::big;
}

enum class ResultLayout : std::uint8_t {
  none,
  result_only,
  type_and_result,
};

constexpr ResultLayout result_layout(std::uint16_t opcode) noexcept {
  if (opcode == 1u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 7u || opcode == 10u) {
    return ResultLayout::result_only;
  }
  if (opcode >= 16u && opcode <= 35u) {
    return ResultLayout::result_only;
  }
  if (opcode >= 37u && opcode <= 47u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 54u || opcode == 55u || opcode == 57u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 59u && opcode <= 61u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 65u && opcode <= 70u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 73u) {
    return ResultLayout::result_only;
  }
  if (opcode >= 77u && opcode <= 84u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 86u && opcode <= 98u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 100u && opcode <= 107u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 109u && opcode <= 124u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 126u && opcode <= 152u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 154u && opcode <= 191u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 194u && opcode <= 205u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 207u && opcode <= 215u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 227u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 229u && opcode <= 242u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 245u || opcode == 259u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 248u) {
    return ResultLayout::result_only;
  }
  if (opcode >= 261u && opcode <= 271u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 274u || opcode == 276u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 318u || opcode == 320u || opcode == 321u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 322u || opcode == 327u) {
    return ResultLayout::result_only;
  }
  if (opcode >= 323u && opcode <= 326u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 328u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 333u && opcode <= 366u) {
    return ResultLayout::type_and_result;
  }
  if (opcode >= 400u && opcode <= 403u) {
    return ResultLayout::type_and_result;
  }
  if (opcode == 5381u) {
    return ResultLayout::type_and_result;
  }
  return ResultLayout::none;
}

class IdSet {
 public:
  explicit IdSet(std::size_t candidate_hint) noexcept
      : candidate_hint_(candidate_hint) {}

  bool add(std::uint32_t id, bool& out_of_memory) noexcept {
    out_of_memory = false;
    if (slots_.empty() && !initialize()) {
      out_of_memory = true;
      return false;
    }
    if ((count_ + 1u) * 10u >= slots_.size() * 7u) {
      if (!grow()) {
        out_of_memory = true;
        return false;
      }
    }

    std::size_t slot = mix(id) & (slots_.size() - 1u);
    while (slots_[slot] != 0u) {
      if (slots_[slot] == id) {
        return false;
      }
      slot = (slot + 1u) & (slots_.size() - 1u);
    }
    slots_[slot] = id;
    ++count_;
    return true;
  }

 private:
  static constexpr std::uint32_t mix(std::uint32_t value) noexcept {
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    value ^= value >> 16u;
    return value;
  }

  std::size_t initial_capacity() const noexcept {
    constexpr std::size_t kMaximumInitialSlots = std::size_t{1} << 16u;
    const std::size_t target =
        std::min(candidate_hint_, kMaximumInitialSlots / 2u);
    std::size_t capacity = 16u;
    while (capacity < target * 2u && capacity < kMaximumInitialSlots) {
      capacity *= 2u;
    }
    return capacity;
  }

  bool initialize() noexcept {
    try {
      slots_.assign(initial_capacity(), 0u);
      return true;
    } catch (...) {
      return false;
    }
  }

  bool grow() noexcept {
    try {
      std::vector<std::uint32_t> replacement(slots_.size() * 2u, 0u);
      const std::size_t mask = replacement.size() - 1u;
      for (const std::uint32_t id : slots_) {
        if (id == 0u) {
          continue;
        }
        std::size_t slot = mix(id) & mask;
        while (replacement[slot] != 0u) {
          slot = (slot + 1u) & mask;
        }
        replacement[slot] = id;
      }
      slots_.swap(replacement);
      return true;
    } catch (...) {
      return false;
    }
  }

  std::size_t candidate_hint_ = 0;
  std::size_t count_ = 0;
  std::vector<std::uint32_t> slots_;
};

struct StringCheck {
  ErrorCode code = ErrorCode::ok;
  std::uint32_t operand_index = 0;
};

StringCheck check_literal_string(const InstructionView& instruction,
                                 std::uint32_t start_operand,
                                 const ValidationOptions& options) noexcept {
  if (start_operand >= instruction.operand_count()) {
    return {ErrorCode::missing_operand, start_operand};
  }

  std::uint32_t continuation_count = 0;
  std::uint8_t next_min = 0x80u;
  std::uint8_t next_max = 0xbfu;

  for (std::uint32_t operand_index = start_operand;
       operand_index < instruction.operand_count(); ++operand_index) {
    const std::uint32_t value = instruction.operand(operand_index);
    for (std::uint32_t shift = 0u; shift < 32u; shift += 8u) {
      const std::uint8_t byte =
          static_cast<std::uint8_t>((value >> shift) & 0xffu);
      if (byte == 0u) {
        if ((continuation_count != 0u) && options.validate_utf8) {
          return {ErrorCode::invalid_utf8, operand_index};
        }
        if (options.validate_string_terminators && shift != 24u &&
            (value >> (shift + 8u)) != 0u) {
          return {ErrorCode::string_nonzero_padding, operand_index};
        }
        return {};
      }

      if (!options.validate_utf8) {
        continue;
      }

      if (continuation_count == 0u) {
        if (byte <= 0x7fu) {
          continue;
        }
        if (byte >= 0xc2u && byte <= 0xdfu) {
          continuation_count = 1u;
        } else if (byte == 0xe0u) {
          continuation_count = 2u;
          next_min = 0xa0u;
        } else if ((byte >= 0xe1u && byte <= 0xecu) || byte == 0xeeu ||
                   byte == 0xefu) {
          continuation_count = 2u;
        } else if (byte == 0xedu) {
          continuation_count = 2u;
          next_max = 0x9fu;
        } else if (byte == 0xf0u) {
          continuation_count = 3u;
          next_min = 0x90u;
        } else if (byte >= 0xf1u && byte <= 0xf3u) {
          continuation_count = 3u;
        } else if (byte == 0xf4u) {
          continuation_count = 3u;
          next_max = 0x8fu;
        } else {
          return {ErrorCode::invalid_utf8, operand_index};
        }
      } else {
        if (byte < next_min || byte > next_max) {
          return {ErrorCode::invalid_utf8, operand_index};
        }
        --continuation_count;
        next_min = 0x80u;
        next_max = 0xbfu;
      }
    }
  }

  if (options.validate_utf8 && continuation_count != 0u) {
    return {ErrorCode::invalid_utf8,
            instruction.operand_count() == 0u
                ? 0u
                : instruction.operand_count() - 1u};
  }
  return options.validate_string_terminators
             ? StringCheck{ErrorCode::string_missing_terminator, start_operand}
             : StringCheck{};
}

struct StringSpec {
  bool present = false;
  std::uint32_t start_operand = 0;
};

StringSpec find_string_spec(const InstructionView& instruction) noexcept {
  switch (instruction.opcode()) {
    case 2u:   // OpSourceContinued
    case 4u:   // OpSourceExtension
    case 9u:   // OpExtension
    case 330u: // OpModuleProcessed
      return {true, 0u};
    case 3u:  // OpSource: Source is present only after the optional File ID.
      return instruction.operand_count() >= 4u ? StringSpec{true, 3u}
                                               : StringSpec{};
    case 5u:  // OpName
      return {true, 1u};
    case 6u:  // OpMemberName
      return {true, 2u};
    case 7u:  // OpString
    case 10u: // OpExtInstImport
      return {true, 1u};
    case 28u: // OpTypeOpaque (result id followed by the type name)
      return {true, 1u};
    case 13u: // OpEntryPoint
      return {true, 2u};
    case 71u: // OpDecorate (LinkageAttributes is the string-bearing decoration)
      return instruction.operand_count() >= 2u &&
                     instruction.operand(1u) == 41u
                 ? StringSpec{true, 2u}
                 : StringSpec{};
    case 72u: // OpMemberDecorate
      return instruction.operand_count() >= 3u &&
                     instruction.operand(2u) == 41u
                 ? StringSpec{true, 3u}
                 : StringSpec{};
    case 5632u: // OpDecorateStringGOOGLE
      return {true, 2u};
    case 5633u: // OpMemberDecorateStringGOOGLE
      return {true, 3u};
    default:
      return {};
  }
}

ValidationResult failure(const Header& header, ErrorCode code,
                         std::size_t word_offset, std::uint32_t opcode = 0u,
                         std::uint32_t id = 0u,
                         std::uint32_t operand_index = 0u,
                         std::size_t instruction_count = 0u,
                         std::size_t word_count = 0u) noexcept {
  ValidationResult result;
  result.header = header;
  result.diagnostic = {code, word_offset, opcode, id, operand_index};
  result.instruction_count = instruction_count;
  result.word_count = word_count;
  return result;
}

template <Endianness FileEndianness>
ValidationResult validate_impl(std::span<const std::byte> module,
                               const ValidationOptions& options,
                               InstructionSink sink) noexcept {
  ValidationResult result;
  result.word_count = module.size() / sizeof(std::uint32_t);

  Header header;
  header.endianness = FileEndianness;
  result.header = header;

  if (module.size() < kHeaderWordCount * sizeof(std::uint32_t)) {
    return failure(header, ErrorCode::input_too_short, 0u);
  }

  const std::size_t total_words = module.size() / sizeof(std::uint32_t);
  header.version = load_word<FileEndianness>(module.data(), 1u);
  header.generator = load_word<FileEndianness>(module.data(), 2u);
  header.bound = load_word<FileEndianness>(module.data(), 3u);
  header.schema = load_word<FileEndianness>(module.data(), 4u);
  result.header = header;

  if (options.validate_version && !is_supported_version(header.version)) {
    return failure(header, ErrorCode::unsupported_version, 1u);
  }
  if (options.validate_schema && header.schema != 0u) {
    return failure(header, ErrorCode::invalid_schema, 4u);
  }
  if (header.bound == 0u) {
    return failure(header, ErrorCode::invalid_bound, 3u);
  }

  IdSet ids(total_words - kHeaderWordCount);
  std::size_t cursor = kHeaderWordCount;
  std::size_t instruction_count = 0u;

  while (cursor < total_words) {
    const std::uint32_t first_word =
        load_word<FileEndianness>(module.data(), cursor);
    const std::uint16_t opcode = static_cast<std::uint16_t>(first_word & 0xffffu);
    const std::uint32_t word_count = first_word >> 16u;

    if (word_count == 0u) {
      return failure(header, ErrorCode::zero_word_count, cursor, opcode, 0u,
                     0u, instruction_count, total_words);
    }
    if (word_count > total_words - cursor) {
      return failure(header, ErrorCode::instruction_out_of_bounds, cursor,
                     opcode, 0u, 0u, instruction_count, total_words);
    }

    const InstructionView instruction =
        InstructionFactory::make(module.data(), cursor, first_word,
                                 FileEndianness);
    const ResultLayout layout = result_layout(opcode);
    const std::uint32_t result_operand =
        layout == ResultLayout::type_and_result ? 1u : 0u;
    const std::uint32_t required_operands =
        layout == ResultLayout::none ? 0u : result_operand + 1u;

    if (layout != ResultLayout::none &&
        instruction.operand_count() < required_operands) {
      return failure(header, ErrorCode::missing_operand, cursor, opcode, 0u,
                     result_operand, instruction_count, total_words);
    }

    if (layout != ResultLayout::none) {
      const std::uint32_t result_id = instruction.operand(result_operand);
      if (result_id == 0u) {
        return failure(header, ErrorCode::result_id_zero, cursor, opcode,
                       result_id, result_operand, instruction_count,
                       total_words);
      }
      if (options.check_result_id_bounds) {
        if (result_id >= header.bound) {
          return failure(header, ErrorCode::result_id_out_of_bounds, cursor,
                         opcode, result_id, result_operand, instruction_count,
                         total_words);
        }
      }
      if (options.require_unique_result_ids) {
        bool out_of_memory = false;
        if (!ids.add(result_id, out_of_memory)) {
          if (out_of_memory) {
            return failure(header, ErrorCode::out_of_memory, cursor, opcode,
                           result_id, result_operand, instruction_count,
                           total_words);
          }
          return failure(header, ErrorCode::duplicate_result_id, cursor, opcode,
                         result_id, result_operand, instruction_count,
                         total_words);
        }
      }
    }

    const StringSpec string_spec = find_string_spec(instruction);
    if (string_spec.present &&
        (options.validate_string_terminators || options.validate_utf8)) {
      const StringCheck string_check = check_literal_string(
          instruction, string_spec.start_operand, options);
      if (string_check.code != ErrorCode::ok) {
        return failure(header, string_check.code, cursor, opcode, 0u,
                       string_check.operand_index, instruction_count,
                       total_words);
      }
    }

    ++instruction_count;
    bool keep_going = true;
    if (sink) {
      try {
        keep_going = sink.callback(sink.context, instruction);
      } catch (...) {
        keep_going = false;
      }
    }
    if (!keep_going) {
      return failure(header, ErrorCode::visitor_aborted, cursor, opcode, 0u,
                     0u, instruction_count, total_words);
    }
    cursor += word_count;
  }

  result.diagnostic.code = ErrorCode::ok;
  result.instruction_count = instruction_count;
  result.word_count = total_words;
  return result;
}

}  // namespace

std::uint32_t InstructionView::word(std::uint32_t index) const noexcept {
  if (module_ == nullptr || index >= word_count()) {
    return 0u;
  }
  return load_word_runtime(module_, word_offset_ + index, swap_);
}

std::span<const std::byte> InstructionView::raw_bytes() const noexcept {
  if (module_ == nullptr || word_count() == 0u) {
    return {};
  }
  return {module_ + word_offset_ * sizeof(std::uint32_t),
          static_cast<std::size_t>(word_count()) * sizeof(std::uint32_t)};
}

std::string_view to_string(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::ok:
      return "ok";
    case ErrorCode::input_too_short:
      return "input is shorter than the five-word SPIR-V header";
    case ErrorCode::input_size_not_word_aligned:
      return "input size is not a multiple of four bytes";
    case ErrorCode::bad_magic:
      return "missing SPIR-V magic in either byte order";
    case ErrorCode::unsupported_version:
      return "unsupported SPIR-V version";
    case ErrorCode::invalid_schema:
      return "non-zero SPIR-V schema word";
    case ErrorCode::invalid_bound:
      return "SPIR-V bound is zero";
    case ErrorCode::zero_word_count:
      return "instruction declares a zero word count";
    case ErrorCode::instruction_out_of_bounds:
      return "instruction extends past the end of the module";
    case ErrorCode::missing_operand:
      return "instruction is too short for its required operands";
    case ErrorCode::result_id_zero:
      return "result id is zero";
    case ErrorCode::result_id_out_of_bounds:
      return "result id is not below the module bound";
    case ErrorCode::duplicate_result_id:
      return "result id is defined more than once";
    case ErrorCode::string_missing_terminator:
      return "literal string has no zero terminator";
    case ErrorCode::invalid_utf8:
      return "literal string is not valid UTF-8";
    case ErrorCode::string_nonzero_padding:
      return "bytes after a literal string terminator are non-zero";
    case ErrorCode::visitor_aborted:
      return "instruction visitor requested early termination";
    case ErrorCode::out_of_memory:
      return "validation bookkeeping could not be allocated";
  }
  return "unknown validation error";
}

std::string_view to_string(Endianness endianness) noexcept {
  return endianness == Endianness::little ? "little" : "big";
}

ValidationResult validate(std::span<const std::byte> module,
                          const ValidationOptions& options,
                          InstructionSink sink) noexcept {
  Header header;
  if (module.size() < kHeaderWordCount * sizeof(std::uint32_t)) {
    return failure(header, ErrorCode::input_too_short, 0u);
  }
  if (module.size() % sizeof(std::uint32_t) != 0u) {
    return failure(header, ErrorCode::input_size_not_word_aligned,
                   module.size() / sizeof(std::uint32_t));
  }

  bool recognized = false;
  const Endianness endianness = detect_endianness(module, recognized);
  if (!recognized) {
    return failure(header, ErrorCode::bad_magic, 0u);
  }

  if (endianness == Endianness::little) {
    return validate_impl<Endianness::little>(module, options, sink);
  }
  return validate_impl<Endianness::big>(module, options, sink);
}

}  // namespace spirv_validator
