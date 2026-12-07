#include "test_framework.hpp"

#include "lisp/lisp.hpp"

#include <chrono>

using namespace lisp;
using namespace std::chrono_literals;

namespace {

Locator make_locator(const std::string& rloc, uint8_t priority, uint8_t weight,
                     bool up = true) {
    Locator locator;
    locator.rloc = *IpAddress::parse(rloc);
    locator.priority = priority;
    locator.weight = weight;
    locator.up = up;
    return locator;
}

void test_prefix_parsing_and_dual_stack() {
    auto v4 = IpPrefix::parse("10.1.2.0/24");
    LISP_CHECK(v4.has_value());
    LISP_CHECK_EQ(v4->to_string(), std::string("10.1.2.0/24"));
    LISP_CHECK(v4->contains(*IpAddress::parse("10.1.2.255")));
    LISP_CHECK(!v4->contains(*IpAddress::parse("10.1.3.1")));

    auto v6 = IpPrefix::parse("2001:db8::/64");
    LISP_CHECK(v6.has_value());
    LISP_CHECK_EQ(v6->to_string(), std::string("2001:db8::/64"));
    LISP_CHECK(v6->contains(*IpAddress::parse("2001:db8::1")));
    LISP_CHECK(!v6->contains(*IpAddress::parse("2001:db9::1")));

    // Host bits are normalized away.
    auto unnormalized = IpPrefix::parse("192.168.1.77/24");
    LISP_CHECK(unnormalized.has_value());
    LISP_CHECK_EQ(unnormalized->address.to_string(), std::string("192.168.1.0"));

    LISP_CHECK(!IpPrefix::parse("10.0.0.0/33").has_value());
    LISP_CHECK(!IpPrefix::parse("not-a-prefix").has_value());
}

void test_positive_mapping_longest_match() {
    auto clock = std::make_shared<ManualClock>();
    MapCache cache(clock);

    cache.insert_mapping(*IpPrefix::parse("10.0.0.0/8"),
                         {make_locator("192.0.2.1", 1, 1)}, 60s, 10, true);
    cache.insert_mapping(*IpPrefix::parse("10.1.0.0/16"),
                         {make_locator("198.51.100.1", 1, 1)}, 60s, 11, true);
    cache.insert_mapping(*IpPrefix::parse("10.1.2.0/24"),
                         {make_locator("203.0.113.9", 1, 1)}, 60s, 12, false);

    const CacheEntry* e24 = cache.lookup(*IpAddress::parse("10.1.2.34"));
    LISP_CHECK(e24 != nullptr);
    LISP_CHECK_EQ(e24->prefix.to_string(), std::string("10.1.2.0/24"));
    LISP_CHECK_EQ(e24->locators.front().rloc.to_string(), std::string("203.0.113.9"));
    LISP_CHECK_EQ(e24->map_version, static_cast<uint16_t>(12));
    LISP_CHECK(!e24->authoritative);

    const CacheEntry* e16 = cache.lookup(*IpAddress::parse("10.1.99.99"));
    LISP_CHECK(e16 != nullptr);
    LISP_CHECK_EQ(e16->prefix.to_string(), std::string("10.1.0.0/16"));

    const CacheEntry* e8 = cache.lookup(*IpAddress::parse("10.2.3.4"));
    LISP_CHECK(e8 != nullptr);
    LISP_CHECK_EQ(e8->prefix.to_string(), std::string("10.0.0.0/8"));

    LISP_CHECK(cache.lookup(*IpAddress::parse("192.168.0.1")) == nullptr);
    LISP_CHECK_EQ(cache.size(), 3u);
}

void test_ttl_expiry_and_fallback() {
    auto clock = std::make_shared<ManualClock>();
    MapCache cache(clock);

    cache.insert_mapping(*IpPrefix::parse("10.0.0.0/8"),
                         {make_locator("192.0.2.1", 1, 1)}, 1000ms);
    cache.insert_mapping(*IpPrefix::parse("10.1.2.0/24"),
                         {make_locator("203.0.113.9", 1, 1)}, 500ms);

    clock->advance(400ms);
    const CacheEntry* hit = cache.lookup(*IpAddress::parse("10.1.2.7"));
    LISP_CHECK(hit != nullptr);
    LISP_CHECK_EQ(hit->prefix.to_string(), std::string("10.1.2.0/24"));

    // The /24 expires but the covering /8 is still valid: lookup falls back.
    clock->advance(200ms);  // t = 600ms: /24 expired (500ms), /8 alive (1000ms)
    const CacheEntry* fallback = cache.lookup(*IpAddress::parse("10.1.2.7"));
    LISP_CHECK(fallback != nullptr);
    LISP_CHECK_EQ(fallback->prefix.to_string(), std::string("10.0.0.0/8"));

    // Both expired: miss.
    clock->advance(500ms);  // t = 1100ms
    LISP_CHECK(cache.lookup(*IpAddress::parse("10.1.2.7")) == nullptr);

    // Eager reclamation removes both expired entries.
    size_t removed = cache.purge_expired();
    LISP_CHECK_EQ(removed, 2u);
    LISP_CHECK_EQ(cache.size(), 0u);
}

void test_negative_cache_actions() {
    auto clock = std::make_shared<ManualClock>();
    MapCache cache(clock);

    cache.insert_negative(*IpPrefix::parse("198.51.100.0/24"),
                          NegativeAction::Drop, 30s, true);
    cache.insert_negative(*IpPrefix::parse("203.0.113.0/24"),
                          NegativeAction::NativelyForward, 30s, false);
    cache.insert_negative(*IpPrefix::parse("192.0.2.0/24"),
                          NegativeAction::SendMapRequest, 30s, true);

    const CacheEntry* drop = cache.lookup(*IpAddress::parse("198.51.100.7"));
    LISP_CHECK(drop != nullptr && drop->negative);
    LISP_CHECK_EQ(drop->action, NegativeAction::Drop);
    LISP_CHECK_EQ(std::string(negative_action_name(drop->action)),
                  std::string("Drop"));
    LISP_CHECK(drop->authoritative);

    const CacheEntry* native = cache.lookup(*IpAddress::parse("203.0.113.7"));
    LISP_CHECK(native != nullptr && native->negative);
    LISP_CHECK_EQ(native->action, NegativeAction::NativelyForward);
    LISP_CHECK(!native->authoritative);

    const CacheEntry* smr = cache.lookup(*IpAddress::parse("192.0.2.9"));
    LISP_CHECK(smr != nullptr && smr->negative);
    LISP_CHECK_EQ(smr->action, NegativeAction::SendMapRequest);

    // Wire action code round trip.
    LISP_CHECK_EQ(negative_action_to_wire(NegativeAction::Drop), 3u);
    LISP_CHECK_EQ(negative_action_to_wire(NegativeAction::NativelyForward), 1u);
    LISP_CHECK_EQ(negative_action_to_wire(NegativeAction::SendMapRequest), 2u);
    LISP_CHECK_EQ(negative_action_from_wire(1), NegativeAction::NativelyForward);
    LISP_CHECK_EQ(negative_action_from_wire(2), NegativeAction::SendMapRequest);
    LISP_CHECK_EQ(negative_action_from_wire(3), NegativeAction::Drop);
}

void test_more_specific_positive_overrides_coarse_negative() {
    auto clock = std::make_shared<ManualClock>();
    MapCache cache(clock);

    // Coarse negative cache for the whole /8 (unknown prefix -> Drop flood guard).
    cache.insert_negative(*IpPrefix::parse("10.0.0.0/8"), NegativeAction::Drop,
                          600s, true);

    // A more specific /24 mapping is later learned via Map-Reply.
    cache.insert_mapping(*IpPrefix::parse("10.1.2.0/24"),
                         {make_locator("203.0.113.10", 1, 1)}, 600s, 7, true);

    // Address inside the more specific prefix must use the positive mapping.
    const CacheEntry* specific = cache.lookup(*IpAddress::parse("10.1.2.200"));
    LISP_CHECK(specific != nullptr);
    LISP_CHECK(!specific->negative);
    LISP_CHECK_EQ(specific->prefix.to_string(), std::string("10.1.2.0/24"));
    LISP_CHECK_EQ(specific->locators.size(), 1u);

    // Sibling ranges remain covered by the coarse negative Drop entry.
    const CacheEntry* sibling = cache.lookup(*IpAddress::parse("10.9.8.7"));
    LISP_CHECK(sibling != nullptr);
    LISP_CHECK(sibling->negative);
    LISP_CHECK_EQ(sibling->action, NegativeAction::Drop);
    LISP_CHECK_EQ(sibling->prefix.to_string(), std::string("10.0.0.0/8"));

    // A more specific negative also wins over a coarse positive.
    cache.insert_negative(*IpPrefix::parse("10.1.2.0/24"),
                          NegativeAction::SendMapRequest, 60s, false);
    const CacheEntry* now_negative = cache.lookup(*IpAddress::parse("10.1.2.200"));
    LISP_CHECK(now_negative != nullptr && now_negative->negative);
    LISP_CHECK_EQ(now_negative->action, NegativeAction::SendMapRequest);
    LISP_CHECK(!now_negative->authoritative);
}

void test_map_reply_authoritative_flag_updates() {
    MapCache cache(std::make_shared<ManualClock>());

    MapReplyUpdate reply;
    reply.prefix = *IpPrefix::parse("172.16.0.0/12");
    reply.ttl = 30s;
    reply.authoritative = true;
    reply.map_version = 100;
    reply.locators = {make_locator("198.51.100.5", 1, 1)};
    cache.apply_map_reply(reply);

    const CacheEntry* entry = cache.find_exact(*IpPrefix::parse("172.16.0.0/12"));
    LISP_CHECK(entry != nullptr);
    LISP_CHECK(entry->authoritative);
    LISP_CHECK_EQ(entry->map_version, static_cast<uint16_t>(100));

    // A subsequent non-authoritative Map-Reply updates the flag and version.
    reply.authoritative = false;
    reply.map_version = 101;
    cache.apply_map_reply(reply);
    entry = cache.find_exact(*IpPrefix::parse("172.16.0.0/12"));
    LISP_CHECK(entry != nullptr);
    LISP_CHECK(!entry->authoritative);
    LISP_CHECK_EQ(entry->map_version, static_cast<uint16_t>(101));

    // Authoritative flag can flip back.
    reply.authoritative = true;
    reply.map_version = 102;
    cache.apply_map_reply(reply);
    entry = cache.find_exact(*IpPrefix::parse("172.16.0.0/12"));
    LISP_CHECK(entry != nullptr);
    LISP_CHECK(entry->authoritative);
    LISP_CHECK_EQ(entry->map_version, static_cast<uint16_t>(102));

    // A negative Map-Reply updates action + authoritative flag on the same prefix.
    MapReplyUpdate negative;
    negative.prefix = *IpPrefix::parse("172.16.0.0/12");
    negative.ttl = 10s;
    negative.authoritative = false;
    negative.negative = true;
    negative.action = NegativeAction::Drop;
    cache.apply_map_reply(negative);
    entry = cache.find_exact(*IpPrefix::parse("172.16.0.0/12"));
    LISP_CHECK(entry != nullptr && entry->negative);
    LISP_CHECK_EQ(entry->action, NegativeAction::Drop);
    LISP_CHECK(!entry->authoritative);
}

void test_ipv6_map_cache() {
    auto clock = std::make_shared<ManualClock>();
    MapCache cache(clock);

    cache.insert_negative(*IpPrefix::parse("2001:db8:dead::/48"),
                          NegativeAction::Drop, 60s, true);
    cache.insert_mapping(*IpPrefix::parse("2001:db8:dead:beef::/64"),
                        {make_locator("2001:db8:1::1", 1, 1),
                         make_locator("2001:db8:2::2", 2, 1)},
                        60s, 5, true);

    const CacheEntry* specific =
        cache.lookup(*IpAddress::parse("2001:db8:dead:beef::abcd"));
    LISP_CHECK(specific != nullptr);
    LISP_CHECK_EQ(specific->prefix.to_string(),
                  std::string("2001:db8:dead:beef::/64"));
    LISP_CHECK_EQ(specific->locators.size(), 2u);

    const CacheEntry* coarse = cache.lookup(*IpAddress::parse("2001:db8:dead:1::1"));
    LISP_CHECK(coarse != nullptr && coarse->negative);
    LISP_CHECK_EQ(coarse->action, NegativeAction::Drop);

    // TTL expiry for IPv6 entry.
    clock->advance(61s);
    LISP_CHECK(cache.lookup(*IpAddress::parse("2001:db8:dead:beef::abcd")) == nullptr);
}

void test_locator_probe_status_update() {
    MapCache cache(std::make_shared<ManualClock>());
    IpPrefix prefix = *IpPrefix::parse("10.0.0.0/24");
    cache.insert_mapping(prefix,
                         {make_locator("192.0.2.1", 1, 1),
                          make_locator("192.0.2.2", 1, 1)},
                         60s);

    LISP_CHECK(cache.set_locator_up(prefix, *IpAddress::parse("192.0.2.1"), false));
    const CacheEntry* entry = cache.find_exact(prefix);
    LISP_CHECK(entry != nullptr);
    LISP_CHECK(!entry->locators[0].up);
    LISP_CHECK(entry->locators[1].up);
    LISP_CHECK(!cache.set_locator_up(prefix, *IpAddress::parse("192.0.2.99"), false));
}

}  // namespace

void run_map_cache_tests() {
    RUN_TEST(test_prefix_parsing_and_dual_stack);
    RUN_TEST(test_positive_mapping_longest_match);
    RUN_TEST(test_ttl_expiry_and_fallback);
    RUN_TEST(test_negative_cache_actions);
    RUN_TEST(test_more_specific_positive_overrides_coarse_negative);
    RUN_TEST(test_map_reply_authoritative_flag_updates);
    RUN_TEST(test_ipv6_map_cache);
    RUN_TEST(test_locator_probe_status_update);
}
