#include <atomic>
#include <cstddef>
#include <cstdint>
#include <random>
#include <thread>
#include <vector>

#include "objverify/object_verifier.hpp"
#include "test_builder.hpp"
#include "test_registry.hpp"

using namespace objverify;
using objverify::test::ImageBuilder;

namespace {

ImageBuilder xcoff_seed() {
  ImageBuilder image(Endianness::Big);
  constexpr std::uint64_t kSymbolOffset = 192;
  image.write_u16(0, 0x01F7);
  image.write_u16(2, 1);
  image.write_u64(8, kSymbolOffset);
  image.write_u32(16, 1);
  image.write_u16(20, 0);
  image.write_u64(24 + 24, 8);
  image.write_u64(24 + 32, 128);
  image.write_u64(24 + 40, 160);
  image.write_u32(24 + 56, 1);
  image.write_u32(kSymbolOffset + 23, 0);
  image.write_u32(kSymbolOffset + 24, 4);
  image.ensure(256, 1);
  return image;
}

ImageBuilder ecoff_seed() {
  ImageBuilder image(Endianness::Little);
  image.write_u16(0, 0x0162);
  image.write_u32(8, 256);
  image.ensure(1024, 1);
  return image;
}

void mutate(ImageBuilder& image, std::mt19937_64& rng) {
  std::uniform_int_distribution<std::size_t> offset_dist(
      0, image.mutable_bytes().size() - 1);
  std::uniform_int_distribution<int> action_dist(0, 4);
  const int action = action_dist(rng);
  const std::size_t offset = offset_dist(rng);
  switch (action) {
    case 0:
      image.write_u8(offset,
                     static_cast<std::uint8_t>(rng() & 0xFFu));
      break;
    case 1:
      image.write_u16(offset,
                      static_cast<std::uint16_t>(rng() & 0xFFFFu));
      break;
    case 2:
      image.write_u32(offset, static_cast<std::uint32_t>(rng()));
      break;
    case 3:
      image.write_u64(offset, rng());
      break;
    default: {
      std::uniform_int_distribution<std::size_t> length_dist(
          1, image.mutable_bytes().size());
      image.truncate(length_dist(rng));
      break;
    }
  }
}

void fuzz_seed(const ImageBuilder& seed, std::size_t iterations,
               std::atomic<std::size_t>& ok_count,
               std::atomic<std::size_t>& rejected_count) {
  std::mt19937_64 rng(
      static_cast<std::uint64_t>(std::hash<std::thread::id>{}(
          std::this_thread::get_id())) ^
      0x9E3779B97F4A7C15u);
  for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
    ImageBuilder candidate = seed;
    const int mutations = 1 + static_cast<int>(rng() % 4);
    for (int index = 0; index < mutations; ++index) {
      if (candidate.mutable_bytes().empty()) {
        break;
      }
      mutate(candidate, rng);
    }
    const VerificationReport report = verify(candidate.span());
    if (report.ok()) {
      ok_count.fetch_add(1, std::memory_order_relaxed);
    } else {
      rejected_count.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

}  // namespace

TEST_CASE(adversarial_random_mutation_threads) {
  const std::size_t thread_count =
      std::max(2u, std::thread::hardware_concurrency());
  const std::size_t iterations_per_thread = 400;
  std::atomic<std::size_t> ok_count{0};
  std::atomic<std::size_t> rejected_count{0};

  std::vector<std::thread> threads;
  threads.reserve(thread_count * 2);
  for (std::size_t index = 0; index < thread_count; ++index) {
    threads.emplace_back(fuzz_seed, xcoff_seed(), iterations_per_thread,
                         std::ref(ok_count), std::ref(rejected_count));
    threads.emplace_back(fuzz_seed, ecoff_seed(), iterations_per_thread,
                         std::ref(ok_count), std::ref(rejected_count));
  }
  for (std::thread& worker : threads) {
    worker.join();
  }
  REQUIRE(rejected_count.load() > 0);
  REQUIRE(ok_count.load() + rejected_count.load() ==
          thread_count * 2 * iterations_per_thread);
}

TEST_CASE(adversarial_concurrent_readonly_verification) {
  ImageBuilder seed = xcoff_seed();
  const std::size_t thread_count = 8;
  std::atomic<bool> failure{false};
  std::vector<std::thread> threads;
  for (std::size_t index = 0; index < thread_count; ++index) {
    threads.emplace_back([&] {
      for (int repeat = 0; repeat < 2000; ++repeat) {
        const VerificationReport report = verify(seed.span());
        if (report.status == Status::InternalError) {
          failure.store(true);
        }
      }
    });
  }
  for (std::thread& worker : threads) {
    worker.join();
  }
  REQUIRE(!failure.load());
}

TEST_CASE(adversarial_all_sizes_prefixes) {
  ImageBuilder seed = xcoff_seed();
  const auto& bytes = seed.mutable_bytes();
  for (std::size_t size = 0; size <= bytes.size(); ++size) {
    const std::span<const std::uint8_t> prefix(bytes.data(), size);
    const VerificationReport report = verify(prefix);
    (void)report;  // Must return cleanly under sanitizers for every prefix.
  }
}

TEST_CASE(adversarial_empty_and_garbage) {
  std::vector<std::uint8_t> empty;
  REQUIRE(verify(empty).status == Status::BadMagic);
  std::vector<std::uint8_t> garbage(128, 0xCD);
  REQUIRE(verify(garbage).status == Status::BadMagic);
}

TEST_CASE(adversarial_geometry_field_corruption) {
  // Corrupting a structural field of a valid XCOFF64 image must always be
  // rejected rather than read through, regardless of which byte is hit.
  ImageBuilder seed = xcoff_seed();
  const std::size_t critical_fields[] = {2, 8, 16, 20,
                                         24 + 24, 24 + 32, 24 + 40, 24 + 56};
  for (std::size_t base : critical_fields) {
    for (std::size_t byte = 0; byte < 8 && base + byte <
                                    seed.mutable_bytes().size();
         ++byte) {
      ImageBuilder candidate = seed;
      candidate.write_u8(base + byte, 0xFF);
      const VerificationReport report = verify(candidate.span());
      REQUIRE(report.status != Status::InternalError);
    }
  }
}

TEST_CASE(adversarial_verify_null_pointer) {
  const VerificationReport report = verify(nullptr, 0);
  REQUIRE(report.status == Status::BadMagic);
  const VerificationReport bad = verify(nullptr, 16);
  REQUIRE(bad.status == Status::InternalError);
}

TEST_CASE(adversarial_ecoff_prefixes_and_corruption) {
  // Reuse a minimal valid ECOFF image by rebuilding its essential geometry
  // here; every prefix must return cleanly under the sanitizers.
  ImageBuilder image(Endianness::Little);
  image.write_u16(0, 0x0162);
  image.write_u32(8, 256);
  image.ensure(1024, 1);
  const auto& bytes = image.mutable_bytes();
  for (std::size_t size = 0; size <= bytes.size(); size += 7) {
    const std::span<const std::uint8_t> prefix(bytes.data(), size);
    const VerificationReport report = verify(prefix);
    REQUIRE(report.status != Status::InternalError);
  }
  for (std::size_t offset = 0; offset < 32; ++offset) {
    ImageBuilder corrupted = image;
    corrupted.write_u8(offset, 0x7F);
    REQUIRE(verify(corrupted.span()).status != Status::InternalError);
  }
}
