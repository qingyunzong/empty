#ifndef PERFCOLLECT_PERF_EVENT_HPP
#define PERFCOLLECT_PERF_EVENT_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace perfcollect {

// Values match the Linux perf_event record types used by this library.
enum class PerfRecordType : std::uint32_t {
    Lost = 2,
    Comm = 3,
    Exit = 4,
    Fork = 7,
    Sample = 9,
    Mmap2 = 10,
};

// perf_event_header is exactly eight bytes on every supported perf ABI.
struct PerfEventHeader {
    std::uint32_t type;
    std::uint16_t misc;
    std::uint16_t size;
};

static_assert(sizeof(PerfEventHeader) == 8, "perf_event_header must be 8 bytes");
static_assert(offsetof(PerfEventHeader, type) == 0, "bad perf_event_header layout");
static_assert(offsetof(PerfEventHeader, misc) == 4, "bad perf_event_header layout");
static_assert(offsetof(PerfEventHeader, size) == 6, "bad perf_event_header layout");

inline constexpr std::size_t kPerfHeaderBytes = 8;
inline constexpr std::size_t kPerfCommonBytes = 48;
inline constexpr std::size_t kPerfMaxFrameBytes = 65535;
inline constexpr std::uint32_t kMmapEntryRemoved = 1U << 0U;

struct PerfEvent {
    std::uint32_t type = 0;
    std::uint16_t misc = 0;
    std::uint64_t timestamp = 0;
    std::uint64_t sequence = 0;
    std::uint64_t id = 0;
    std::uint32_t cpu = 0;
    std::uint32_t pid = 0;
    std::uint32_t tid = 0;
    std::uint64_t ip = 0;
    std::uint64_t addr = 0;
    std::uint64_t length = 0;
    std::uint64_t pgoff = 0;
    std::uint32_t prot = 0;
    std::uint32_t flags = 0;
    std::uint32_t ppid = 0;
    std::uint32_t ptid = 0;
    std::string name;
    std::uint64_t lost_count = 0;

    static PerfEvent sample(std::uint64_t timestamp,
                            std::uint64_t sequence,
                            std::uint32_t cpu,
                            std::uint64_t id,
                            std::uint64_t ip,
                            std::uint32_t pid = 0,
                            std::uint32_t tid = 0) {
        PerfEvent event;
        event.type = static_cast<std::uint32_t>(PerfRecordType::Sample);
        event.timestamp = timestamp;
        event.sequence = sequence;
        event.cpu = cpu;
        event.id = id;
        event.ip = ip;
        event.pid = pid;
        event.tid = tid;
        return event;
    }

    static PerfEvent mmap2(std::uint64_t timestamp,
                           std::uint64_t sequence,
                           std::uint32_t cpu,
                           std::uint64_t id,
                           std::uint32_t pid,
                           std::uint32_t tid,
                           std::uint64_t addr,
                           std::uint64_t length,
                           std::uint64_t pgoff,
                           std::uint32_t prot,
                           std::uint32_t flags,
                           std::string module) {
        PerfEvent event;
        event.type = static_cast<std::uint32_t>(PerfRecordType::Mmap2);
        event.timestamp = timestamp;
        event.sequence = sequence;
        event.cpu = cpu;
        event.id = id;
        event.pid = pid;
        event.tid = tid;
        event.addr = addr;
        event.length = length;
        event.pgoff = pgoff;
        event.prot = prot;
        event.flags = flags;
        event.name = std::move(module);
        return event;
    }

    static PerfEvent comm(std::uint64_t timestamp,
                          std::uint64_t sequence,
                          std::uint32_t cpu,
                          std::uint64_t id,
                          std::uint32_t pid,
                          std::uint32_t tid,
                          std::string command) {
        PerfEvent event;
        event.type = static_cast<std::uint32_t>(PerfRecordType::Comm);
        event.timestamp = timestamp;
        event.sequence = sequence;
        event.cpu = cpu;
        event.id = id;
        event.pid = pid;
        event.tid = tid;
        event.name = std::move(command);
        return event;
    }

    static PerfEvent fork(std::uint64_t timestamp,
                          std::uint64_t sequence,
                          std::uint32_t cpu,
                          std::uint64_t id,
                          std::uint32_t pid,
                          std::uint32_t tid,
                          std::uint32_t ppid,
                          std::uint32_t ptid) {
        PerfEvent event;
        event.type = static_cast<std::uint32_t>(PerfRecordType::Fork);
        event.timestamp = timestamp;
        event.sequence = sequence;
        event.cpu = cpu;
        event.id = id;
        event.pid = pid;
        event.tid = tid;
        event.ppid = ppid;
        event.ptid = ptid;
        return event;
    }

    static PerfEvent exit(std::uint64_t timestamp,
                          std::uint64_t sequence,
                          std::uint32_t cpu,
                          std::uint64_t id,
                          std::uint32_t pid,
                          std::uint32_t tid,
                          std::uint32_t ppid,
                          std::uint32_t ptid) {
        PerfEvent event = fork(timestamp, sequence, cpu, id, pid, tid, ppid, ptid);
        event.type = static_cast<std::uint32_t>(PerfRecordType::Exit);
        return event;
    }

    static PerfEvent lost(std::uint64_t timestamp,
                          std::uint64_t sequence,
                          std::uint32_t cpu,
                          std::uint64_t id,
                          std::uint64_t count) {
        PerfEvent event;
        event.type = static_cast<std::uint32_t>(PerfRecordType::Lost);
        event.timestamp = timestamp;
        event.sequence = sequence;
        event.cpu = cpu;
        event.id = id;
        event.lost_count = count;
        return event;
    }
};

inline bool is_known_record_type(std::uint32_t type) noexcept {
    switch (static_cast<PerfRecordType>(type)) {
    case PerfRecordType::Lost:
    case PerfRecordType::Comm:
    case PerfRecordType::Exit:
    case PerfRecordType::Fork:
    case PerfRecordType::Sample:
    case PerfRecordType::Mmap2:
        return true;
    }
    return false;
}

inline void put_u16(std::uint8_t* dst, std::uint16_t value) noexcept {
    dst[0] = static_cast<std::uint8_t>(value & 0xffU);
    dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xffU);
}

inline void put_u32(std::uint8_t* dst, std::uint32_t value) noexcept {
    dst[0] = static_cast<std::uint8_t>(value & 0xffU);
    dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xffU);
    dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xffU);
    dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xffU);
}

inline void put_u64(std::uint8_t* dst, std::uint64_t value) noexcept {
    dst[0] = static_cast<std::uint8_t>(value & 0xffU);
    dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xffU);
    dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xffU);
    dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xffU);
    dst[4] = static_cast<std::uint8_t>((value >> 32U) & 0xffU);
    dst[5] = static_cast<std::uint8_t>((value >> 40U) & 0xffU);
    dst[6] = static_cast<std::uint8_t>((value >> 48U) & 0xffU);
    dst[7] = static_cast<std::uint8_t>((value >> 56U) & 0xffU);
}

inline std::uint16_t get_u16(const std::uint8_t* src) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(src[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[1]) << 8U));
}

inline std::uint32_t get_u32(const std::uint8_t* src) noexcept {
    return static_cast<std::uint32_t>(src[0]) |
           (static_cast<std::uint32_t>(src[1]) << 8U) |
           (static_cast<std::uint32_t>(src[2]) << 16U) |
           (static_cast<std::uint32_t>(src[3]) << 24U);
}

inline std::uint64_t get_u64(const std::uint8_t* src) noexcept {
    return static_cast<std::uint64_t>(get_u32(src)) |
           (static_cast<std::uint64_t>(get_u32(src + 4)) << 32U);
}

inline std::size_t align_up_8(std::size_t value) noexcept {
    return (value + 7U) & ~static_cast<std::size_t>(7U);
}

inline bool read_perf_header(const std::uint8_t* data,
                             std::size_t size,
                             PerfEventHeader& header) noexcept {
    if (data == nullptr || size < kPerfHeaderBytes) {
        return false;
    }
    header.type = get_u32(data);
    header.misc = get_u16(data + 4);
    header.size = get_u16(data + 6);
    return true;
}

inline bool encode_perf_event(const PerfEvent& event, std::vector<std::uint8_t>& out) {
    if (!is_known_record_type(event.type)) {
        out.clear();
        return false;
    }
    if (event.name.size() > kPerfMaxFrameBytes) {
        out.clear();
        return false;
    }

    std::size_t name_bytes = 0;
    std::size_t total = kPerfCommonBytes;
    switch (static_cast<PerfRecordType>(event.type)) {
    case PerfRecordType::Sample:
    case PerfRecordType::Fork:
    case PerfRecordType::Exit:
    case PerfRecordType::Lost:
        total += 8U;
        break;
    case PerfRecordType::Mmap2:
        name_bytes = align_up_8(event.name.size());
        total += 40U + name_bytes;
        break;
    case PerfRecordType::Comm:
        name_bytes = align_up_8(event.name.size());
        total += 8U + name_bytes;
        break;
    }

    if (total > kPerfMaxFrameBytes) {
        out.clear();
        return false;
    }

    const std::uint16_t frame_size = static_cast<std::uint16_t>(total);
    out.assign(total, static_cast<std::uint8_t>(0));

    put_u32(out.data(), event.type);
    put_u16(out.data() + 4, event.misc);
    put_u16(out.data() + 6, frame_size);

    put_u64(out.data() + 8, event.timestamp);
    put_u64(out.data() + 16, event.sequence);
    put_u64(out.data() + 24, event.id);
    put_u32(out.data() + 32, event.cpu);
    put_u32(out.data() + 36, event.pid);
    put_u32(out.data() + 40, event.tid);

    switch (static_cast<PerfRecordType>(event.type)) {
    case PerfRecordType::Sample:
        put_u64(out.data() + 48, event.ip);
        break;
    case PerfRecordType::Mmap2:
        put_u64(out.data() + 48, event.addr);
        put_u64(out.data() + 56, event.length);
        put_u64(out.data() + 64, event.pgoff);
        put_u32(out.data() + 72, event.prot);
        put_u32(out.data() + 76, event.flags);
        put_u32(out.data() + 80, static_cast<std::uint32_t>(event.name.size()));
        if (name_bytes != 0U) {
            std::copy(event.name.begin(), event.name.end(), out.begin() + 88);
        }
        break;
    case PerfRecordType::Comm:
        put_u32(out.data() + 48, static_cast<std::uint32_t>(event.name.size()));
        if (name_bytes != 0U) {
            std::copy(event.name.begin(), event.name.end(), out.begin() + 56);
        }
        break;
    case PerfRecordType::Fork:
    case PerfRecordType::Exit:
        put_u32(out.data() + 48, event.ppid);
        put_u32(out.data() + 52, event.ptid);
        break;
    case PerfRecordType::Lost:
        put_u64(out.data() + 48, event.lost_count);
        break;
    }
    return true;
}

inline bool padding_is_zero(const std::uint8_t* data,
                            std::size_t first,
                            std::size_t last) noexcept {
    for (std::size_t i = first; i < last; ++i) {
        if (data[i] != 0U) {
            return false;
        }
    }
    return true;
}

inline bool decode_perf_event(const std::uint8_t* data,
                              std::size_t size,
                              PerfEvent& out) {
    PerfEventHeader header{};
    if (!read_perf_header(data, size, header)) {
        return false;
    }
    if (!is_known_record_type(header.type) ||
        header.size != size ||
        size < kPerfCommonBytes ||
        (size & static_cast<std::size_t>(7U)) != 0U) {
        return false;
    }

    PerfEvent event;
    event.type = header.type;
    event.misc = header.misc;
    event.timestamp = get_u64(data + 8);
    event.sequence = get_u64(data + 16);
    event.id = get_u64(data + 24);
    event.cpu = get_u32(data + 32);
    event.pid = get_u32(data + 36);
    event.tid = get_u32(data + 40);

    switch (static_cast<PerfRecordType>(header.type)) {
    case PerfRecordType::Sample: {
        if (size != 56U) {
            return false;
        }
        event.ip = get_u64(data + 48);
        break;
    }
    case PerfRecordType::Mmap2: {
        if (size < 88U) {
            return false;
        }
        const std::uint32_t name_length = get_u32(data + 80);
        const std::size_t name_begin = 88U;
        if (static_cast<std::size_t>(name_length) > size - name_begin) {
            return false;
        }
        const std::size_t name_end = name_begin + static_cast<std::size_t>(name_length);
        if (name_end > size ||
            size != name_begin + align_up_8(static_cast<std::size_t>(name_length)) ||
            !padding_is_zero(data, name_end, size)) {
            return false;
        }
        event.addr = get_u64(data + 48);
        event.length = get_u64(data + 56);
        event.pgoff = get_u64(data + 64);
        event.prot = get_u32(data + 72);
        event.flags = get_u32(data + 76);
        event.name.assign(reinterpret_cast<const char*>(data + name_begin),
                          static_cast<std::size_t>(name_length));
        break;
    }
    case PerfRecordType::Comm: {
        if (size < 56U) {
            return false;
        }
        const std::uint32_t name_length = get_u32(data + 48);
        const std::size_t name_begin = 56U;
        if (static_cast<std::size_t>(name_length) > size - name_begin) {
            return false;
        }
        const std::size_t name_end = name_begin + static_cast<std::size_t>(name_length);
        if (name_end > size ||
            size != name_begin + align_up_8(static_cast<std::size_t>(name_length)) ||
            !padding_is_zero(data, name_end, size)) {
            return false;
        }
        event.name.assign(reinterpret_cast<const char*>(data + name_begin),
                          static_cast<std::size_t>(name_length));
        break;
    }
    case PerfRecordType::Fork:
    case PerfRecordType::Exit: {
        if (size != 56U) {
            return false;
        }
        event.ppid = get_u32(data + 48);
        event.ptid = get_u32(data + 52);
        break;
    }
    case PerfRecordType::Lost: {
        if (size != 56U) {
            return false;
        }
        event.lost_count = get_u64(data + 48);
        break;
    }
    }

    out = std::move(event);
    return true;
}

inline std::uint64_t saturating_add_u64(std::uint64_t left,
                                        std::uint64_t right) noexcept {
    if (right > UINT64_MAX - left) {
        return UINT64_MAX;
    }
    return left + right;
}

} // namespace perfcollect

#endif
