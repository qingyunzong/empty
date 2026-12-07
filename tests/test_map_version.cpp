#include "test_framework.hpp"

#include "lisp/lisp.hpp"

#include <string>

using namespace lisp;

namespace {

void test_rfc6834_worked_example() {
    // RFC 6834 worked example with base version 69:
    //   newer: [70, 69 + 2048 = 2117]
    //   older: [2118, 4095] and [0, 68] (0 is Null and excluded).
    LISP_CHECK(!map_version_is_newer(69, 69));
    LISP_CHECK(map_version_is_newer(70, 69));
    LISP_CHECK(map_version_is_newer(2117, 69));   // forward distance 2048, inclusive
    LISP_CHECK(!map_version_is_newer(2118, 69));  // forward distance 2049
    LISP_CHECK(map_version_is_newer(100, 69));    // 100 lies inside [70, 2117]

    // Reverse direction: 69 is newer than 2118 on the circular order.
    LISP_CHECK(map_version_is_newer(69, 2118));
    LISP_CHECK(!map_version_is_newer(2118, 69));

    LISP_CHECK_EQ(map_version_compare(69, 2117), -1);  // 69 older than 2117
    LISP_CHECK_EQ(map_version_compare(2117, 69), 1);
    LISP_CHECK_EQ(map_version_compare(1234, 1234), 0);
}

void test_wrap_across_4095() {
    // Mapping updates roll 4095 -> (0 reserved) -> 1.
    LISP_CHECK_EQ(next_map_version(4095), static_cast<uint16_t>(1));
    LISP_CHECK_EQ(next_map_version(0), static_cast<uint16_t>(1));
    LISP_CHECK_EQ(next_map_version(1), static_cast<uint16_t>(2));
    LISP_CHECK_EQ(next_map_version(4094), static_cast<uint16_t>(4095));

    // Cached version 4090; peer advanced through the wrap to 5.
    // Forward circular distance (5 - 4090) mod 4096 = 11 <= 2048 -> newer.
    LISP_CHECK(map_version_enabled(4095));
    LISP_CHECK(map_version_enabled(1));
    LISP_CHECK(!map_version_enabled(0));
    LISP_CHECK(map_version_is_newer(5, 4090));
    LISP_CHECK_EQ(map_version_compare(5, 4090), 1);

    // Half-circle boundary around the wrap: base 4095.
    LISP_CHECK(map_version_is_newer(1, 4095));    // distance 2
    // The RFC 6834 ordered steps resolve the exact half-circle tie (circular
    // distance 2048) on the wrap branch with a strict "> 2048" test, so
    // 2047 vs base 4095 is classified older while 2046 (numeric gap 2049) is
    // newer.  The practical wrap refresh case (4090 -> 5) is far inside the
    // newer arc and is covered by the SMR test below.
    LISP_CHECK(!map_version_is_newer(2047, 4095));
    LISP_CHECK(map_version_is_newer(2046, 4095));
    LISP_CHECK(!map_version_is_newer(2048, 4095));

    // Non-wrap large jump that is actually older in circular order.
    LISP_CHECK(!map_version_is_newer(3900, 100));
    LISP_CHECK(map_version_is_newer(300, 100));  // distance 200
}

void test_null_version_disables_ordering() {
    LISP_CHECK_EQ(evaluate_versions(0, 100), VersionRelation::Disabled);
    LISP_CHECK_EQ(evaluate_versions(100, 0), VersionRelation::Disabled);
    LISP_CHECK_EQ(evaluate_versions(0, 0), VersionRelation::Disabled);
    LISP_CHECK_EQ(evaluate_versions(100, 100), VersionRelation::Equal);
    LISP_CHECK_EQ(evaluate_versions(101, 100), VersionRelation::ObservedNewer);
    LISP_CHECK_EQ(evaluate_versions(99, 100), VersionRelation::ObservedOlder);

    // ETR-side stale-cache check ignores null versions.
    LISP_CHECK(!sender_cache_is_stale(0, 5));
    LISP_CHECK(!sender_cache_is_stale(5, 0));
}

void test_etrr_side_stale_detection_with_wrap() {
    // ETR authoritative mapping rolled from 4095 to 1; the ITR's header still
    // carries the old cached Dest version 4090.  The ETR must see the
    // sender cache as stale and solicit a refresh.
    LISP_CHECK(sender_cache_is_stale(/*header_version=*/4090,
                                     /*authoritative=*/1));
    // Header already matches authoritative -> not stale.
    LISP_CHECK(!sender_cache_is_stale(1, 1));
    // Header is ahead (impossible-ish but treated as not-stale-by-this-rule).
    LISP_CHECK(!sender_cache_is_stale(2000, 100));
}

void test_monitor_triggers_smr_on_wrapped_peer_update() {
    MapVersionMonitor monitor;
    const std::string prefix = "10.1.2.0/24";
    monitor.set_cached_version(prefix, 4090);
    LISP_CHECK(monitor.has_prefix(prefix));
    LISP_CHECK_EQ(monitor.cached_version(prefix), static_cast<uint16_t>(4090));
    LISP_CHECK_EQ(monitor.pending_count(), 0u);

    // Peer version after wrap: 5 -> newer -> SMR queued.
    VersionRelation relation = monitor.observe(prefix, 5);
    LISP_CHECK_EQ(relation, VersionRelation::ObservedNewer);
    LISP_CHECK_EQ(monitor.pending_count(), 1u);

    std::vector<SmrRequest> requests = monitor.take_pending_smr();
    LISP_CHECK_EQ(requests.size(), 1u);
    LISP_CHECK_EQ(requests[0].prefix, prefix);
    LISP_CHECK_EQ(requests[0].cached_version, static_cast<uint16_t>(4090));
    LISP_CHECK_EQ(requests[0].observed_version, static_cast<uint16_t>(5));
    LISP_CHECK(!requests[0].reason.empty());
    LISP_CHECK_EQ(monitor.pending_count(), 0u);

    // Re-observing the same newer value queues again (each mismatch is a
    // refresh trigger); equal/older observations do not.  The cached version
    // remains 4090 until a fresh Map-Reply is applied.
    LISP_CHECK_EQ(monitor.observe(prefix, 5), VersionRelation::ObservedNewer);
    LISP_CHECK_EQ(monitor.observe(prefix, 3900), VersionRelation::ObservedOlder);
    LISP_CHECK_EQ(monitor.observe(prefix, 4090), VersionRelation::Equal);
    LISP_CHECK_EQ(monitor.observe(prefix, 3900), VersionRelation::ObservedOlder);
    // Note: cached version stays 4090 until a fresh Map-Reply updates it.
    LISP_CHECK_EQ(monitor.cached_version(prefix), static_cast<uint16_t>(4090));
    LISP_CHECK_EQ(monitor.pending_count(), 1u);

    // A normal (non-wrap) forward update also triggers.
    monitor.set_cached_version("10.0.0.0/8", 100);
    LISP_CHECK_EQ(monitor.observe("10.0.0.0/8", 101),
                  VersionRelation::ObservedNewer);
    LISP_CHECK_EQ(monitor.pending_count(), 2u);

    monitor.clear();
    LISP_CHECK_EQ(monitor.pending_count(), 0u);
    LISP_CHECK(!monitor.has_prefix(prefix));
}

void test_monitor_disabled_for_null_peer_version() {
    MapVersionMonitor monitor;
    monitor.set_cached_version("10.0.0.0/8", 10);
    LISP_CHECK_EQ(monitor.observe("10.0.0.0/8", 0), VersionRelation::Disabled);
    LISP_CHECK_EQ(monitor.pending_count(), 0u);

    MapVersionMonitor unknown;
    LISP_CHECK_EQ(unknown.observe("9.9.9.0/24", 5), VersionRelation::Disabled);
    LISP_CHECK_EQ(unknown.pending_count(), 0u);
}

}  // namespace

void run_map_version_tests() {
    RUN_TEST(test_rfc6834_worked_example);
    RUN_TEST(test_wrap_across_4095);
    RUN_TEST(test_null_version_disables_ordering);
    RUN_TEST(test_etrr_side_stale_detection_with_wrap);
    RUN_TEST(test_monitor_triggers_smr_on_wrapped_peer_update);
    RUN_TEST(test_monitor_disabled_for_null_peer_version);
}
