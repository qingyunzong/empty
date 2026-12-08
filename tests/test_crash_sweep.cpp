// Exhaustive crash-injection verification for the atomic WriteBatch WAL.
//
// For every possible torn-prefix length and every single-bit flip position
// (plus all 256 masks at block-sampled bytes, whole-block overwrites and
// randomized chaos), recovery must satisfy the zero-half-batch invariant:
//   * exactly a prefix of the original batches is replayed (whole batches);
//   * the recovered KV state equals applying that prefix to a reference store;
//   * the log media is truncated precisely to the start of the first bad
//     record = the last intact batch boundary.

#include "atomwal/atomwal.hpp"
#include "mini_test.hpp"
#include "synth.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace atomwal;
using atomwal::test::RecordingSink;
using atomwal::test::TeeSink;

namespace {

constexpr std::size_t kPhysicalBlockSize = 128;

struct Fixture {
  std::vector<WriteBatch> batches = atomwal::test::make_block_spanning_fixture();
  std::vector<std::uint64_t> starts;
  std::vector<std::uint64_t> ends;
  std::vector<std::uint8_t> good_image;
  std::uint64_t total = 0;

  Fixture() {
    atomwal::test::record_offsets(batches, starts, ends);
    MemoryStorage media;
    WalWriter writer(media, 1, /*sync_each_batch=*/false);
    for (const WriteBatch& batch : batches) {
      Status status = writer.append_batch(batch);
      if (!status.ok()) {
        std::fprintf(stderr, "fixture write failed: %s\n",
                     wal_error_message(status.code).data());
        std::abort();
      }
    }
    good_image = media.image();
    total = static_cast<std::uint64_t>(good_image.size());
    AW_CHECK_EQ(total, ends.back());
  }
};

long long g_injection_cases = 0;

// Run recovery on `image` and assert the precise prefix contract.
void assert_prefix_contract(const std::vector<std::uint8_t>& image, const Fixture& fx,
                            std::size_t expected_k, bool expect_corruption,
                            std::uint64_t boundary) {
  ++g_injection_cases;
  MemoryStorage media(image);
  RecordingSink recorder;
  KvStore store;
  TeeSink tee{&recorder, &store};

  RecoveryReport report = recover_log(media, tee);
  AW_CHECK(report.io_status.ok());
  if (!report.io_status.ok()) {
    std::fprintf(stderr, "  io error: %s\n", report.io_status.message.c_str());
  }

  AW_CHECK_EQ(recorder.batches.size(), expected_k);
  AW_CHECK_EQ(report.batches_replayed, static_cast<std::uint64_t>(expected_k));
  for (std::size_t i = 0; i < expected_k; ++i) {
    AW_CHECK_EQ(recorder.batches[i].batch_id, static_cast<std::uint64_t>(i + 1));
    AW_CHECK_EQ(recorder.batches[i].entry_count, fx.batches[i].entry_count());
  }

  // End-to-end oracle: the state machine must contain exactly the committed
  // prefix, with no entry from the damaged batch leaking.
  const auto expected_state = atomwal::test::oracle_prefix(fx.batches, expected_k);
  AW_CHECK(store.snapshot() == expected_state);

  // The media after recovery is exactly at the last good boundary.
  AW_CHECK_EQ(media.size(), boundary);
  AW_CHECK_EQ(report.last_good_offset, boundary);

  if (expect_corruption) {
    AW_CHECK(report.corruption_detected);
    AW_CHECK(!report.clean_eof);
    AW_CHECK(report.truncated);
    AW_CHECK_EQ(report.bad_record_offset, boundary);
    AW_CHECK_EQ(report.truncated_bytes,
                static_cast<std::uint64_t>(image.size()) - boundary);
  } else {
    AW_CHECK(!report.corruption_detected);
    AW_CHECK(report.clean_eof);
    AW_CHECK(!report.truncated);
  }
}

std::size_t complete_prefix_count(const Fixture& fx, std::size_t p) {
  std::size_t k = 0;
  while (k < fx.batches.size() && fx.ends[k] <= p) {
    ++k;
  }
  return k;
}

void sweep_torn_prefixes(const Fixture& fx) {
  for (std::size_t p = 0; p <= fx.good_image.size(); ++p) {
    const std::size_t expected_k = complete_prefix_count(fx, p);
    std::uint64_t boundary;
    bool at_boundary;
    if (expected_k == fx.batches.size()) {
      boundary = fx.total;
      at_boundary = (static_cast<std::uint64_t>(p) == fx.total);
    } else {
      boundary = fx.starts[expected_k];
      at_boundary = (static_cast<std::uint64_t>(p) == boundary);
    }
    std::vector<std::uint8_t> torn = fault::torn_prefix(fx.good_image, p);
    assert_prefix_contract(torn, fx, expected_k, !at_boundary, boundary);
  }
}

void sweep_single_bit_flips(const Fixture& fx) {
  for (std::size_t offset = 0; offset < fx.good_image.size(); ++offset) {
    const std::size_t record =
        fault::record_index_at(offset, fx.starts, fx.ends);
    AW_CHECK(record < fx.batches.size());
    for (int bit = 0; bit < 8; ++bit) {
      const std::uint8_t mask = static_cast<std::uint8_t>(1u << bit);
      std::vector<std::uint8_t> corrupted = fx.good_image;
      fault::xor_byte(corrupted, offset, mask);
      // Any single-bit mutation inside record `record` is detected by the
      // segment CRC / header validation, so rollback lands at starts[record].
      assert_prefix_contract(corrupted, fx, record, /*corruption=*/true,
                             fx.starts[record]);
    }
  }
}

void sweep_all_masks_at_block_samples(const Fixture& fx) {
  const std::size_t block_count =
      (fx.good_image.size() + kPhysicalBlockSize - 1) / kPhysicalBlockSize;
  for (std::size_t block = 0; block < block_count; ++block) {
    const std::size_t block_start = block * kPhysicalBlockSize;
    const std::size_t offset =
        std::min(block_start + 64, fx.good_image.size() - 1);
    const std::size_t record = fault::record_index_at(offset, fx.starts, fx.ends);
    AW_CHECK(record < fx.batches.size());
    for (unsigned mask = 1; mask <= 0xFF; ++mask) {
      std::vector<std::uint8_t> corrupted = fx.good_image;
      fault::xor_byte(corrupted, offset, static_cast<std::uint8_t>(mask));
      // Single-byte arbitrary corruption is a burst <= 8 bits, which a
      // 32-bit CRC detects in every segment.
      assert_prefix_contract(corrupted, fx, record, true, fx.starts[record]);
    }
  }
}

void sweep_whole_block_overwrites(const Fixture& fx) {
  const std::size_t block_count =
      (fx.good_image.size() + kPhysicalBlockSize - 1) / kPhysicalBlockSize;
  const std::uint8_t fills[] = {0x00, 0xFF, 0xAA, 0x55, 0x13, 0xEC};
  for (std::size_t block = 0; block < block_count; ++block) {
    const std::size_t first_offset = block * kPhysicalBlockSize;
    const std::size_t record =
        fault::record_index_at(first_offset, fx.starts, fx.ends);
    AW_CHECK(record < fx.batches.size());
    for (std::uint8_t fill : fills) {
      std::vector<std::uint8_t> corrupted = fx.good_image;
      fault::overwrite_block(corrupted, block, kPhysicalBlockSize, fill);
      assert_prefix_contract(corrupted, fx, record, true, fx.starts[record]);
    }
  }
}

void sweep_randomized_chaos(const Fixture& fx) {
  std::uint64_t rng = 0x123456789ABCDEF0ull;
  auto next = [&]() -> std::uint64_t {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
  };
  const std::size_t block_count =
      (fx.good_image.size() + kPhysicalBlockSize - 1) / kPhysicalBlockSize;

  for (int iteration = 0; iteration < 4000; ++iteration) {
    std::vector<std::uint8_t> image = fx.good_image;
    const int kind = static_cast<int>(next() % 3);
    std::size_t expected_k = 0;
    std::uint64_t boundary = 0;
    bool expect_corruption = true;

    if (kind == 0) {
      // Random single-bit flip at a random offset.
      const std::size_t offset = static_cast<std::size_t>(next() % fx.good_image.size());
      const std::uint8_t mask = static_cast<std::uint8_t>(1u << (next() % 8));
      fault::xor_byte(image, offset, mask);
      const std::size_t record = fault::record_index_at(offset, fx.starts, fx.ends);
      expected_k = record;
      boundary = fx.starts[record];
    } else if (kind == 1) {
      // Random torn prefix.
      const std::size_t p = static_cast<std::size_t>(next() % (fx.good_image.size() + 1));
      image = fault::torn_prefix(fx.good_image, p);
      expected_k = complete_prefix_count(fx, p);
      if (expected_k == fx.batches.size()) {
        boundary = fx.total;
        expect_corruption = (static_cast<std::uint64_t>(p) != fx.total);
      } else {
        boundary = fx.starts[expected_k];
        expect_corruption = (static_cast<std::uint64_t>(p) != boundary);
      }
    } else {
      // Random whole-block rewrite with a random fill.
      const std::size_t block = static_cast<std::size_t>(next() % block_count);
      const std::uint8_t fill = static_cast<std::uint8_t>(next() & 0xFFu);
      fault::overwrite_block(image, block, kPhysicalBlockSize, fill);
      const std::size_t record =
          fault::record_index_at(block * kPhysicalBlockSize, fx.starts, fx.ends);
      expected_k = record;
      boundary = fx.starts[record];
    }
    assert_prefix_contract(image, fx, expected_k, expect_corruption, boundary);
  }
}

void test_crash_point_storage_integration(const Fixture& fx) {
  // Drive the real WalWriter through CrashPointStorage at every ~137-byte
  // stride inside batch 3's record and around its boundaries.
  for (std::uint64_t crash_at = fx.starts[2]; crash_at < fx.ends[2]; crash_at += 137) {
    fault::CrashPointStorage crash_media(crash_at);
    WalWriter writer(crash_media, 1, /*sync_each_batch=*/false);
    for (std::size_t i = 0; i < fx.batches.size(); ++i) {
      Status status = writer.append_batch(fx.batches[i]);
      if (i < 2) {
        AW_CHECK(status.ok());
      } else {
        // The crash is injected while writing record index 2 (or later never
        // reached because the writer stops at the injected failure).
        AW_CHECK(!status.ok());
        AW_CHECK_EQ(static_cast<int>(status.code),
                    static_cast<int>(WalError::CrashInjected));
        break;
      }
    }
    AW_CHECK(crash_media.crashed());
    // A crash exactly at starts[2] persists zero bytes of record 2: the media
    // is already at a clean boundary and recovery reports a clean EOF.
    const bool zero_byte_tear = (crash_at == fx.starts[2]);
    assert_prefix_contract(crash_media.media().image(), fx, /*expected_k=*/2,
                           /*expect_corruption=*/!zero_byte_tear, fx.starts[2]);
  }

  // Crash exactly at the boundary before record 2: records 0..1 are complete.
  fault::CrashPointStorage boundary_crash(fx.starts[2]);
  WalWriter boundary_writer(boundary_crash, 1, false);
  AW_CHECK(boundary_writer.append_batch(fx.batches[0]).ok());
  AW_CHECK(boundary_writer.append_batch(fx.batches[1]).ok());
  Status third = boundary_writer.append_batch(fx.batches[2]);
  AW_CHECK(!third.ok());
  // No byte of record 2 reached media: the log is exactly at the last good
  // boundary, so recovery is clean and replays the two intact batches.
  assert_prefix_contract(boundary_crash.media().image(), fx, 2, false, fx.starts[2]);
}

}  // namespace

int main() {
  Fixture fx;
  std::printf("crash sweep fixture: %zu batches, %llu log bytes, %zu physical blocks\n",
              fx.batches.size(), static_cast<unsigned long long>(fx.total),
              (fx.good_image.size() + kPhysicalBlockSize - 1) / kPhysicalBlockSize);

  sweep_torn_prefixes(fx);
  std::printf("  torn-prefix sweep done (%lld cases cumulative)\n", g_injection_cases);
  sweep_single_bit_flips(fx);
  std::printf("  single-bit flip sweep done (%lld cases cumulative)\n", g_injection_cases);
  sweep_all_masks_at_block_samples(fx);
  std::printf("  all-mask block-sample sweep done (%lld cases cumulative)\n",
              g_injection_cases);
  sweep_whole_block_overwrites(fx);
  std::printf("  block-overwrite sweep done (%lld cases cumulative)\n", g_injection_cases);
  sweep_randomized_chaos(fx);
  std::printf("  randomized chaos done (%lld cases cumulative)\n", g_injection_cases);
  test_crash_point_storage_integration(fx);
  std::printf("  crash-point integration done (%lld cases total)\n", g_injection_cases);

  if (atomwal::test::failure_count() == 0) {
    std::printf("CRASH_INJECTION_RESULT: %lld injection cases, ZERO_HALF_BATCH_LEAK\n",
                g_injection_cases);
  }
  return atomwal::test::finish_suite("test_crash_sweep");
}
