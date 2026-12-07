// Minimal embeddable usage example: build a Map-Cache, select an RLOC,
// encode the 8-byte LISP header and evaluate a Map-Version wrap update.
// Build: cmake --build <build> --target lisp_example
#include "lisp/lisp.hpp"

#include <chrono>
#include <cstdio>

using namespace lisp;
using namespace std::chrono_literals;

int main() {
    LispForwarder router;

    router.cache().insert_negative(*IpPrefix::parse("0.0.0.0/0"),
                                   NegativeAction::Drop, 60s, true);
    router.cache().insert_mapping(
        *IpPrefix::parse("10.1.2.0/24"),
        {Locator{*IpAddress::parse("192.0.2.10"), 1, 1, true, "primary"},
         Locator{*IpAddress::parse("198.51.100.20"), 2, 1, true, "backup"}},
        300s, /*map_version=*/4090, /*authoritative=*/true);

    Flow flow;
    flow.src = *IpAddress::parse("192.168.1.10");
    flow.dst = *IpAddress::parse("10.1.2.34");
    flow.src_port = 51000;
    flow.dst_port = 80;
    flow.protocol = 6;

    RouteDecision decision = router.route(*IpAddress::parse("10.1.2.34"), flow);
    if (!decision.should_forward() || decision.locator == nullptr) {
        std::printf("route failed: kind=%d\n", static_cast<int>(decision.kind));
        return 1;
    }

    LispHeader header = router.build_header(decision);
    std::printf("selected RLOC: %s (priority=%u weight=%u)\n",
                decision.locator->rloc.to_string().c_str(),
                static_cast<unsigned>(decision.locator->priority),
                static_cast<unsigned>(decision.locator->weight));
    std::printf("LISP header: %s\n", header.to_hex().c_str());

    // Remote mapping wraps 4095 -> 1 -> 5; peer advertises version 5.
    VersionRelation relation =
        router.observe_peer_version(*IpPrefix::parse("10.1.2.0/24"), 5);
    std::printf("peer version relation after wrap: %d (2 means newer)\n",
                static_cast<int>(relation));
    for (const SmrRequest& request : router.take_pending_smr()) {
        std::printf("SMR refresh for %s: cached=%u observed=%u\n",
                    request.prefix.c_str(),
                    static_cast<unsigned>(request.cached_version),
                    static_cast<unsigned>(request.observed_version));
    }
    return 0;
}
