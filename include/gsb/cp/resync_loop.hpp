#pragma once

#include "gsb/cp/delta_fifo.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace gsb::cp {

// Thin periodic driver around DeltaFIFO::resync(). The dedup semantics live in
// DeltaFIFO (only cached keys without pending slices receive Sync); this class
// only wakes that logic on a fixed cadence and supports clean shutdown.
class ResyncLoop {
public:
    ResyncLoop(DeltaFIFO& fifo, std::chrono::milliseconds period);
    ~ResyncLoop();

    ResyncLoop(const ResyncLoop&) = delete;
    ResyncLoop& operator=(const ResyncLoop&) = delete;

    void start();
    void stop();
    bool running() const;
    std::uint64_t tickCount() const noexcept;

private:
    void run();

    DeltaFIFO& fifo_;
    std::chrono::milliseconds period_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cond_;
    bool stop_requested_ = false;
    std::atomic<std::uint64_t> ticks_{0};
};

} // namespace gsb::cp
