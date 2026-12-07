#include "fluid_sim.hpp"

#include <cstdio>

int main() {
    hpcc::sim::SimConfig config;
    config.base_rtt_ns = 10000;
    config.bottleneck_bw = 10000000000ull;
    config.bdp_max_bytes = 1000000;
    config.ai_step_bytes = 1024;
    config.initial_window_bytes = 4096;

    hpcc::sim::FluidSim sim(config);
    sim.addFlow(hpcc::sim::FlowLifecycle{0, 80});
    sim.addFlow(hpcc::sim::FlowLifecycle{40, 120});
    sim.addFlow(hpcc::sim::FlowLifecycle{80});

    constexpr uint64_t kCycles = 160;
    sim.run(kCycles);

    const hpcc::sim::SimReport report = sim.report();
    std::printf("jain=%.4f ratio=%.3f utilization=%.4f mean_queue_tail=%.1f "
                "max_queue=%.1f\n",
                report.jain_fairness, report.window_max_min_ratio,
                report.link_utilization_tail, report.mean_queue_tail,
                report.max_queue_bytes);
    for (size_t i = 0; i < report.flows.size(); ++i) {
        std::printf("flow%zu mean_window=%.0f rate_bps=%.0f active=%llu\n",
                    i, report.flows[i].mean_window_bytes,
                    report.flows[i].mean_send_rate_bps,
                    static_cast<unsigned long long>(
                        report.flows[i].active_cycles));
    }
    return 0;
}
