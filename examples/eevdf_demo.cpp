#include "eevdf/eevdf.hpp"

#include <array>
#include <iostream>

int main() {
    eevdf::Scheduler scheduler;
    const std::array<eevdf::Weight, 3> weights{1, 2, 3};
    std::array<eevdf::TaskId, 3> ids{};

    for (std::size_t i = 0; i < weights.size(); ++i) {
        eevdf::TaskSpec spec;
        spec.weight = weights[i];
        spec.slice_ns = 4'000'000;
        ids[i] = scheduler.add_task(spec);
    }

    constexpr eevdf::DurationNs tick_ns = 1'000'000;
    for (int step = 0; step < 20'000; ++step) {
        eevdf::TaskId selected = *scheduler.select();
        scheduler.run_for(selected, tick_ns);
    }
    scheduler.validate();

    eevdf::DurationNs total = 0;
    std::array<eevdf::DurationNs, 3> cpu{};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        cpu[i] = scheduler.snapshot(ids[i]).cpu_ns;
        total += cpu[i];
    }

    std::cout << "EEVDF weighted share demo (20 s simulated):\n";
    for (std::size_t i = 0; i < weights.size(); ++i) {
        std::cout << "  weight=" << weights[i]
                  << " cpu=" << cpu[i] << " ns"
                  << " share=" << static_cast<double>(cpu[i]) / static_cast<double>(total)
                  << " expected=" << static_cast<double>(weights[i]) / 6.0 << '\n';
    }
    return 0;
}
