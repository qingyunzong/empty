#include "fwimg/fwimg.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint64_t kImageBytes = 50ull * 1024ull * 1024ull;
constexpr double kLimitMilliseconds = 10.0;

std::vector<std::byte> make_50_mib_image() {
  constexpr std::uint64_t kOverhead =
      fwimg::kHeaderSize + fwimg::kPartitionEntrySize + 32 + 32 + 64;

  // Build the exact same layout as tests/image_builder.hpp without making the
  // benchmark depend on test support code.
  const std::uint64_t data_size = kImageBytes - kOverhead;
  std::vector<std::byte> bytes(kImageBytes, std::byte{0});

  const std::uint64_t table_offset = fwimg::kHeaderSize;
  const std::uint64_t table_size = fwimg::kPartitionEntrySize;
  const std::uint64_t data_offset = table_offset + table_size;
  const std::uint64_t hash_offset = data_offset + data_size;
  const std::uint64_t global_hash_offset = hash_offset + 32;
  const std::uint64_t signature_offset = global_hash_offset + 32;

  std::copy(fwimg::kMagic.begin(), fwimg::kMagic.end(), bytes.begin());
  fwimg::detail::store_u16(bytes.data() + fwimg::header::kFormatVersion,
                           fwimg::kFormatVersion);
  fwimg::detail::store_u16(bytes.data() + fwimg::header::kHeaderSize,
                           fwimg::kHeaderSize);
  fwimg::detail::store_u32(
      bytes.data() + fwimg::header::kFlags,
      fwimg::kFlagRollbackAllowed | fwimg::kFlagSigned);
  fwimg::detail::store_u64(bytes.data() + fwimg::header::kTotalSize,
                           kImageBytes);
  fwimg::detail::store_u32(bytes.data() + fwimg::header::kPartitionCount, 1);
  fwimg::detail::store_u32(
      bytes.data() + fwimg::header::kPartitionEntrySize,
      fwimg::kPartitionEntrySize);
  fwimg::detail::store_u64(
      bytes.data() + fwimg::header::kPartitionTableOffset, table_offset);
  fwimg::detail::store_u64(bytes.data() + fwimg::header::kPartitionTableSize,
                           table_size);
  fwimg::detail::store_u64(bytes.data() + fwimg::header::kHashRegionOffset,
                           global_hash_offset);
  fwimg::detail::store_u64(bytes.data() + fwimg::header::kHashRegionSize, 32);
  fwimg::detail::store_u64(bytes.data() + fwimg::header::kGeneration, 9);
  fwimg::detail::store_u64(bytes.data() + fwimg::header::kMinimumVersion, 7);
  fwimg::detail::store_u64(bytes.data() + fwimg::header::kSignatureOffset,
                           signature_offset);
  fwimg::detail::store_u64(bytes.data() + fwimg::header::kSignatureSize, 64);

  const std::uint64_t entry = table_offset;
  fwimg::detail::store_u32(bytes.data() + entry + fwimg::partition::kId, 1);
  fwimg::detail::store_u32(
      bytes.data() + entry + fwimg::partition::kFlags,
      fwimg::kPartitionFlagReadOnly | fwimg::kPartitionFlagSigned);
  fwimg::detail::store_u64(bytes.data() + entry + fwimg::partition::kOffset,
                           data_offset);
  fwimg::detail::store_u64(bytes.data() + entry + fwimg::partition::kSize,
                           data_size);
  fwimg::detail::store_u64(
      bytes.data() + entry + fwimg::partition::kHashOffset, hash_offset);
  fwimg::detail::store_u64(bytes.data() + entry + fwimg::partition::kHashSize,
                           32);
  fwimg::detail::store_u32(bytes.data() + entry + fwimg::partition::kVersion,
                           9);

  fwimg::detail::store_u32(bytes.data() + fwimg::header::kHeaderCrc32c, 0);
  const auto header =
      std::span<const std::byte>(bytes.data(), fwimg::kHeaderSize);
  fwimg::detail::store_u32(bytes.data() + fwimg::header::kHeaderCrc32c,
                           fwimg::crc32c(header));
  return bytes;
}

double run_once(const std::vector<std::byte>& image, std::size_t chunk_size) {
  fwimg::Parser parser;
  const auto start = std::chrono::steady_clock::now();
  for (std::size_t position = 0; position < image.size();) {
    const std::size_t take = std::min(chunk_size, image.size() - position);
    const fwimg::FeedStatus status = parser.feed(
        std::span<const std::byte>(image).subspan(position, take));
    if (status == fwimg::FeedStatus::error) {
      std::fprintf(stderr, "benchmark image rejected: %.*s at %llu\n",
                   static_cast<int>(parser.error().message().size()),
                   parser.error().message().data(),
                   static_cast<unsigned long long>(parser.error().offset));
      std::exit(2);
    }
    position += take;
  }
  parser.finish();
  const auto end = std::chrono::steady_clock::now();
  if (parser.status() != fwimg::FeedStatus::complete ||
      !parser.result().ok() ||
      parser.bytes_consumed() != image.size()) {
    std::fprintf(stderr, "benchmark image did not complete\n");
    std::exit(2);
  }
  return std::chrono::duration<double, std::milli>(end - start).count();
}

bool benchmark(const std::vector<std::byte>& image, std::size_t chunk_size,
               std::string_view label) {
  for (int i = 0; i < 3; ++i) {
    run_once(image, chunk_size);
  }

  constexpr int kIterations = 20;
  double total_ms = 0.0;
  for (int i = 0; i < kIterations; ++i) {
    total_ms += run_once(image, chunk_size);
  }
  const double average_ms = total_ms / kIterations;
  const double mib_per_second =
      (static_cast<double>(image.size()) / (1024.0 * 1024.0)) /
      (average_ms / 1000.0);
  std::printf("%-12.*s chunk=%8zu avg=%8.3f ms  %8.1f MiB/s\n",
              static_cast<int>(label.size()), label.data(), chunk_size,
              average_ms, mib_per_second);
  return average_ms < kLimitMilliseconds;
}

}  // namespace

int main(int argc, char** argv) {
  const bool check = argc > 1 && std::string_view(argv[1]) == "--check";
  std::vector<std::byte> image = make_50_mib_image();
  std::printf("image size: %.3f MiB\n",
              static_cast<double>(image.size()) / (1024.0 * 1024.0));

  bool ok = true;
  ok = benchmark(image, 50ull * 1024ull * 1024ull, "whole") && ok;
  ok = benchmark(image, 64ull * 1024ull, "64 KiB") && ok;
  ok = benchmark(image, 4ull * 1024ull, "4 KiB") && ok;
  ok = benchmark(image, 512ull, "512 B") && ok;

  if (check && !ok) {
    std::fprintf(stderr, "50 MiB parse latency exceeded %.1f ms\n",
                 kLimitMilliseconds);
    return 1;
  }
  return 0;
}
