// Minimal embedding demo: a zero-copy telemetry producer and a consumer that
// drains records via scatter-gather views without an extra payload copy.
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "kfifo/kfifo_record.hpp"

int main() {
    constexpr std::size_t kCapacity = 4096;
    kfifo::KfifoRecord<2> telemetry(kCapacity);

    struct Event {
        std::uint32_t id;
        std::uint32_t value;
    };

    for (std::uint32_t i = 0; i < 8; ++i) {
        const Event event{i, i * 100U};

        kfifo::MutableScatterView slot =
            telemetry.reserve_record(sizeof(Event));
        if (slot.empty()) {
            std::printf("ring full, event %u dropped\n", i);
            continue;
        }
        bool copied =
            kfifo::copy_in(slot, &event, sizeof(Event));
        if (!copied) {
            telemetry.cancel_record();
            continue;
        }
        telemetry.commit_record(slot);
    }

    std::size_t drained = telemetry.drain(
        [](kfifo::ConstScatterView view) {
            Event event{};
            if (view.size() != sizeof(Event) ||
                !kfifo::copy_out(&event, sizeof(event), view)) {
                return false;
            }
            std::printf("event id=%u value=%u (segments=%zu)\n", event.id,
                        event.value, view.segments_count());
            return true;
        });

    std::printf("drained %zu records, ring empty=%d\n", drained,
                telemetry.empty() ? 1 : 0);
    return 0;
}
