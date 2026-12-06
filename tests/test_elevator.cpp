#include <cstdint>
#include <random>
#include <vector>

#include "blkmq/elevator.hpp"
#include "test_framework.hpp"

using namespace blkmq;

namespace {

Request make_req(Op op, std::uint64_t sector, std::uint32_t len,
                 std::uint32_t seg = 1U, int tag = 0) {
  Request r;
  r.op = op;
  r.sector = sector;
  r.nr_sectors = len;
  r.segments = seg;
  r.tag = tag;
  r.state = ReqState::kElevator;
  return r;
}

}  // namespace

TF_TEST(elevator_back_merge) {
  Elevator e({/*max_sectors=*/256U, /*max_segments=*/16U});
  Request a = make_req(Op::kRead, 100U, 10U);
  Request b = make_req(Op::kRead, 110U, 5U);  // adjacent after a
  std::vector<Request*> absorbed;
  TF_CHECK(e.insert(&a, &absorbed) == InsertResult::kInserted);
  TF_CHECK(e.insert(&b, &absorbed) == InsertResult::kMerged);
  TF_REQUIRE(absorbed.size() == 1U && absorbed[0] == &b);
  TF_CHECK(b.state == ReqState::kMerged);
  auto remaining = e.drain();
  TF_REQUIRE(remaining.size() == 1U);
  TF_CHECK(remaining[0] == &a);
  TF_CHECK(a.sector == 100U && a.nr_sectors == 15U && a.segments == 2U);
}

TF_TEST(elevator_front_merge) {
  Elevator e({256U, 16U});
  Request a = make_req(Op::kWrite, 100U, 10U);
  Request b = make_req(Op::kWrite, 90U, 10U);  // directly before a
  std::vector<Request*> absorbed;
  e.insert(&a, &absorbed);
  TF_CHECK(e.insert(&b, &absorbed) == InsertResult::kMerged);
  auto remaining = e.drain();
  TF_REQUIRE(remaining.size() == 1U);
  TF_CHECK(remaining[0] == &b);       // lower-LBA request b is the survivor
  TF_CHECK(b.sector == 90U);          // start stays at the lowest LBA
  TF_CHECK(b.nr_sectors == 20U);
  TF_CHECK(absorbed.size() == 1U && absorbed[0] == &a);
}

TF_TEST(elevator_cascade_three_requests) {
  // Insert in reverse adjacency order: 20, then 10, then 0.
  Elevator e({256U, 16U});
  Request c = make_req(Op::kRead, 20U, 10U);
  Request b = make_req(Op::kRead, 10U, 10U);
  Request a = make_req(Op::kRead, 0U, 10U);
  std::vector<Request*> absorbed;
  e.insert(&c, &absorbed);
  e.insert(&b, &absorbed);
  e.insert(&a, &absorbed);
  auto remaining = e.drain();
  TF_REQUIRE(remaining.size() == 1U);
  TF_CHECK(remaining[0]->sector == 0U);
  TF_CHECK(remaining[0]->nr_sectors == 30U);  // full cascade 0..30
  TF_CHECK(absorbed.size() == 2U);
}

TF_TEST(elevator_direction_mismatch_no_merge) {
  Elevator e({256U, 16U});
  Request rd = make_req(Op::kRead, 0U, 10U);
  Request wr = make_req(Op::kWrite, 10U, 10U);
  std::vector<Request*> absorbed;
  e.insert(&rd, &absorbed);
  TF_CHECK(e.insert(&wr, &absorbed) == InsertResult::kInserted);
  TF_CHECK(e.size() == 2U);
}

TF_TEST(elevator_barriers_never_merge_and_split) {
  Elevator e({256U, 16U});
  Request a = make_req(Op::kWrite, 0U, 10U);
  Request flush = make_req(Op::kFlush, 10U, 0U);
  Request b = make_req(Op::kWrite, 10U, 10U);
  std::vector<Request*> absorbed;
  e.insert(&a, &absorbed);
  e.insert(&flush, &absorbed);
  // FLUSH between two adjacent writes forbids the cross-barrier merge.
  TF_CHECK(e.insert(&b, &absorbed) == InsertResult::kInserted);
  TF_CHECK(e.size() == 3U);
  TF_CHECK(e.has_barrier_at(10U));

  // FUA is also a barrier and cannot merge.
  Elevator e2({256U, 16U});
  Request fua = make_req(Op::kFuaWrite, 0U, 8U);
  Request w = make_req(Op::kWrite, 8U, 8U);
  std::vector<Request*> abs2;
  e2.insert(&fua, &abs2);
  TF_CHECK(e2.insert(&w, &abs2) == InsertResult::kInserted);
  TF_CHECK(e2.size() == 2U);
}

TF_TEST(elevator_respects_max_sectors_and_segments) {
  Elevator e({/*max_sectors=*/20U, /*max_segments=*/2U});
  Request a = make_req(Op::kRead, 0U, 12U, /*seg=*/1U);
  Request b = make_req(Op::kRead, 12U, 12U, 1U);  // would exceed max_sectors
  Request c = make_req(Op::kRead, 100U, 2U, 2U);
  Request d = make_req(Op::kRead, 102U, 2U, 1U);  // would exceed max_segments
  std::vector<Request*> absorbed;
  e.insert(&a, &absorbed);
  TF_CHECK(e.insert(&b, &absorbed) == InsertResult::kInserted);
  e.insert(&c, &absorbed);
  TF_CHECK(e.insert(&d, &absorbed) == InsertResult::kInserted);
  TF_CHECK(e.size() == 4U);

  // A legal merge under both limits still succeeds.
  Elevator e2({20U, 4U});
  Request x = make_req(Op::kRead, 0U, 10U, 1U);
  Request y = make_req(Op::kRead, 10U, 10U, 1U);
  std::vector<Request*> abs2;
  e2.insert(&x, &abs2);
  TF_CHECK(e2.insert(&y, &abs2) == InsertResult::kMerged);
}

TF_TEST(elevator_fuzz_conservation) {
  // Randomised out-of-order adjacent LBAs: total sectors and covered
  // boundaries must be 100% conserved regardless of merge outcomes.
  constexpr unsigned kBlocks = 200U;
  constexpr unsigned kPiece = 4U;
  constexpr unsigned kPiecesPerBlock = 2U;
  constexpr unsigned kTotal = kBlocks * kPiecesPerBlock;
  // Limits comfortably exceed the whole input so every legal adjacency merges
  // and the coverage bitmap must be a single perfectly tiled region.
  Elevator e({kTotal * kPiece, kTotal});
  std::mt19937 rng(12345U);
  const std::uint64_t input_sectors =
      static_cast<std::uint64_t>(kTotal) * kPiece;

  // Each piece owns a unique, contiguous LBA region; insertion order is
  // shuffled so merges happen in arbitrary front/back/cascade directions.
  std::vector<unsigned> order(kTotal);
  for (unsigned i = 0; i < kTotal; ++i) order[i] = i;
  for (unsigned i = kTotal - 1U; i > 0U; --i) {
    const unsigned j =
        static_cast<unsigned>(rng() % static_cast<std::mt19937::result_type>(
                                          i + 1U));
    std::swap(order[i], order[j]);
  }

  std::vector<Request> storage(kTotal);
  for (unsigned idx : order) {
    const std::uint64_t sector =
        static_cast<std::uint64_t>(idx) * kPiece;
    storage[idx] = make_req(Op::kRead, sector, kPiece, 1U);
    std::vector<Request*> absorbed;
    TF_CHECK(e.insert(&storage[idx], &absorbed) !=
             InsertResult::kRejected);
  }

  auto remaining = e.drain();
  TF_CHECK(e.total_sectors() == 0U);  // drained
  std::uint64_t output_sectors = 0U;
  for (const Request* r : remaining) {
    output_sectors += r->nr_sectors;
  }
  TF_CHECK(output_sectors == input_sectors);

  // Reconstruct coverage from surviving boundaries and verify every input
  // LBA interval is represented exactly once.
  std::vector<bool> bitmap(kTotal * kPiece, false);
  for (const Request* r : remaining) {
    for (std::uint32_t s = 0; s < r->nr_sectors; ++s) {
      const std::uint64_t lba = r->sector + s;
      TF_REQUIRE(lba < bitmap.size());
      TF_CHECK(!bitmap[static_cast<std::size_t>(lba)]);  // no double cover
      bitmap[static_cast<std::size_t>(lba)] = true;
    }
  }
  for (bool bit : bitmap) TF_CHECK(bit);
}

TF_TEST(elevator_capped_boundary_conservation) {
  // With a small max_sectors cap, contiguous input must split into requests
  // that each respect the cap while conserving every sector and boundary.
  constexpr unsigned kCap = 16U;
  constexpr unsigned kPieces = 24U;  // 24 * 4 = 96 sectors
  Elevator e({kCap, 256U});
  std::vector<Request> storage(kPieces);
  for (unsigned i = 0; i < kPieces; ++i) {
    storage[i] = make_req(Op::kWrite,
                          static_cast<std::uint64_t>(i) * 4U, 4U, 1U);
    std::vector<Request*> absorbed;
    e.insert(&storage[i], &absorbed);
  }
  auto remaining = e.drain();
  std::uint64_t total = 0U;
  std::uint64_t expected_start = 0U;
  for (const Request* r : remaining) {
    TF_CHECK(r->nr_sectors <= kCap);
    TF_CHECK(r->sector == expected_start);  // no gaps, no overlaps
    total += r->nr_sectors;
    expected_start = r->end_sector();
  }
  TF_CHECK(total == static_cast<std::uint64_t>(kPieces) * 4U);
  TF_CHECK(expected_start == static_cast<std::uint64_t>(kPieces) * 4U);
}
