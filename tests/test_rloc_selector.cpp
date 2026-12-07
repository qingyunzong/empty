#include "test_framework.hpp"

#include "lisp/lisp.hpp"

#include <map>
#include <string>

using namespace lisp;

namespace {

Locator loc(const std::string& label, const std::string& rloc, uint8_t priority,
            uint8_t weight, bool up = true) {
    Locator l;
    l.label = label;
    l.rloc = *IpAddress::parse(rloc);
    l.priority = priority;
    l.weight = weight;
    l.up = up;
    return l;
}

IpAddress v4_from_u32(uint32_t value) {
    IpAddress addr;
    addr.af = AddressFamily::IPv4;
    addr.bytes[0] = static_cast<uint8_t>((value >> 24) & 0xFF);
    addr.bytes[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
    addr.bytes[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
    addr.bytes[3] = static_cast<uint8_t>(value & 0xFF);
    return addr;
}

Flow make_flow(uint32_t seed) {
    Flow flow;
    uint32_t x = seed * 2654435761u;
    flow.src = v4_from_u32(x ^ 0x0A000001u);
    flow.dst = v4_from_u32(~x ^ 0xC0A80001u);
    flow.src_port = static_cast<uint16_t>(seed & 0xFFFF);
    flow.dst_port = static_cast<uint16_t>((seed >> 8) & 0xFFFF);
    flow.protocol = 6;
    return flow;
}

std::map<std::string, size_t> count_selections(const std::vector<Locator>& locators,
                                               size_t flow_count) {
    std::map<std::string, size_t> counts;
    for (size_t i = 0; i < flow_count; ++i) {
        const Locator* chosen = RlocSelector::select_flow(locators, make_flow(static_cast<uint32_t>(i + 1)));
        LISP_CHECK(chosen != nullptr);
        if (chosen != nullptr) ++counts[chosen->label];
    }
    return counts;
}

void test_deterministic_flow_hash() {
    std::vector<Locator> locators = {
        loc("A", "192.0.2.1", 1, 10),
        loc("B", "192.0.2.2", 1, 10),
    };
    Flow flow = make_flow(42);
    const Locator* first = RlocSelector::select_flow(locators, flow);
    for (int i = 0; i < 100; ++i) {
        const Locator* again = RlocSelector::select_flow(locators, flow);
        LISP_CHECK(again == first);
    }
    // Same hash input must yield same bucket selection.
    LISP_CHECK(RlocSelector::select_by_hash(locators, 12345) ==
               RlocSelector::select_by_hash(locators, 12345));
    // Hash is well distributed: two distinct flows should not always collide.
    bool seen_a = false;
    bool seen_b = false;
    for (uint32_t i = 1; i <= 200; ++i) {
        const Locator* chosen = RlocSelector::select_flow(locators, make_flow(i));
        seen_a = seen_a || chosen->label == "A";
        seen_b = seen_b || chosen->label == "B";
    }
    LISP_CHECK(seen_a && seen_b);
}

void test_priority_and_255_never_used() {
    std::vector<Locator> locators = {
        loc("LOW-PRIO", "198.51.100.2", 10, 255),
        loc("HIGH-PRIO", "198.51.100.1", 2, 1),
        loc("RESERVED", "203.0.113.9", 255, 255),
    };
    for (uint32_t i = 1; i <= 500; ++i) {
        const Locator* chosen = RlocSelector::select_flow(locators, make_flow(i));
        LISP_CHECK(chosen != nullptr);
        LISP_CHECK_EQ(chosen->label, std::string("HIGH-PRIO"));
    }

    // Priority 255 alone is never selectable.
    std::vector<Locator> only_reserved = {loc("RESERVED", "203.0.113.9", 255, 10)};
    LISP_CHECK(RlocSelector::select_flow(only_reserved, make_flow(1)) == nullptr);

    // Priority 0 is the best possible and beats every larger value.
    std::vector<Locator> zero = {
        loc("P0", "192.0.2.1", 0, 1),
        loc("P1", "192.0.2.2", 1, 1),
    };
    LISP_CHECK_EQ(RlocSelector::select_by_hash(zero, 0)->label, std::string("P0"));
    LISP_CHECK_EQ(RlocSelector::select_by_hash(zero, 1)->label, std::string("P0"));
}

void test_exact_weighted_buckets() {
    std::vector<Locator> locators = {
        loc("W1", "192.0.2.1", 1, 1),
        loc("W3", "192.0.2.2", 1, 3),
    };
    // total weight 4: hash % 4 buckets.  Cumulative W1 covers [0,1), W3 [1,4).
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 0)->label, std::string("W1"));
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 1)->label, std::string("W3"));
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 2)->label, std::string("W3"));
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 3)->label, std::string("W3"));
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 4)->label, std::string("W1"));
}

void test_weighted_distribution_precision() {
    std::vector<Locator> locators = {
        loc("A", "192.0.2.1", 1, 1),
        loc("B", "192.0.2.2", 1, 3),
    };
    const size_t flows = 20000;
    auto counts = count_selections(locators, flows);
    double frac_a = static_cast<double>(counts["A"]) / static_cast<double>(flows);
    double frac_b = static_cast<double>(counts["B"]) / static_cast<double>(flows);
    std::printf("    weighted 1:3 distribution A=%.4f B=%.4f (counts A=%zu B=%zu)\n",
                frac_a, frac_b, counts["A"], counts["B"]);
    LISP_CHECK_NEAR(frac_a, 0.25, 0.02);
    LISP_CHECK_NEAR(frac_b, 0.75, 0.02);

    // Equal weights -> approximately 50/50.
    std::vector<Locator> equal = {
        loc("A", "192.0.2.1", 1, 5),
        loc("B", "192.0.2.2", 1, 5),
    };
    auto equal_counts = count_selections(equal, flows);
    double frac_equal_a =
        static_cast<double>(equal_counts["A"]) / static_cast<double>(flows);
    std::printf("    equal-weight distribution A=%.4f (counts A=%zu B=%zu)\n",
                frac_equal_a, equal_counts["A"], equal_counts["B"]);
    LISP_CHECK_NEAR(frac_equal_a, 0.5, 0.02);
}

void test_all_zero_weights_degrade_to_equal() {
    std::vector<Locator> locators = {
        loc("A", "192.0.2.1", 1, 0),
        loc("B", "192.0.2.2", 1, 0),
        loc("C", "192.0.2.3", 1, 0),
    };
    // hash % 3 deterministic mapping.
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 0)->label, std::string("A"));
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 1)->label, std::string("B"));
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 2)->label, std::string("C"));
    LISP_CHECK_EQ(RlocSelector::select_by_hash(locators, 3)->label, std::string("A"));

    const size_t flows = 15000;
    auto counts = count_selections(locators, flows);
    for (const char* name : {"A", "B", "C"}) {
        double fraction =
            static_cast<double>(counts[name]) / static_cast<double>(flows);
        std::printf("    zero-weight equal share %s=%.4f\n", name, fraction);
        LISP_CHECK_NEAR(fraction, 1.0 / 3.0, 0.02);
    }
}

void test_weight_zero_locator_skipped_when_others_have_weight() {
    std::vector<Locator> locators = {
        loc("ZERO", "192.0.2.1", 1, 0),
        loc("POS", "192.0.2.2", 1, 1),
    };
    for (uint64_t h = 0; h < 1000; ++h) {
        const Locator* chosen = RlocSelector::select_by_hash(locators, h);
        LISP_CHECK_EQ(chosen->label, std::string("POS"));
    }
}

void test_primary_set_failover_degradation() {
    std::vector<Locator> locators = {
        loc("P1-A", "192.0.2.10", 1, 10, false),  // primary all Down
        loc("P1-B", "192.0.2.11", 1, 10, false),
        loc("P2-C", "198.51.100.20", 2, 1, true),  // backup priority set
        loc("P2-D", "198.51.100.21", 2, 1, true),
        loc("RESERVED", "203.0.113.30", 255, 100, true),
    };

    for (uint32_t i = 1; i <= 1000; ++i) {
        const Locator* chosen = RlocSelector::select_flow(locators, make_flow(i));
        LISP_CHECK(chosen != nullptr);
        LISP_CHECK(chosen->label == "P2-C" || chosen->label == "P2-D");
    }

    // One primary locator recovers: the min-priority set is active again and
    // the still-Down sibling is excluded, so only the recovered one is chosen.
    locators[0].up = true;  // P1-A up, P1-B still down
    for (uint32_t i = 1; i <= 200; ++i) {
        const Locator* chosen = RlocSelector::select_flow(locators, make_flow(i));
        LISP_CHECK_EQ(chosen->label, std::string("P1-A"));
    }

    // Both primary up -> weighted split between P1-A/P1-B; backup never used.
    locators[1].up = true;
    auto counts = count_selections(locators, 10000);
    LISP_CHECK(counts["P1-A"] > 0);
    LISP_CHECK(counts["P1-B"] > 0);
    LISP_CHECK(counts["P2-C"] == 0);
    LISP_CHECK(counts["P2-D"] == 0);
    LISP_CHECK(counts["RESERVED"] == 0);
}

void test_partial_primary_down_uses_only_active_members() {
    std::vector<Locator> locators = {
        loc("A", "192.0.2.1", 5, 1, false),
        loc("B", "192.0.2.2", 5, 1, true),
        loc("C", "198.51.100.1", 6, 1, true),
    };
    for (uint32_t i = 1; i <= 300; ++i) {
        const Locator* chosen = RlocSelector::select_flow(locators, make_flow(i));
        LISP_CHECK_EQ(chosen->label, std::string("B"));
    }
}

void test_registry_selector_and_probe_updates() {
    RlocSelector selector;
    std::vector<Locator> locators = {
        loc("A", "192.0.2.1", 1, 1),
        loc("B", "192.0.2.2", 1, 1),
    };
    selector.set_locators("10.0.0.0/24", locators);
    LISP_CHECK(selector.locators("10.0.0.0/24") != nullptr);
    LISP_CHECK(selector.select("10.0.0.0/24", 7) != nullptr);
    LISP_CHECK(selector.select("missing", 7) == nullptr);

    IpAddress rloc_b = *IpAddress::parse("192.0.2.2");
    LISP_CHECK(selector.set_locator_up("10.0.0.0/24", rloc_b, false));
    LISP_CHECK(!selector.set_locator_up("10.0.0.0/24",
                                        *IpAddress::parse("192.0.2.99"), false));
    for (uint64_t h = 0; h < 500; ++h) {
        const Locator* chosen = selector.select("10.0.0.0/24", h);
        LISP_CHECK_EQ(chosen->rloc.to_string(), std::string("192.0.2.1"));
    }
    selector.clear();
    LISP_CHECK_EQ(selector.size(), 0u);
}

void test_locator_status_bits_encoding() {
    std::vector<Locator> locators = {
        loc("A", "192.0.2.1", 1, 1, true),   // ordinal 0 -> bit 0
        loc("B", "192.0.2.2", 1, 1, false),  // ordinal 1 -> down
        loc("C", "192.0.2.3", 1, 1, true),   // ordinal 2 -> bit 2
    };
    uint32_t bits = encode_locator_status_bits(locators);
    LISP_CHECK_EQ(bits, 0b101u);  // bits 0 and 2 set

    LispHeader header = make_version_header(1, 2, bits, true);
    LISP_CHECK(header.status_bit(0));
    LISP_CHECK(!header.status_bit(1));
    LISP_CHECK(header.status_bit(2));
    LISP_CHECK(header.l);
}

}  // namespace

void run_rloc_selector_tests() {
    RUN_TEST(test_deterministic_flow_hash);
    RUN_TEST(test_priority_and_255_never_used);
    RUN_TEST(test_exact_weighted_buckets);
    RUN_TEST(test_weighted_distribution_precision);
    RUN_TEST(test_all_zero_weights_degrade_to_equal);
    RUN_TEST(test_weight_zero_locator_skipped_when_others_have_weight);
    RUN_TEST(test_primary_set_failover_degradation);
    RUN_TEST(test_partial_primary_down_uses_only_active_members);
    RUN_TEST(test_registry_selector_and_probe_updates);
    RUN_TEST(test_locator_status_bits_encoding);
}
