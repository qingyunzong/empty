#include <scsiparse/scsiparse.hpp>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace std::chrono;
using namespace scsiparse;

namespace {

constexpr double kRequiredMBps = 1200.0;

#if defined(__GNUC__)
#define SCSIPARSE_BARRIER() asm volatile("" ::: "memory")
#else
#define SCSIPARSE_BARRIER() do {} while (0)
#endif

double to_mib_per_sec(std::uint64_t bytes, nanoseconds elapsed) {
    const double seconds =
        duration_cast<duration<double>>(elapsed).count();
    return (static_cast<double>(bytes) / (1024.0 * 1024.0)) / seconds;
}

template <class FrameBuilder, class ParseFn>
double run_stream(std::size_t frame_size, std::uint64_t target_bytes,
                  FrameBuilder&& build, ParseFn&& parse) {
    // A single contiguous stream of frames, parsed back to back. This mirrors
    // an adapter draining a command/sense queue without per-frame allocation.
    constexpr std::size_t kStreamBytes = 16u * 1024u * 1024u;
    const std::size_t frames = kStreamBytes / frame_size;
    std::vector<std::byte> stream(frames * frame_size);
    for (std::size_t i = 0; i < frames; ++i) {
        build(stream.data() + i * frame_size, frame_size);
    }

    std::uint64_t validated = 0;
    std::size_t sink = 0;
    const auto start = steady_clock::now();
    while (validated < target_bytes) {
        for (std::size_t i = 0; i < frames; ++i) {
            const std::byte* frame = stream.data() + i * frame_size;
            SCSIPARSE_BARRIER();
            if (!parse(frame, frame_size, validated, sink)) {
                std::printf("unexpected parse failure\n");
                return -1.0;
            }
            SCSIPARSE_BARRIER();
        }
    }
    const auto elapsed = steady_clock::now() - start;
    (void)sink;
    return to_mib_per_sec(validated, elapsed);
}

bool parse_cdb_frame(const std::byte* data, std::size_t size,
                     std::uint64_t& validated, std::size_t& sink) {
    auto [view, result] = parse_cdb(data, size);
    if (!result.ok()) {
        return false;
    }
    validated += view.size();
    sink ^= view.size();
    return true;
}

bool parse_sense_frame(const std::byte* data, std::size_t size,
                       std::uint64_t& validated, std::size_t& sink) {
    auto [view, result] = parse_sense(data, size);
    if (!result.ok()) {
        return false;
    }
    validated += view.size();
    sink ^= view.descriptor_count();
    return true;
}

bool bench_cdb() {
    // Worst case for the CDB validator: 32-byte variable CDB carrying the
    // full alignment and length checks. Fixed-length groups are strictly
    // cheaper, so this is a conservative lower bound.
    constexpr std::size_t kFrameSize = 32;
    constexpr std::uint64_t kTargetBytes = 512ull * 1024ull * 1024ull;
    const double mib =
        run_stream(kFrameSize, kTargetBytes,
                   [](const std::byte* dst, std::size_t) {
                       std::byte frame[32]{};
                       frame[0] = std::byte{0x7F};
                       frame[7] = std::byte{24};
                       std::memcpy(const_cast<std::byte*>(dst), frame,
                                   sizeof(frame));
                   },
                   parse_cdb_frame);
    std::printf("CDB (32B variable stream): %8.1f MiB/s\n", mib);
    return mib >= kRequiredMBps;
}

bool bench_sense() {
    // Descriptor-format sense frame with two well-formed TLV descriptors.
    constexpr std::size_t kFrameSize = 24;
    constexpr std::uint64_t kTargetBytes = 512ull * 1024ull * 1024ull;
    const double mib =
        run_stream(kFrameSize, kTargetBytes,
                   [](const std::byte* dst, std::size_t) {
                       std::byte frame[24]{};
                       frame[0] = std::byte{0x72};
                       frame[1] = std::byte{0x03};
                       frame[6] = std::byte{0x00};
                       frame[7] = std::byte{16};
                       for (int d = 0; d < 2; ++d) {
                           frame[8 + d * 8] = std::byte{0x01};
                           frame[9 + d * 8] = std::byte{0x06};
                       }
                       std::memcpy(const_cast<std::byte*>(dst), frame,
                                   sizeof(frame));
                   },
                   parse_sense_frame);
    std::printf("Sense (descriptor stream): %8.1f MiB/s\n", mib);
    return mib >= kRequiredMBps;
}

} // namespace

int main() {
    const bool cdb_ok = bench_cdb();
    const bool sense_ok = bench_sense();
    std::printf("target   : %8.1f MiB/s single core\n", kRequiredMBps);
    if (cdb_ok && sense_ok) {
        std::printf("throughput target met\n");
        return 0;
    }
    std::printf("throughput target NOT met\n");
    return EXIT_FAILURE;
}
