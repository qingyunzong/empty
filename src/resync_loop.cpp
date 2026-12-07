#include "gsb/cp/resync_loop.hpp"

namespace gsb::cp {

ResyncLoop::ResyncLoop(DeltaFIFO& fifo, std::chrono::milliseconds period)
    : fifo_(fifo), period_(period) {}

ResyncLoop::~ResyncLoop() {
    stop();
}

void ResyncLoop::start() {
    if (thread_.joinable()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_requested_ = false;
    }
    thread_ = std::thread([this] { run(); });
}

void ResyncLoop::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_requested_ = true;
    }
    cond_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

bool ResyncLoop::running() const {
    return thread_.joinable();
}

std::uint64_t ResyncLoop::tickCount() const noexcept {
    return ticks_.load(std::memory_order_acquire);
}

void ResyncLoop::run() {
    while (true) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const bool stopped = cond_.wait_for(lock, period_, [this] {
                return stop_requested_;
            });
            if (stopped) {
                return;
            }
        }
        fifo_.resync();
        ticks_.fetch_add(1, std::memory_order_release);
    }
}

} // namespace gsb::cp
