#pragma once

#include <cstddef>
#include <memory>

#include "csalloc/device_backend.h"

namespace csalloc {

// Deterministic host-memory backend used for embedding tests and as a
// reference implementation. Events are manual: a test (or a runtime shim)
// completes them with complete_stream()/complete_all(), which makes every
// cross-stream ordering scenario reproducible without real hardware.
class MockBackend : public DeviceBackend {
public:
    // `capacity_bytes` == 0 means unbounded device memory.
    explicit MockBackend(std::size_t capacity_bytes = 0);
    ~MockBackend() override;

    void* device_malloc(std::size_t bytes) override;
    void device_free(void* ptr) noexcept override;
    std::shared_ptr<DeviceEvent> record_event(Stream stream) override;

    // Mark every outstanding event of `stream` as completed and wake waiters.
    void complete_stream(Stream stream);

    // Complete all outstanding events on every stream.
    void complete_all();

    std::size_t bytes_in_use() const;
    std::size_t peak_bytes_in_use() const;
    std::size_t live_allocations() const;
    std::size_t total_allocate_calls() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace csalloc
