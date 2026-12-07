#include "seccomp_unotify/supervisor.hpp"

#include <poll.h>

#include <cerrno>
#include <chrono>
#include <utility>

namespace seccomp_unotify {

namespace {

constexpr int kPollEvents = POLLIN;

} // namespace

Supervisor::Supervisor(std::unique_ptr<IUnotifyTransport> transport,
                       SupervisorConfig config)
    : config_(config), coordinator_(std::move(transport)) {
    if (config_.worker_threads == 0U) {
        config_.worker_threads = 1U;
    }
    if (config_.recv_poll_timeout_ms <= 0) {
        config_.recv_poll_timeout_ms = 100;
    }
}

Supervisor::~Supervisor() {
    stop();
}

void Supervisor::setHandler(NotificationHandler handler) {
    handler_ = std::move(handler);
}

Status Supervisor::start() {
    if (running_.load()) {
        return Status::fromErrno(EBUSY);
    }
    running_.store(true, std::memory_order_release);

    receiver_ = std::thread([this] { receiverLoop(); });
    workers_.reserve(config_.worker_threads);
    for (unsigned int i = 0; i < config_.worker_threads; ++i) {
        workers_.emplace_back([this] { workerLoop(); });
    }
    return Status::success();
}

void Supervisor::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        // start() was never called or stop() already ran; still ensure the
        // coordinator disconnect cleanup happens once.
        (void)coordinator_.shutdown(config_.shutdown_errno);
        return;
    }

    queue_cv_.notify_all();

    if (receiver_.joinable()) {
        receiver_.join();
    }

    // Workers drain the queue before observing the stopped flag.
    queue_cv_.notify_all();
    for (std::thread& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    workers_.clear();

    // Any notification still SENT (handler chose not to reply, or the tracee
    // died without a terminal transition) is released with ENOSYS and the
    // listener is closed.
    (void)coordinator_.shutdown(config_.shutdown_errno);
}

bool Supervisor::running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

size_t Supervisor::handledCount() const noexcept {
    return handled_.load(std::memory_order_acquire);
}

size_t Supervisor::queuedCount() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return queue_.size();
}

bool Supervisor::waitForHandled(size_t target, int timeout_ms) {
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    std::unique_lock<std::mutex> lock(count_mutex_);
    return count_cv_.wait_until(
        lock, deadline,
        [this, target] { return handled_.load(std::memory_order_acquire) >= target; });
}

void Supervisor::receiverLoop() {
    while (running_.load(std::memory_order_acquire)) {
        const int fd = coordinator_.transport().listenerFd();
        if (fd < 0) {
            break;
        }

        struct pollfd poll_descriptor;
        poll_descriptor.fd = fd;
        poll_descriptor.events = static_cast<short>(kPollEvents);
        poll_descriptor.revents = 0;

        const int poll_result =
            ::poll(&poll_descriptor, 1, config_.recv_poll_timeout_ms);
        if (poll_result < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (poll_result == 0) {
            continue;
        }
        if ((poll_descriptor.revents & static_cast<short>(POLLIN)) == 0) {
            if ((poll_descriptor.revents &
                 static_cast<short>(POLLHUP | POLLERR | POLLNVAL)) != 0) {
                break;
            }
            continue;
        }

        Notification notification;
        Status received = coordinator_.recv(notification);
        if (!received.ok()) {
            if (received.code() == EINTR || received.code() == EAGAIN) {
                continue;
            }
            // Listener closed or fatal transport error: stop intake.
            break;
        }

        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            queue_.push_back(std::move(notification));
        }
        queue_cv_.notify_one();
    }
}

void Supervisor::workerLoop() {
    for (;;) {
        Notification notification;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this] {
                return !queue_.empty() ||
                       !running_.load(std::memory_order_acquire);
            });
            if (queue_.empty()) {
                return;
            }
            notification = std::move(queue_.front());
            queue_.pop_front();
        }

        HandlerContext context(coordinator_, std::move(notification));
        if (handler_) {
            handler_(context);
        }

        handled_.fetch_add(1, std::memory_order_acq_rel);
        count_cv_.notify_all();
    }
}

} // namespace seccomp_unotify
