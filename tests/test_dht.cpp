#include "dht/dht.hpp"

#include <set>
#include <string>

#include "test_util.hpp"

using namespace dht;

namespace {

// Find a name whose hash lands on a different brick than `avoid`.
std::string name_on_other_brick(DhtVolume& volume, SubvolId avoid) {
  for (int index = 0;; ++index) {
    std::string candidate = "cross-" + std::to_string(index);
    if (volume.hashed_subvol(candidate) != avoid) {
      return candidate;
    }
  }
}

std::string name_on_brick(DhtVolume& volume, SubvolId target,
                          SubvolId brick_count) {
  (void)brick_count;
  for (int index = 0;; ++index) {
    std::string candidate = "pin-" + std::to_string(target) + "-" +
                            std::to_string(index);
    if (volume.hashed_subvol(candidate) == target) {
      return candidate;
    }
  }
}

}  // namespace

DHT_TEST(create_lookup_and_duplicate_guard) {
  DhtVolume volume(4U);
  OpResult created = volume.create("a.txt");
  DHT_REQUIRE_STATUS(created.status, OpStatus::kOk);
  DHT_REQUIRE(created.location.found());
  DHT_REQUIRE_EQ(created.location.cached, created.location.hashed);
  DHT_REQUIRE(!created.location.forwarded());

  DHT_REQUIRE_STATUS(volume.create("a.txt").status, OpStatus::kExists);
  DHT_REQUIRE_STATUS(volume.lookup("missing").status, OpStatus::kNotFound);

  OpResult found = volume.lookup("a.txt");
  DHT_REQUIRE_STATUS(found.status, OpStatus::kOk);
  DHT_REQUIRE_EQ(found.location.cached, created.location.hashed);
}

DHT_TEST(add_brick_creates_linkto_and_forwards_lookup) {
  DhtVolume volume(2U);
  volume.create("v.txt");
  const SubvolId original = volume.cached_subvol("v.txt").value();

  volume.add_bricks(1U);
  DHT_REQUIRE(volume.check_layout().healthy());
  const SubvolId new_hashed = volume.hashed_subvol("v.txt");
  DHT_REQUIRE_EQ(volume.cached_subvol("v.txt").value(), original);

  OpResult lookup = volume.lookup("v.txt");
  DHT_REQUIRE_STATUS(lookup.status, OpStatus::kOk);
  if (new_hashed != original) {
    // Data stayed cached; the new hashed brick holds the linkto.
    DHT_REQUIRE(lookup.location.forwarded());
    DHT_REQUIRE_EQ(lookup.location.via_linkto_on, new_hashed);
    DHT_REQUIRE_EQ(lookup.location.cached, original);
    DHT_REQUIRE_EQ(volume.total_linkto_objects(), 1U);
  }
}

DHT_TEST(cross_brick_rename_chain_forwards_every_hop) {
  DhtVolume volume(4U);
  const std::string first = "chain-start";
  volume.create(first);

  std::string current = first;
  SubvolId previous_cached = volume.cached_subvol(current).value();
  int cross_brick_renames = 0;
  std::size_t appended_bytes = 0U;

  for (int step = 0; step < 12; ++step) {
    const std::string next =
        name_on_other_brick(volume, volume.hashed_subvol(current));
    const SubvolId next_hashed = volume.hashed_subvol(next);
    OpResult renamed = volume.rename(current, next);
    DHT_REQUIRE_STATUS(renamed.status, OpStatus::kOk);

    OpResult lookup = volume.lookup(next);
    DHT_REQUIRE_STATUS(lookup.status, OpStatus::kOk);
    DHT_REQUIRE_EQ(lookup.location.hashed, next_hashed);
    DHT_REQUIRE_EQ(lookup.location.cached, previous_cached);

    if (next_hashed != previous_cached) {
      DHT_REQUIRE(lookup.location.forwarded());
      DHT_REQUIRE_EQ(lookup.location.via_linkto_on, next_hashed);
      ++cross_brick_renames;
    }

    // The old name must be fully gone, and only one data copy exists.
    DHT_REQUIRE_STATUS(volume.lookup(current).status, OpStatus::kNotFound);
    DHT_REQUIRE_EQ(volume.count_data_copies(next), 1U);

    // Payload must survive the whole rename chain.
    const std::string chunk = "b" + std::to_string(step);
    DHT_REQUIRE_STATUS(volume.append(next, chunk).status, OpStatus::kOk);
    appended_bytes += chunk.size();
    current = next;
  }
  DHT_REQUIRE(cross_brick_renames >= 2);

  ReadOutcome read = volume.read(current);
  DHT_REQUIRE_STATUS(read.status, OpStatus::kOk);
  DHT_REQUIRE_EQ(read.object->payload.size(), appended_bytes);
  DHT_REQUIRE_EQ(volume.count_data_copies(current), 1U);
}

DHT_TEST(stale_linkto_from_lost_rename_is_garbage_collected) {
  DhtVolume volume(3U);
  const std::string source = name_on_brick(volume, 0U, 3U);
  volume.create(source);
  const std::string target = name_on_brick(volume, 1U, 3U);

  OpResult renamed = volume.rename(source, target);
  DHT_REQUIRE_STATUS(renamed.status, OpStatus::kOk);
  DHT_REQUIRE(volume.lookup(target).location.forwarded());

  // Race 1: a concurrent delete removes the cached payload but the hashed
  // brick's linkto survives (dangling pointer). The next lookup must reap it.
  const SubvolId cached = volume.cached_subvol(target).value();
  const SubvolId hashed = volume.hashed_subvol(target);
  DHT_REQUIRE(cached != hashed);
  // Drop both data and pointer, then re-inject only the pointer with no
  // backing data to model a delete that lost its linkto cleanup.
  DHT_REQUIRE_STATUS(volume.unlink(target).status, OpStatus::kOk);
  detail::inject_linkto_for_test(volume, target, cached, 999'999U);
  OpResult dangling = volume.lookup(target);
  DHT_REQUIRE_STATUS(dangling.status, OpStatus::kNotFound);
  DHT_REQUIRE(dangling.stale_links_removed >= 1U);
  DHT_REQUIRE_EQ(volume.total_linkto_objects(), 0U);

  // Race 2: generation drift with real data stranded on a cached brick.
  // The hashed brick holds a stale pointer; lookup must reclaim the pointer
  // and fall back to the single authoritative data copy without duplicating.
  SubvolId alternate = (cached + 1U) % 3U;
  if (alternate == hashed) {
    alternate = (alternate + 1U) % 3U;
  }
  DHT_REQUIRE(alternate != hashed);
  detail::inject_data_for_test(volume, target, alternate, 4242U);
  detail::inject_linkto_for_test(volume, target, alternate, 1U);
  OpResult drifted = volume.lookup(target);
  DHT_REQUIRE_STATUS(drifted.status, OpStatus::kOk);
  DHT_REQUIRE(drifted.stale_links_removed >= 1U);
  DHT_REQUIRE_EQ(drifted.location.cached, alternate);
  DHT_REQUIRE_EQ(volume.count_data_copies(target), 1U);
  DHT_REQUIRE_EQ(volume.total_linkto_objects(), 1U);

  // A second lookup now follows the freshly materialized, in-sync linkto.
  OpResult again = volume.lookup(target);
  DHT_REQUIRE_STATUS(again.status, OpStatus::kOk);
  DHT_REQUIRE(again.location.forwarded());
  DHT_REQUIRE_EQ(again.stale_links_removed, 0U);
}

DHT_TEST(generation_drift_linkto_is_rejected) {
  DhtVolume volume(2U);
  volume.create("g.txt");
  volume.add_bricks(1U);
  // Force a lookup so the linkto materializes (only if hash moved).
  OpResult lookup = volume.lookup("g.txt");
  DHT_REQUIRE_STATUS(lookup.status, OpStatus::kOk);
  if (lookup.location.forwarded()) {
    // Recreate the file on its hashed brick: old pointer generation drifts.
    DHT_REQUIRE_STATUS(volume.unlink("g.txt").status, OpStatus::kOk);
    OpResult recreated = volume.create("g.txt");
    DHT_REQUIRE_STATUS(recreated.status, OpStatus::kOk);
    DHT_REQUIRE(!recreated.location.forwarded());
    DHT_REQUIRE_EQ(volume.total_linkto_objects(), 0U);
  }
}

DHT_TEST(no_ghost_duplicates_under_rename_and_unlink) {
  DhtVolume volume(5U);
  std::set<std::string> live;
  std::string name = "ghost-0";
  volume.create(name);
  live.insert(name);

  for (int step = 1; step <= 40; ++step) {
    const std::string next = "ghost-" + std::to_string(step);
    DHT_REQUIRE_STATUS(volume.rename(name, next).status, OpStatus::kOk);
    live.erase(name);
    live.insert(next);
    name = next;
    DHT_REQUIRE_EQ(volume.count_data_copies(name), 1U);
    if (step % 5 == 0) {
      DHT_REQUIRE_STATUS(volume.unlink(name).status, OpStatus::kOk);
      DHT_REQUIRE_EQ(volume.count_data_copies(name), 0U);
      live.erase(name);
      name = "respawn-" + std::to_string(step);
      DHT_REQUIRE_STATUS(volume.create(name).status, OpStatus::kOk);
      live.insert(name);
    }
  }
  for (const std::string& path : live) {
    DHT_REQUIRE_EQ(volume.count_data_copies(path), 1U);
  }
  DHT_REQUIRE_EQ(volume.total_staging_objects(), 0U);
}

DHT_TEST(layout_self_heal_rebuilds_ring_online) {
  DhtVolume volume(3U);
  // A syntactically full ring whose generation count disagrees with the
  // number of bricks must be rejected by the guarded installer.
  Layout foreign = make_layout(2U, 99U);
  DHT_REQUIRE_STATUS(volume.install_layout(foreign),
                     OpStatus::kLayoutError);
  DHT_REQUIRE(volume.check_layout().healthy());
  DHT_REQUIRE(!volume.heal_layout_if_needed());

  // A genuinely broken layout (hole + generation drift) is rebuilt online
  // through the detector/self-heal entry point with a bumped generation.
  Layout broken = volume.layout_snapshot();
  const std::uint32_t original_first_start = broken.intervals[1].start;
  broken.intervals[0].stop =
      static_cast<std::uint32_t>(original_first_start - 0x1000U);
  // interval[1] still starts at original_first_start -> 0x1000-wide hole.
  const std::uint64_t before = broken.gen;
  detail::force_layout_for_test(volume, broken);
  DHT_REQUIRE(!volume.check_layout().healthy());
  DHT_REQUIRE(volume.heal_layout_if_needed());
  DHT_REQUIRE(volume.check_layout().healthy());
  DHT_REQUIRE_EQ(volume.layout_generation(), before + 1U);
  // Idempotent: a healthy layout does not trigger another repair.
  DHT_REQUIRE(!volume.heal_layout_if_needed());
}

DHT_TEST(remove_brick_requires_empty_then_ring_stays_complete) {
  DhtVolume volume(3U);
  bool threw = false;
  volume.create(name_on_brick(volume, 2U, 3U));
  try {
    volume.remove_bricks(1U);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  DHT_REQUIRE(threw);

  // After migrating everything off, shrink succeeds and the ring is whole.
  volume.rebalance();
  // Drain the doomed highest brick by deleting its file.
  for (int index = 0; index < 500; ++index) {
    const std::string path = "drain-" + std::to_string(index);
    volume.create(path);
  }
  volume.rebalance();
  // Remove all files to make the highest brick empty before shrink.
  for (int index = 0; index < 500; ++index) {
    volume.unlink("drain-" + std::to_string(index));
  }
  DHT_REQUIRE_STATUS(volume.unlink(name_on_brick(volume, 2U, 3U)).status,
                     OpStatus::kOk);
  volume.remove_bricks(1U);
  DHT_REQUIRE_EQ(volume.brick_count(), 2U);
  DHT_REQUIRE(volume.check_layout().healthy());
}

DHT_TEST_MAIN()
