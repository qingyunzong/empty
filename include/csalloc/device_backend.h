#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace csalloc {

// Logical device stream identifier. Only the numeric id matters to the
// caching allocator; real runtimes (CUDA/HIP/...) wrap their own handle.
struct Stream {
    int64_t id = 0;

    bool operator==(const Stream& other) const noexcept { return id == other.id; }
    bool operator!=(const Stream& other) const noexcept { return id != other.id; }
};

// Abstraction of a synchronisation event inserted on a device stream.
// Concrete runtimes implement this over cudaEvent_t / hipEvent_t / ...
class DeviceEvent {
public:
    virtual ~DeviceEvent() = default;

    // True once the event (and all stream work preceding it) has completed.
    virtual bool query() const = 0;
};

// Low-level device memory/runtime interface. An embedding runtime supplies an
// implementation that forwards to its accelerator driver. The allocator never
// calls any third-party API directly.
class DeviceBackend {
public:
    virtual ~DeviceBackend() = default;

    // Allocate `bytes` of physically contiguous device memory. Must throw
    // std::bad_alloc (or a derived exception) when the device is out of memory.
    virtual void* device_malloc(std::size_t bytes) = 0;

    // Release a range previously returned by device_malloc.
    virtual void device_free(void* ptr) noexcept = 0;

    // Insert a completion event into `stream`; all work enqueued before this
    // call must be visible as complete once the event fires.
    virtual std::shared_ptr<DeviceEvent> record_event(Stream stream) = 0;
};

}  // namespace csalloc
