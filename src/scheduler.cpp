#include "vmig/scheduler.hpp"

#include <stdexcept>
#include <utility>

namespace vmig {

PostCopyScheduler::PostCopyScheduler(
    GuestMemory& source,
    TargetMemory& target,
    std::chrono::milliseconds fault_timeout,
    std::chrono::nanoseconds page_delay)
    : source_(source),
      target_(target),
      default_fault_timeout_(
          fault_timeout.count() > 0 ? fault_timeout
                                     : std::chrono::milliseconds{5000}),
      page_delay_(page_delay > std::chrono::nanoseconds::zero()
                      ? page_delay
                      : std::chrono::nanoseconds::zero()),
      stopping_(false),
      completed_(false),
      background_cursor_(0),
      stat_high_requests_{0},
      stat_duplicate_requests_{0},
      stat_high_served_{0},
      stat_background_served_{0},
      stat_late_discarded_{0},
      stat_pages_delivered_{0},
      stat_bytes_transferred_{0},
      stat_fault_timeouts_{0} {}

PostCopyScheduler::~PostCopyScheduler() {
    stop();
}

void PostCopyScheduler::start() {
    if (worker_.joinable()) {
        return;
    }
    stopping_.store(false, std::memory_order_release);
    completed_.store(false, std::memory_order_release);
    worker_ = std::thread([this]() { workerLoop(); });
}

void PostCopyScheduler::stop() {
    stopping_.store(true, std::memory_order_release);
    arrival_cv_.notify_all();
    completion_cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

bool PostCopyScheduler::waitForCompletion(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(completion_mutex_);
    const bool signaled = completion_cv_.wait_for(
        lock, timeout, [this]() {
            return completed_.load(std::memory_order_acquire) ||
                   stopping_.load(std::memory_order_acquire);
        });
    return signaled && completed_.load(std::memory_order_acquire);
}

void PostCopyScheduler::queueFault(PageId page) {
    if (static_cast<std::size_t>(page) >= source_.pageCount()) {
        throw std::out_of_range("fault page id is out of range");
    }
    if (target_.isReceived(page)) {
        return;
    }

    std::lock_guard<std::mutex> lock(queue_mutex_);
    stat_high_requests_.fetch_add(1, std::memory_order_relaxed);
    if (pending_faults_.insert(page).second) {
        high_priority_queue_.push_back(page);
    } else {
        stat_duplicate_requests_.fetch_add(1, std::memory_order_relaxed);
    }
}

bool PostCopyScheduler::requestFault(PageId page, std::chrono::milliseconds timeout) {
    if (static_cast<std::size_t>(page) >= source_.pageCount()) {
        throw std::out_of_range("fault page id is out of range");
    }
    if (target_.isReceived(page)) {
        return true;
    }

    queueFault(page);
    const auto wait_timeout = timeout.count() > 0 ? timeout : default_fault_timeout_;

    std::unique_lock<std::mutex> lock(arrival_mutex_);
    arrival_cv_.wait_for(lock, wait_timeout, [this, page]() {
        return target_.isReceived(page) ||
               stopping_.load(std::memory_order_acquire);
    });

    if (!target_.isReceived(page)) {
        stat_fault_timeouts_.fetch_add(1, std::memory_order_relaxed);
    }
    return target_.isReceived(page);
}

bool PostCopyScheduler::injectLateBackgroundFrame(const PageFrame& frame) {
    if (static_cast<std::size_t>(frame.page_id) >= target_.memory().pageCount()) {
        throw std::out_of_range("background frame page id is out of range");
    }

    const bool delivered = target_.deliverBackground(frame);
    if (delivered) {
        stat_background_served_.fetch_add(1, std::memory_order_relaxed);
        stat_pages_delivered_.fetch_add(1, std::memory_order_relaxed);
        stat_bytes_transferred_.fetch_add(
            frame.payloadBytes(), std::memory_order_relaxed);
        recordDelivery(frame.page_id);
        notifyFaultWaiters();
    } else {
        stat_late_discarded_.fetch_add(1, std::memory_order_relaxed);
    }
    return delivered;
}

std::vector<PageId> PostCopyScheduler::deliveryOrder() const {
    std::lock_guard<std::mutex> lock(order_mutex_);
    return delivery_order_;
}

PostCopySchedulerStats PostCopyScheduler::stats() const {
    PostCopySchedulerStats result;
    result.high_requests = stat_high_requests_.load(std::memory_order_relaxed);
    result.duplicate_fault_requests =
        stat_duplicate_requests_.load(std::memory_order_relaxed);
    result.high_pages_served = stat_high_served_.load(std::memory_order_relaxed);
    result.background_pages_served =
        stat_background_served_.load(std::memory_order_relaxed);
    result.late_background_discarded =
        stat_late_discarded_.load(std::memory_order_relaxed);
    result.pages_delivered = stat_pages_delivered_.load(std::memory_order_relaxed);
    result.bytes_transferred = stat_bytes_transferred_.load(std::memory_order_relaxed);
    result.fault_timeouts = stat_fault_timeouts_.load(std::memory_order_relaxed);
    return result;
}

void PostCopyScheduler::recordDelivery(PageId page) {
    std::lock_guard<std::mutex> lock(order_mutex_);
    delivery_order_.push_back(page);
}

void PostCopyScheduler::notifyFaultWaiters() {
    arrival_cv_.notify_all();
}

void PostCopyScheduler::erasePendingFault(PageId page) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    pending_faults_.erase(page);
}

void PostCopyScheduler::workerLoop() {
    while (!stopping_.load(std::memory_order_acquire)) {
        PageId high_page = 0;
        bool has_high_priority = false;

        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (!high_priority_queue_.empty()) {
                high_page = high_priority_queue_.front();
                high_priority_queue_.pop_front();
                has_high_priority = true;
            }
        }

        if (has_high_priority) {
            servePage(high_page, true);
            continue;
        }

        if (background_cursor_ >= source_.pageCount()) {
            completed_.store(true, std::memory_order_release);
            completion_cv_.notify_all();
            return;
        }

        const PageId background_page = static_cast<PageId>(background_cursor_);
        ++background_cursor_;
        servePage(background_page, false);
    }
}

bool PostCopyScheduler::servePage(PageId page, bool high_priority) {
    if (static_cast<std::size_t>(page) >= source_.pageCount()) {
        erasePendingFault(page);
        notifyFaultWaiters();
        return false;
    }

    if (target_.isReceived(page)) {
        if (!high_priority) {
            stat_late_discarded_.fetch_add(1, std::memory_order_relaxed);
        }
        erasePendingFault(page);
        notifyFaultWaiters();
        return true;
    }

    if (page_delay_ > std::chrono::nanoseconds::zero()) {
        std::this_thread::sleep_for(page_delay_);
    }

    PageFrame frame;
    source_.readFrame(page, frame);
    const TargetMemory::DeliverResult delivery = target_.deliver(frame);

    if (delivery == TargetMemory::DeliverResult::AlreadyReceived) {
        if (!high_priority) {
            stat_late_discarded_.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        stat_pages_delivered_.fetch_add(1, std::memory_order_relaxed);
        stat_bytes_transferred_.fetch_add(frame.payloadBytes(), std::memory_order_relaxed);
        if (high_priority) {
            stat_high_served_.fetch_add(1, std::memory_order_relaxed);
        } else {
            stat_background_served_.fetch_add(1, std::memory_order_relaxed);
        }
        recordDelivery(page);
    }

    if (high_priority) {
        erasePendingFault(page);
    }
    notifyFaultWaiters();
    return true;
}

} // namespace vmig
