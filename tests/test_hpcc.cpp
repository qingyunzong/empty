#include "hpcc/hpcc.h"
#include "fluid_sim.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string& message) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", message.c_str());
    }
}

void checkNear(double actual, double expected, double tolerance,
               const std::string& message) {
    check(std::fabs(actual - expected) <= tolerance,
          message + " (actual=" + std::to_string(actual)
              + " expected=" + std::to_string(expected) + ")");
}

hpcc::Config makeConfig() {
    hpcc::Config config;
    config.base_rtt_ns = 10000;
    config.eta = 1.0;
    config.alpha = 1.0;
    config.max_stage = 5;
    config.w_min_bytes = 1000;
    config.bdp_max_bytes = 200000;
    config.ai_step_bytes = 100;
    config.initial_window_bytes = 10000;
    return config;
}

void testTelemetryFormula() {
    hpcc::HpccEngine engine(makeConfig());

    hpcc::IntHop first{1, 1000, 10000, 10000, 1000000000ull};
    hpcc::AckDecision d1 = engine.onAck(&first, 1, 1);
    check(d1.accepted, "first ACK accepted");
    check(d1.degrade_flags == hpcc::kHopAdded, "first hop is added");

    hpcc::IntHop second{1, 1100, 20000, 11000, 100000000ull};
    hpcc::AckDecision d2 = engine.onAck(&second, 1, 2);
    check(d2.accepted, "second ACK accepted");
    checkNear(d2.u_max, 11.0, 1e-12, "u_max matches hand calculation");
    checkNear(d2.u_smoothed, 11.0, 1e-12, "alpha=1 follows u_max");
    checkNear(d2.window_bytes, 1000.0, 1e-9, "window clamps to W_min");
    check(d2.ref_synced, "new sequence syncs reference window");
    check(d2.overloaded, "u_max >= eta is congestion");
    check(engine.referenceWindowBytes() == 1000, "Wc clamped after sync");
}

void testEwma() {
    hpcc::Config config = makeConfig();
    config.alpha = 0.5;
    hpcc::HpccEngine engine(config);

    hpcc::IntHop samples[3] = {
        hpcc::IntHop{1, 0, 0, 10000, 1000000000ull},
        hpcc::IntHop{1, 500, 0, 11000, 1000000000ull},
        hpcc::IntHop{1, 1000, 0, 12000, 1000000000ull},
    };

    (void)engine.onAck(&samples[0], 1, 1);
    hpcc::AckDecision d2 = engine.onAck(&samples[1], 1, 2);
    hpcc::AckDecision d3 = engine.onAck(&samples[2], 1, 3);

    checkNear(d2.u_max, 0.5, 1e-12, "second sample utilization 0.5");
    checkNear(d3.u_max, 0.5, 1e-12, "third sample utilization 0.5");
    checkNear(d2.u_smoothed, 0.25, 1e-12, "first EWMA update averages");
    checkNear(d3.u_smoothed, 0.375, 1e-12, "second EWMA update matches 0.375");
}

void testWindowFreezeAndRecompute() {
    hpcc::Config config = makeConfig();
    config.alpha = 1.0;
    hpcc::HpccEngine engine(config);

    hpcc::IntHop low_load{1, 0, 0, 10000, 1000000000ull};
    engine.onAck(&low_load, 1, 1);
    hpcc::IntHop low_load2{1, 1, 0, 20000, 1000000000ull};
    hpcc::AckDecision d2 = engine.onAck(&low_load2, 1, 2);
    check(d2.ref_synced, "seq 2 syncs reference");
    double frozen_reference = static_cast<double>(engine.referenceWindowBytes());

    hpcc::IntHop congested{1, 5001, 0, 21000, 1000000000ull};
    hpcc::AckDecision duplicate1 = engine.onAck(&congested, 1, 2);
    check(!duplicate1.ref_synced, "duplicate seq does not sync");
    checkNear(static_cast<double>(engine.referenceWindowBytes()), frozen_reference, 0.0,
              "reference frozen on duplicate ACK");
    check(engine.windowBytes() != engine.referenceWindowBytes(),
          "fast reaction changes W while Wc stays frozen");

    hpcc::AckDecision forced = engine.onAck(&congested, 1, 2, true);
    check(forced.ref_synced, "force recompute syncs reference");
    check(engine.referenceWindowBytes() == engine.windowBytes(),
          "force recompute copies W into Wc");

    hpcc::AckDecision next = engine.onAck(&congested, 1, 3);
    check(next.ref_synced, "larger sequence syncs reference");
}

void testProbeStage() {
    hpcc::Config config = makeConfig();
    config.alpha = 1.0;
    config.max_stage = 3;
    hpcc::HpccEngine engine(config);

    hpcc::IntHop sample{1, 0, 0, 10000, 1000000000ull};
    engine.onAck(&sample, 1, 1);

    hpcc::IntHop relaxed{1, 1, 0, 20000, 1000000000ull};
    uint32_t final_stage = 0;
    for (uint64_t seq = 2; seq <= 8; ++seq) {
        hpcc::AckDecision d = engine.onAck(&relaxed, 1, seq);
        check(!d.overloaded, "relaxed ACK is not overloaded");
        final_stage = d.stage;
    }
    check(final_stage == 2, "probe stage grows after max_stage calm updates");

    hpcc::IntHop congested{1, 50001, 0, 21000, 1000000000ull};
    hpcc::AckDecision cut = engine.onAck(&congested, 1, 9);
    check(cut.overloaded, "saturated link reports overload");
    check(cut.stage == 0, "congestion resets probe stage");
}

void testClamps() {
    hpcc::Config config = makeConfig();
    config.w_min_bytes = 2000;
    config.bdp_max_bytes = 50000;
    config.initial_window_bytes = 30000;
    config.alpha = 1.0;
    hpcc::HpccEngine engine(config);

    hpcc::IntHop sample{1, 0, 0, 10000, 1000000000ull};
    engine.onAck(&sample, 1, 1);

    hpcc::IntHop busy{1, 9999999, 0, 11000, 1000000000ull};
    hpcc::AckDecision down = engine.onAck(&busy, 1, 2);
    check(std::fabs(down.window_bytes - 2000.0) <= 1e-9,
          "lower clamp W_min holds");

    hpcc::HpccEngine idle(config);
    idle.onAck(&sample, 1, 1);
    hpcc::IntHop empty{1, 1, 0, 20000, 1000000000ull};
    for (uint64_t seq = 2; seq < 40; ++seq) {
        idle.onAck(&empty, 1, seq);
    }
    check(idle.windowBytes() == config.bdp_max_bytes,
          "upper clamp BDP_max holds");
}

void testWraparound() {
    hpcc::Config config = makeConfig();
    config.alpha = 1.0;
    config.timestamp_mask = 0xFFFF;
    config.tx_counter_mask = 0xFFFF;
    hpcc::HpccEngine engine(config);

    hpcc::IntHop first{1, 65530, 100, 65530, 1000000000ull};
    engine.onAck(&first, 1, 1);
    hpcc::IntHop wrapped{1, 10, 100, 10, 1000000000ull};
    hpcc::AckDecision d = engine.onAck(&wrapped, 1, 2);

    check((d.degrade_flags & hpcc::kTimestampWrap) != 0, "timestamp wrap flagged");
    check((d.degrade_flags & hpcc::kCounterWrap) != 0, "tx counter wrap flagged");
    checkNear(d.u_max, 1.01, 1e-9, "masked deltas survive wraparound");
}

void testZeroDelta() {
    hpcc::Config config = makeConfig();
    config.alpha = 1.0;
    hpcc::HpccEngine engine(config);

    hpcc::IntHop first{1, 1000, 0, 10000, 1000000000ull};
    engine.onAck(&first, 1, 1);
    hpcc::IntHop second{1, 1500, 0, 11000, 1000000000ull};
    hpcc::AckDecision d2 = engine.onAck(&second, 1, 2);
    checkNear(d2.u_max, 0.5, 1e-12, "baseline rate is 500 MB/s");

    hpcc::IntHop same_time{1, 1999, 0, 11000, 1000000000ull};
    hpcc::AckDecision d3 = engine.onAck(&same_time, 1, 3);
    check((d3.degrade_flags & hpcc::kZeroDeltaTime) != 0,
          "zero timestamp delta flagged");
    checkNear(d3.u_max, 0.5, 1e-12, "zero delta reuses previous tx rate");
    check(engine.stats().zero_dt_events == 1, "zero delta stat recorded");
}

void testHopChanges() {
    hpcc::Config config = makeConfig();
    config.max_hops = 4;
    config.alpha = 1.0;
    hpcc::HpccEngine engine(config);

    hpcc::IntHop one_hop{1, 0, 0, 10000, 1000000000ull};
    engine.onAck(&one_hop, 1, 1);

    hpcc::IntHop two_hops[2] = {
        hpcc::IntHop{1, 100, 0, 11000, 1000000000ull},
        hpcc::IntHop{2, 0, 0, 11000, 500000000ull},
    };
    hpcc::AckDecision added = engine.onAck(two_hops, 2, 2);
    check((added.degrade_flags & hpcc::kHopAdded) != 0, "new hop flagged");
    check(engine.trackedHops() == 2, "two hops tracked");

    hpcc::IntHop remaining{2, 1000, 0, 12000, 500000000ull};
    hpcc::AckDecision removed = engine.onAck(&remaining, 1, 3);
    check((removed.degrade_flags & hpcc::kHopRemoved) != 0,
          "disappearing hop flagged");
    check(engine.trackedHops() == 1, "stale hop pruned");

    hpcc::IntHop duplicates[2] = {
        hpcc::IntHop{2, 1100, 0, 13000, 500000000ull},
        hpcc::IntHop{2, 1200, 0, 13000, 500000000ull},
    };
    hpcc::AckDecision dup = engine.onAck(duplicates, 2, 4);
    check((dup.degrade_flags & hpcc::kDuplicateHop) != 0,
          "duplicate hop id flagged");
    check(dup.valid_hops == 1, "duplicate tuple counted once");
}

void testMalformedInt() {
    hpcc::HpccEngine engine(makeConfig());

    hpcc::AckDecision empty = engine.onAck(nullptr, 0, 1);
    check(!empty.accepted, "null INT rejected");
    check(empty.degrade_flags == hpcc::kEmptyInt, "empty INT flag set");

    hpcc::IntHop bad_bandwidth{1, 0, 0, 10000, 0};
    hpcc::AckDecision zero_bw = engine.onAck(&bad_bandwidth, 1, 2);
    check(!zero_bw.accepted, "zero bandwidth rejected");
    check((zero_bw.degrade_flags & hpcc::kZeroBandwidth) != 0,
          "zero bandwidth flagged");
    check(engine.windowBytes() == 10000, "rejected ACK leaves window untouched");
    check(engine.stats().acks_rejected == 2, "rejections counted");

    hpcc::IntHop valid{1, 0, 0, 10000, 1000000000ull};
    hpcc::AckDecision recovered = engine.onAck(&valid, 1, 3);
    check(recovered.accepted, "valid INT recovers after malformed frames");
}

void testBottleneckSelection() {
    hpcc::Config config = makeConfig();
    config.alpha = 1.0;
    hpcc::HpccEngine engine(config);

    hpcc::IntHop initial[2] = {
        hpcc::IntHop{1, 0, 0, 10000, 2000000000ull},
        hpcc::IntHop{2, 0, 0, 10000, 1000000000ull},
    };
    engine.onAck(initial, 2, 1);

    hpcc::IntHop second[2] = {
        hpcc::IntHop{1, 200, 0, 20000, 2000000000ull},
        hpcc::IntHop{2, 100, 20000, 20000, 1000000000ull},
    };
    engine.onAck(second, 2, 2);

    hpcc::IntHop third[2] = {
        hpcc::IntHop{1, 400, 0, 30000, 2000000000ull},
        hpcc::IntHop{2, 200, 10000, 30000, 1000000000ull},
    };
    hpcc::AckDecision d = engine.onAck(third, 2, 3);
    checkNear(d.u_max, 1.01, 1e-12, "slowest bottleneck determines u_max");
}

void testLossHandler() {
    hpcc::HpccEngine engine(makeConfig());
    hpcc::IntHop sample{1, 0, 0, 10000, 1000000000ull};
    engine.onAck(&sample, 1, 1);

    uint64_t before = engine.windowBytes();
    double after = engine.onLoss(2);
    check(after == static_cast<double>(before) * 0.5, "loss halves window");
    check(engine.referenceWindowBytes() == engine.windowBytes(),
          "loss syncs reference window");
    check(engine.lastUpdateSeq() == 2, "loss advances last_update_seq");
    check(engine.stage() == 0, "loss resets probe stage");
}

hpcc::sim::SimConfig makeSimConfig() {
    hpcc::sim::SimConfig config;
    config.base_rtt_ns = 10000;
    config.step_ns = 100;
    config.bottleneck_bw = 10000000000ull;
    config.w_min_bytes = 4096;
    config.bdp_max_bytes = 1000000;
    config.ai_step_bytes = 1024;
    config.initial_window_bytes = 4096;
    config.max_stage = 5;
    return config;
}

void printReport(const hpcc::sim::SimReport& report) {
    std::printf("  cycles=%llu jain=%.4f ratio=%.3f util=%.4f "
                "meanQ=%.1f maxQtail=%.1f maxQ=%.1f BDP=%.0f\n",
                static_cast<unsigned long long>(report.cycles),
                report.jain_fairness, report.window_max_min_ratio,
                report.link_utilization_tail, report.mean_queue_tail,
                report.max_queue_tail, report.max_queue_bytes, 100000.0);
}

void testFairnessAndQueue() {
    hpcc::sim::FluidSim sim(makeSimConfig());
    constexpr size_t kFlowCount = 4;
    for (size_t i = 0; i < kFlowCount; ++i) {
        sim.addFlow();
    }
    sim.run(160);
    hpcc::sim::SimReport report = sim.report();
    printReport(report);

    check(report.jain_fairness >= 0.99, "Jain fairness converges near one");
    check(report.window_max_min_ratio <= 1.10,
          "steady-state windows are balanced");
    check(report.mean_queue_tail < 15000.0, "tail mean queue approaches zero");
    check(report.max_queue_tail < 60000.0, "tail queue microbursts stay bounded");
    check(report.link_utilization_tail >= 0.90,
          "bottleneck link stays highly utilized");

    double total_window = 0.0;
    for (const hpcc::sim::FlowReport& flow : report.flows) {
        total_window += flow.mean_window_bytes;
    }
    check(total_window < 130000.0, "aggregate in-flight stays near one BDP");
}

void testDynamicStartStop() {
    hpcc::sim::FluidSim sim(makeSimConfig());
    sim.addFlow(hpcc::sim::FlowLifecycle{0, 80});
    sim.addFlow(hpcc::sim::FlowLifecycle{40, 120});
    sim.addFlow(hpcc::sim::FlowLifecycle{80});
    sim.run(160);
    hpcc::sim::SimReport report = sim.report();
    printReport(report);

    check(report.jain_fairness >= 0.985, "remaining flows re-converge fairly");
    check(report.window_max_min_ratio <= 1.12,
          "dynamic arrivals/departures rebalance windows");
    check(report.mean_queue_tail < 15000.0, "queue drains after flow changes");
    check(report.link_utilization_tail >= 0.88,
          "active flows reclaim freed capacity");
}

void testMultiHopBottleneck() {
    hpcc::sim::SimConfig config = makeSimConfig();
    config.access_hop_count = 2;
    hpcc::sim::FluidSim sim(config);
    for (size_t i = 0; i < 3; ++i) {
        sim.addFlow();
    }
    sim.run(140);
    hpcc::sim::SimReport report = sim.report();
    printReport(report);

    check(report.jain_fairness >= 0.99, "multi-hop paths converge fairly");
    check(report.mean_queue_tail < 15000.0, "multi-hop queue approaches zero");
    check(report.link_utilization_tail >= 0.90,
          "slowest hop dominates utilization");
}

void testMalformedInjection() {
    hpcc::sim::FluidSim sim(makeSimConfig());
    size_t flow = sim.addFlow();
    sim.addFlow();
    sim.run(20);

    uint64_t before = sim.engine(flow).windowBytes();
    hpcc::IntHop bad_hop{7, 1, 0, 1000, 0};
    hpcc::AckDecision rejected = sim.injectAck(flow, &bad_hop, 1, 999);
    check(!rejected.accepted, "injected malformed INT rejected in live sim");
    check((rejected.degrade_flags & hpcc::kZeroBandwidth) != 0,
          "live malformed INT carries degrade flag");
    check(sim.engine(flow).windowBytes() == before,
          "malformed INT does not perturb window state");

    hpcc::IntHop good_hop{7, 1, 0, 1000, 1000000000ull};
    hpcc::AckDecision recovered = sim.injectAck(flow, &good_hop, 1, 1000);
    check(recovered.accepted, "stream recovers after malformed injection");

    sim.run(120);
    hpcc::sim::SimReport report = sim.report();
    check(report.mean_queue_tail < 15000.0,
          "convergence unaffected by malformed injection");
}

}  // namespace

int main() {
    testTelemetryFormula();
    testEwma();
    testWindowFreezeAndRecompute();
    testProbeStage();
    testClamps();
    testWraparound();
    testZeroDelta();
    testHopChanges();
    testMalformedInt();
    testBottleneckSelection();
    testLossHandler();
    testFairnessAndQueue();
    testDynamicStartStop();
    testMultiHopBottleneck();
    testMalformedInjection();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
