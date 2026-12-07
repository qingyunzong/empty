// Self-contained deterministic walkthrough of the FRER module API.
// Build: see CMakeLists.txt target frer_demo, or
//   g++ -std=c++17 -Iinclude examples/frer_demo.cpp src/*.cpp -o frer_demo

#include "frer/frer.hpp"

#include <cstdio>
#include <vector>

static void printTag(const frer::RTag& tag) {
    const std::vector<uint8_t> bytes = tag.encode();
    std::printf("    R-TAG bytes:");
    for (uint8_t byte : bytes) {
        std::printf(" %02X", static_cast<unsigned>(byte));
    }
    std::printf("  (seq=0x%04X)\n", static_cast<unsigned>(tag.sequence));
}

int main() {
    std::printf("FRER module demo - IEEE 802.1CB-2017\n\n");

    // 1) Sender: one sequence per original frame, identical replicas on
    //    two physically disjoint paths.
    std::printf("[1] Sender R-TAG generation + multi-path replication\n");
    frer::FrerTransmitter tx(0xFFFE);
    const std::vector<frer::Replica> replicas = tx.fanOut({1, 2});
    printTag(frer::RTag::make(replicas[0].sequence));
    std::printf("    path %u and path %u both carry seq 0x%04X\n\n",
                replicas[0].pathId, replicas[1].pathId,
                static_cast<unsigned>(replicas[0].sequence));

    // 2) Vector recovery across the 0xFFFE -> 0x0002 wrap with reordering.
    std::printf("[2] Vector recovery: wrap + out-of-order duplicate elimination\n");
    frer::VectorRecoveryConfig vcfg;
    vcfg.historyLength = 16;
    frer::VectorRecovery vr(vcfg);
    const uint16_t events[] = {0xFFFE, 0xFFFE, 0x0002, 0xFFFF, 0xFFFF,
                               0x0000, 0x0000, 0x0001, 0x0001, 0x0002};
    for (uint16_t seq : events) {
        const frer::RecoveryResult result = vr.process(seq);
        std::printf("    seq 0x%04X -> %s (delta=%d)\n",
                    static_cast<unsigned>(seq), result.verdictName(),
                    result.delta);
    }
    std::printf("    totals: passed=%llu duplicates=%llu OOO=%llu\n\n",
                static_cast<unsigned long long>(vr.counters().passed),
                static_cast<unsigned long long>(
                    vr.counters().duplicateDiscards),
                static_cast<unsigned long long>(
                    vr.counters().outOfOrderPassed));

    // 3) Timeout watchdog returns the instance to TakeAny.
    std::printf("[3] Timeout reset back to TakeAny\n");
    frer::VectorRecoveryConfig tcfg;
    tcfg.historyLength = 8;
    tcfg.resetTicks = 2;
    frer::VectorRecovery timed(tcfg);
    timed.process(100);
    std::printf("    after anchor: TakeAny=%d RemainingTicks=%u\n",
                timed.TakeAny() ? 1 : 0, timed.RemainingTicks());
    timed.tick();
    const bool timeout = timed.tick();
    std::printf("    two idle ticks -> timeout=%d TakeAny=%d timeouts=%llu\n\n",
                timeout ? 1 : 0, timed.TakeAny() ? 1 : 0,
                static_cast<unsigned long long>(timed.counters().timeouts));

    // 4) Latent error detection: healthy balance then one path cut.
    std::printf("[4] Latent error detection: single-path fiber cut\n");
    frer::LatentErrorConfig lcfg;
    lcfg.paths = 2;
    lcfg.testPeriodTicks = 1;
    lcfg.baselinePeriodTicks = 100000;
    lcfg.differenceThreshold = 5;
    lcfg.requiredConsecutiveTests = 3;
    frer::LatentErrorDetector led(lcfg);
    led.setAlarmCallback([](const frer::LatentErrorStatus& s) {
        std::printf("    !!! ALARM: redundant path latent failure "
                    "(deviation=%lld)\n",
                    static_cast<long long>(s.deviation));
    });

    frer::VectorRecovery stream(vcfg);
    for (uint16_t seq = 0; seq < 20; ++seq) { // healthy dual path
        stream.process(seq);
        stream.process(seq);
    }
    led.observe(stream.counters());
    led.refreshBaseline();

    // Path B is cut: only path-A copies arrive. The first cycle lands exactly
    // on the threshold (deviation == 5, strict ">" keeps it normal); the
    // next three cycles are consecutive violations and latch the alarm.
    for (int cycle = 0; cycle < 4; ++cycle) {
        for (int i = 0; i < 5; ++i) {
            stream.process(static_cast<uint16_t>(40 + cycle * 5 + i));
        }
        led.observe(stream.counters());
        const frer::LatentEvent event = led.tick();
        std::printf("    cut cycle %d: event=%s deviation=%lld alarm=%d\n",
                    cycle + 1, frer::toString(event),
                    static_cast<long long>(led.status().deviation),
                    led.alarmActive() ? 1 : 0);
    }
    std::printf("    alarm latched: %d (callbacks fire on rising edge)\n",
                led.alarmActive() ? 1 : 0);
    led.resetLatentError();
    std::printf("    after LatentErrorReset: alarm=%d resets=%llu\n",
                led.alarmActive() ? 1 : 0,
                static_cast<unsigned long long>(
                    led.status().latentErrorResets));

    std::printf("\nDemo completed.\n");
    return 0;
}
