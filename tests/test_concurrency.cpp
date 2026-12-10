// SPDX-License-Identifier: MIT
// Verifies lock-free, deterministic concurrent reads of immutable frames.

#include "pppoe/pppoe.hpp"

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

#include "frame_builder.hpp"

using namespace pppoe;
using namespace pppoe_test;

namespace {

struct Expectation {
    std::vector<uint8_t> frame;
    Status status;
    uint16_t session_id;
};

std::vector<Expectation> make_corpus() {
    std::vector<TagSpec> tags{
        TagSpec::service_name({}),
        TagSpec::host_uniq({1, 2, 3, 4}),
        TagSpec::ac_cookie({9, 8, 7}),
        TagSpec::eol()};

    std::vector<Expectation> corpus;
    PppoeFrameBuilder valid;
    valid.set_code(0x09).tags(tags);
    corpus.push_back({valid.build(), Status::Ok, 0});

    PppoeFrameBuilder session;
    session.set_code(0x00).set_session_id(0x7ABC)
        .raw_payload({0xC0, 0x21, 0x09});
    corpus.push_back({session.build(), Status::Ok, 0x7ABC});

    PppoeFrameBuilder bad_sid;
    bad_sid.set_code(0x09).set_session_id(0x0001).tags(tags);
    corpus.push_back(
        {bad_sid.build(), Status::DiscoverySessionIdMustBeZero, 0});

    PppoeFrameBuilder overrun;
    std::vector<uint8_t> evil;
    put_be16(evil, 0x0103);
    put_be16(evil, 0x0FFF);
    evil.push_back(0);
    overrun.set_code(0x09).raw_payload(std::move(evil));
    corpus.push_back({overrun.build(), Status::TagValueTruncated, 0});
    return corpus;
}

}  // namespace

int main() {
    const auto corpus = make_corpus();
    constexpr int kThreads = 16;
    constexpr int kIterations = 200'000;

    std::atomic<int> mismatches{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < kIterations; ++i) {
                const Expectation& item = corpus[(i + t) % corpus.size()];
                ParseResult result = parse_pppoe(item.frame);
                if (result.status != item.status) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
                if (result.ok() &&
                    result.packet.session_id != item.session_id) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();

    if (mismatches.load() != 0) {
        std::fprintf(stderr, "concurrency mismatches: %d\n",
                     mismatches.load());
        return 1;
    }
    std::printf("test_concurrency: %d threads x %d iterations, all "
                "deterministic\n",
                kThreads, kIterations);
    return 0;
}
