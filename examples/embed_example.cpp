// Minimal embedding example: implement DeviceBackend for a real runtime and
// drive the allocator from two asynchronous streams with a cross-stream
// hand-off. The MockBackend stands in for CUDA/HIP here so the file runs on a
// plain host toolchain.
#include <csalloc/caching_allocator.h>
#include <csalloc/mock_backend.h>

#include <iostream>

int main() {
    csalloc::MockBackend backend;
    csalloc::AllocatorConfig config =
        csalloc::AllocatorConfig::with_max_split_mb(2.0);
    csalloc::CachingAllocator allocator(backend, config, &std::cout);

    const csalloc::Stream compute{1};
    const csalloc::Stream comm{2};

    void* tensor = allocator.allocate(4 * 1024 * 1024, compute);

    // The comm stream consumes the tensor after the compute stream produced it.
    allocator.record_stream(tensor, comm);

    // Safe to release from the compute side: the block stays in limbo until
    // the comm-stream event completes.
    allocator.deallocate(tensor);
    std::cout << allocator.stats_string() << '\n';

    backend.complete_stream(comm);
    allocator.process_events();
    std::cout << allocator.stats_string() << '\n';

    allocator.empty_cache();
    return 0;
}
