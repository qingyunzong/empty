#include "csalloc/mock_backend.h"

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

namespace csalloc {
namespace {

// Mirrors the allocator's default 512-byte device alignment so that mock
// segment base addresses satisfy the block alignment requirements.
constexpr std::size_t kHostAlignment = 512U;

void* aligned_host_malloc(std::size_t bytes) {
    void* ptr = nullptr;
    if (posix_memalign(&ptr, kHostAlignment, bytes) != 0) {
        throw std::bad_alloc();
    }
    return ptr;
}

class MockEvent final : public DeviceEvent {
public:
    explicit MockEvent(Stream stream) : stream_(stream) {}

    bool query() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return completed_;
    }

    void complete() {
        std::lock_guard<std::mutex> lock(mutex_);
        completed_ = true;
        condition_.notify_all();
    }

    Stream stream() const { return stream_; }

private:
    Stream stream_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    bool completed_ = false;
};

}  // namespace

struct MockBackend::Impl {
    std::size_t capacity = 0;

    mutable std::mutex mutex;
    std::unordered_map<void*, std::size_t> live;
    std::unordered_map<int64_t, std::vector<std::shared_ptr<MockEvent>>> events;

    std::size_t in_use = 0;
    std::size_t peak = 0;
    std::size_t allocate_calls = 0;
};

MockBackend::MockBackend(std::size_t capacity_bytes)
    : impl_(std::make_unique<Impl>()) {
    impl_->capacity = capacity_bytes;
}

MockBackend::~MockBackend() = default;

void* MockBackend::device_malloc(std::size_t bytes) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->capacity != 0U && impl_->in_use + bytes > impl_->capacity) {
        throw std::bad_alloc();
    }

    void* ptr = aligned_host_malloc(bytes);
    impl_->live.emplace(ptr, bytes);
    impl_->in_use += bytes;
    impl_->peak = std::max(impl_->peak, impl_->in_use);
    impl_->allocate_calls++;
    return ptr;
}

void MockBackend::device_free(void* ptr) noexcept {
    if (ptr == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->live.find(ptr);
    if (it == impl_->live.end()) {
        return;
    }
    impl_->in_use -= it->second;
    impl_->live.erase(it);
    std::free(ptr);
}

std::shared_ptr<DeviceEvent> MockBackend::record_event(Stream stream) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto event = std::make_shared<MockEvent>(stream);
    impl_->events[stream.id].push_back(event);
    return event;
}

void MockBackend::complete_stream(Stream stream) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->events.find(stream.id);
    if (it == impl_->events.end()) {
        return;
    }
    for (auto& event : it->second) {
        event->complete();
    }
    impl_->events.erase(it);
}

void MockBackend::complete_all() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto& entry : impl_->events) {
        for (auto& event : entry.second) {
            event->complete();
        }
    }
    impl_->events.clear();
}

std::size_t MockBackend::bytes_in_use() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->in_use;
}

std::size_t MockBackend::peak_bytes_in_use() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->peak;
}

std::size_t MockBackend::live_allocations() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->live.size();
}

std::size_t MockBackend::total_allocate_calls() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->allocate_calls;
}

}  // namespace csalloc
