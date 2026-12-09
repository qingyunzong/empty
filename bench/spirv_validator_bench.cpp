#include "spirv_validator/spirv_validator.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>

namespace {

using spirv_validator::Endianness;
using Words = std::vector<std::uint32_t>;
using Bytes = std::vector<std::byte>;

Words make_header(std::uint32_t bound) {
  return {spirv_validator::kSpirvMagic, 0x00010000u, 0u, bound, 0u};
}

Bytes encode(const Words& words) {
  Bytes bytes;
  bytes.reserve(words.size() * 4u);
  for (const std::uint32_t word : words) {
    for (std::uint32_t shift = 0u; shift < 32u; shift += 8u) {
      bytes.push_back(static_cast<std::byte>((word >> shift) & 0xffu));
    }
  }
  return bytes;
}

Bytes make_nop_module(std::size_t instruction_count) {
  Words words = make_header(1u);
  words.reserve(spirv_validator::kHeaderWordCount + instruction_count);
  for (std::size_t index = 0; index < instruction_count; ++index) {
    words.push_back(0x00010000u);  // OpNop: opcode 0, word count 1.
  }
  return encode(words);
}

Bytes make_ssa_module(std::size_t instruction_count) {
  Words words = make_header(
      static_cast<std::uint32_t>(instruction_count + 2u));
  words.reserve(spirv_validator::kHeaderWordCount + instruction_count * 3u);
  for (std::size_t index = 0; index < instruction_count; ++index) {
    words.push_back(0x00030001u);  // OpUndef: opcode 1, word count 3.
    words.push_back(1u);           // Result type.
    words.push_back(static_cast<std::uint32_t>(index + 2u));  // Result id.
  }
  return encode(words);
}

double benchmark(std::span<const std::byte> module,
                 std::size_t expected_instructions) {
  double best_seconds = 1.0e100;
  for (int repetition = 0; repetition < 3; ++repetition) {
    const auto start = std::chrono::steady_clock::now();
    const auto result = spirv_validator::validate(module);
    const auto end = std::chrono::steady_clock::now();

    if (!result.ok() || result.instruction_count != expected_instructions) {
      std::cerr << "benchmark validation failed: "
                << spirv_validator::to_string(result.diagnostic.code) << '\n';
      std::exit(2);
    }

    const std::chrono::duration<double> elapsed = end - start;
    if (elapsed.count() < best_seconds) {
      best_seconds = elapsed.count();
    }
  }
  return best_seconds;
}

bool report(std::string_view name, std::size_t instruction_count,
            double seconds) {
  const double rate = static_cast<double>(instruction_count) / seconds;
  std::cout << std::left << std::setw(30) << name << std::right
            << std::fixed << std::setprecision(3) << std::setw(10)
            << rate / 1.0e6 << " M instructions/s  (" << instruction_count
            << " instructions in " << seconds << " s)\n";
  return rate >= 1.0e6;
}

}  // namespace

int main() {
  constexpr std::size_t kInstructions = 2'000'000u;
  constexpr std::size_t kWarmupInstructions = 100'000u;

  const Bytes nops = make_nop_module(kInstructions);
  const Bytes ssa = make_ssa_module(kInstructions);

  (void)spirv_validator::validate(
      std::span<const std::byte>(make_nop_module(kWarmupInstructions)));
  (void)spirv_validator::validate(
      std::span<const std::byte>(make_ssa_module(kWarmupInstructions)));

  const double nop_seconds = benchmark(nops, kInstructions);
  const double ssa_seconds = benchmark(ssa, kInstructions);

  bool passed = report("OpNop streaming", kInstructions, nop_seconds);
  passed = report("OpUndef + SSA uniqueness", kInstructions, ssa_seconds) &&
           passed;
  if (!passed) {
    std::cerr << "throughput is below the required 1,000,000 instructions/s\n";
    return 1;
  }
  return 0;
}
