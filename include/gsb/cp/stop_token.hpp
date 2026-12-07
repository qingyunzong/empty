#pragma once

#include <atomic>

namespace gsb::cp {

// Thread-safe cooperative cancellation flag shared by a run loop, blocking
// Pop and the periodic resync driver.
class StopToken {
public:
    void stop() noexcept { stopped_.store(true, std::memory_order_release); }
    bool stopped() const noexcept { return stopped_.load(std::memory_order_acquire); }
    void reset() noexcept { stopped_.store(false, std::memory_order_release); }

private:
    std::atomic<bool> stopped_{false};
};

} // namespace gsb::cp
