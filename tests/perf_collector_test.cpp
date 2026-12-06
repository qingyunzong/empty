#include "perfcollect/address_space.hpp"
#include "perfcollect/ordered_events.hpp"
#include "perfcollect/perf_event.hpp"
#include "perfcollect/ring_buffer.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace pc = perfcollect;

void require(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        throw std::runtime_error(std::string(file) + ":" + std::to_string(line) +
                                 ": requirement failed: " + expression);
    }
}

#define REQUIRE(expression) \
    require((expression), #expression, __FILE__, static_cast<int>(__LINE__))

bool same_event(const pc::PerfEvent& left, const pc::PerfEvent& right) {
    return left.type == right.type &&
           left.misc == right.misc &&
           left.timestamp == right.timestamp &&
           left.sequence == right.sequence &&
           left.id == right.id &&
           left.cpu == right.cpu &&
           left.pid == right.pid &&
           left.tid == right.tid &&
           left.ip == right.ip &&
           left.addr == right.addr &&
           left.length == right.length &&
           left.pgoff == right.pgoff &&
           left.prot == right.prot &&
           left.flags == right.flags &&
           left.ppid == right.ppid &&
           left.ptid == right.ptid &&
           left.name == right.name &&
           left.lost_count == right.lost_count;
}

void test_codec() {
    std::vector<pc::PerfEvent> events;
    events.push_back(pc::PerfEvent::sample(100U, 1U, 3U, 9U, 0x123456789ULL, 10U, 11U));
    events.push_back(pc::PerfEvent::mmap2(101U,
                                          2U,
                                          3U,
                                          9U,
                                          10U,
                                          11U,
                                          0x400000ULL,
                                          0x10000ULL,
                                          0x2000ULL,
                                          5U,
                                          0U,
                                          "libalpha.so"));
    events.push_back(pc::PerfEvent::comm(102U, 3U, 3U, 9U, 10U, 11U, "worker"));
    events.push_back(pc::PerfEvent::fork(103U, 4U, 3U, 9U, 10U, 11U, 1U, 2U));
    events.push_back(pc::PerfEvent::exit(104U, 5U, 3U, 9U, 10U, 11U, 1U, 2U));
    events.push_back(pc::PerfEvent::lost(105U, 6U, 3U, 9U, 17U));

    std::vector<std::uint8_t> bytes;
    for (const pc::PerfEvent& event : events) {
        REQUIRE(pc::encode_perf_event(event, bytes));
        REQUIRE(bytes.size() >= pc::kPerfHeaderBytes);
        REQUIRE((bytes.size() & static_cast<std::size_t>(7U)) == 0U);

        pc::PerfEventHeader header{};
        REQUIRE(pc::read_perf_header(bytes.data(), bytes.size(), header));
        REQUIRE(header.type == event.type);
        REQUIRE(header.size == bytes.size());

        pc::PerfEvent decoded;
        REQUIRE(pc::decode_perf_event(bytes.data(), bytes.size(), decoded));
        REQUIRE(same_event(event, decoded));
    }

    REQUIRE(pc::encode_perf_event(
        pc::PerfEvent::mmap2(200U,
                              7U,
                              0U,
                              1U,
                              0U,
                              0U,
                              0x5000ULL,
                              0x3000ULL,
                              0U,
                              0U,
                              0U,
                              "m"),
        bytes));
    const std::size_t frame_size = bytes.size();
    std::vector<std::uint8_t> damaged = bytes;
    damaged.back() = 0x7fU;
    pc::PerfEvent scratch;
    REQUIRE(!pc::decode_perf_event(damaged.data(), damaged.size(), scratch));

    damaged = bytes;
    pc::put_u16(damaged.data() + 6, static_cast<std::uint16_t>(frame_size - 8U));
    REQUIRE(!pc::decode_perf_event(damaged.data(), damaged.size(), scratch));

    pc::PerfEvent unknown;
    unknown.type = 0xdeadbeefU;
    REQUIRE(!pc::encode_perf_event(unknown, bytes));
}

void test_ring_wraparound() {
    constexpr std::size_t kCapacity = 1024U;
    pc::PerfRingBuffer ring(kCapacity);
    pc::PerfRingBuffer::Producer producer = ring.producer();
    pc::PerfRingBuffer::Consumer consumer = ring.consumer();
    const std::uint64_t mask = static_cast<std::uint64_t>(kCapacity - 1U);

    std::uint64_t sequence = 1U;
    std::uint64_t timestamp = 1U;
    const std::uint64_t target = static_cast<std::uint64_t>(kCapacity - 16U);
    while ((producer.logical_head() & mask) < target) {
        pc::PerfEvent input = pc::PerfEvent::sample(timestamp,
                                                    sequence,
                                                    0U,
                                                    sequence,
                                                    0x1000ULL + sequence);
        REQUIRE(producer.push(input) == pc::PushResult::Published);
        pc::PerfEvent output;
        REQUIRE(consumer.pop(output) == pc::PopResult::Record);
        REQUIRE(same_event(input, output));
        ++sequence;
        ++timestamp;
    }

    REQUIRE((producer.logical_head() & mask) == target);
    pc::PerfEvent crossing = pc::PerfEvent::mmap2(timestamp + 1000U,
                                                  sequence,
                                                 0U,
                                                  sequence,
                                                  static_cast<std::uint32_t>(sequence),
                                                  static_cast<std::uint32_t>(sequence),
                                                  0x40000000ULL,
                                                  0x2000ULL,
                                                  0x10ULL,
                                                  3U,
                                                  0U,
                                                  "crossing-boundary.so");
    REQUIRE(pc::align_up_8(crossing.name.size()) + 88U > 16U);
    REQUIRE(producer.push(crossing) == pc::PushResult::Published);
    REQUIRE(consumer.available_bytes() ==
            88U + static_cast<std::uint64_t>(pc::align_up_8(crossing.name.size())));

    pc::PerfEvent output;
    REQUIRE(consumer.pop(output) == pc::PopResult::Record);
    REQUIRE(same_event(crossing, output));
    REQUIRE(consumer.pop(output) == pc::PopResult::Empty);

    for (std::size_t i = 0U; i < 32U; ++i) {
        ++sequence;
        ++timestamp;
        pc::PerfEvent input = pc::PerfEvent::sample(timestamp,
                                                    sequence,
                                                    0U,
                                                    sequence,
                                                    timestamp);
        REQUIRE(producer.push(input) == pc::PushResult::Published);
        REQUIRE(consumer.pop(output) == pc::PopResult::Record);
        REQUIRE(same_event(input, output));
    }

    const pc::RingStats stats = ring.stats();
    REQUIRE(stats.bytes_written == stats.frame_bytes_read);
    REQUIRE(stats.offered == stats.data_published);
    REQUIRE(stats.dropped_events == 0U);
    REQUIRE(stats.corrupt_frames == 0U);
}

void test_lost_merge_and_conservation() {
    constexpr std::size_t kCapacity = 256U;
    constexpr std::uint64_t kEvents = 1000U;
    pc::PerfRingBuffer ring(kCapacity);
    pc::PerfRingBuffer::Producer producer = ring.producer();
    pc::PerfRingBuffer::Consumer consumer = ring.consumer();

    std::uint64_t dropped = 0U;
    for (std::uint64_t i = 0U; i < kEvents; ++i) {
        pc::PerfEvent event = pc::PerfEvent::sample(i + 1U,
                                                    i + 1U,
                                                    5U,
                                                    i % 3U,
                                                    0x1000ULL + i);
        const pc::PushResult result = producer.push(event);
        REQUIRE(result != pc::PushResult::Invalid);
        if (result == pc::PushResult::Lost) {
            ++dropped;
        }
    }

    std::uint64_t lost_from_frames = 0U;
    std::uint64_t lost_frames = 0U;
    std::uint64_t data_frames = 0U;
    pc::PerfEvent event;

    for (;;) {
        while (true) {
            const pc::PopResult result = consumer.pop(event);
            if (result == pc::PopResult::Empty) {
                break;
            }
            REQUIRE(result == pc::PopResult::Record);
            if (event.type == static_cast<std::uint32_t>(pc::PerfRecordType::Lost)) {
                REQUIRE(event.cpu == 5U);
                lost_from_frames += event.lost_count;
                ++lost_frames;
            } else {
                ++data_frames;
            }
        }
        if (producer.pending_lost_count() == 0U) {
            break;
        }
        REQUIRE(producer.flush_lost(2000U) > 0U);
    }

    const pc::RingStats stats = ring.stats();
    REQUIRE(dropped > 0U);
    REQUIRE(dropped == lost_from_frames);
    REQUIRE(dropped == stats.lost_counts_reported);
    REQUIRE(lost_frames == stats.lost_frames_published);
    REQUIRE(data_frames == stats.data_published);
    REQUIRE(stats.offered == stats.data_published + stats.dropped_events);
    REQUIRE(stats.bytes_written == stats.frame_bytes_read);
    REQUIRE(stats.pending_lost_count == 0U);
    REQUIRE(stats.pending_lost_ids == 0U);
    REQUIRE(stats.corrupt_frames == 0U);
}

void test_lost_preflush_keeps_data_frame() {
    pc::PerfRingBuffer ring(128U);
    pc::PerfRingBuffer::Producer producer = ring.producer();
    pc::PerfRingBuffer::Consumer consumer = ring.consumer();
    pc::PerfEvent event;

    REQUIRE(producer.push(pc::PerfEvent::sample(1U, 1U, 0U, 7U, 0x100U)) ==
            pc::PushResult::Published);
    REQUIRE(producer.push(pc::PerfEvent::sample(2U, 2U, 0U, 7U, 0x200U)) ==
            pc::PushResult::Published);
    REQUIRE(producer.push(pc::PerfEvent::sample(3U, 3U, 0U, 7U, 0x300U)) ==
            pc::PushResult::Lost);
    REQUIRE(producer.pending_lost_count() == 1U);

    REQUIRE(consumer.pop(event) == pc::PopResult::Record);
    REQUIRE(event.type == static_cast<std::uint32_t>(pc::PerfRecordType::Sample));
    REQUIRE(consumer.pop(event) == pc::PopResult::Record);
    REQUIRE(event.type == static_cast<std::uint32_t>(pc::PerfRecordType::Sample));

    REQUIRE(producer.push(pc::PerfEvent::sample(4U, 4U, 0U, 7U, 0x400U)) ==
            pc::PushResult::Published);
    REQUIRE(producer.pending_lost_count() == 0U);

    REQUIRE(consumer.pop(event) == pc::PopResult::Record);
    REQUIRE(event.type == static_cast<std::uint32_t>(pc::PerfRecordType::Lost));
    REQUIRE(event.lost_count == 1U);
    REQUIRE(consumer.pop(event) == pc::PopResult::Record);
    REQUIRE(event.type == static_cast<std::uint32_t>(pc::PerfRecordType::Sample));
    REQUIRE(event.ip == 0x400U);
    REQUIRE(consumer.pop(event) == pc::PopResult::Empty);

    const pc::RingStats stats = ring.stats();
    REQUIRE(stats.offered == 4U);
    REQUIRE(stats.data_published == 3U);
    REQUIRE(stats.dropped_events == 1U);
    REQUIRE(stats.lost_counts_reported == 1U);
    REQUIRE(stats.bytes_written == stats.frame_bytes_read);
    REQUIRE(stats.corrupt_frames == 0U);
}

void test_ordered_watermark() {
    pc::OrderedEvents ordered(3U);
    std::vector<pc::PerfEvent> output;
    auto sink = [&output](const pc::PerfEvent& event) {
        output.push_back(event);
    };

    ordered.push(pc::PerfEvent::sample(10U, 0U, 0U, 0U, 0U));
    ordered.push(pc::PerfEvent::sample(20U, 1U, 0U, 0U, 0U));
    ordered.push(pc::PerfEvent::sample(50U, 2U, 0U, 0U, 0U));
    REQUIRE(!ordered.watermark_available());
    REQUIRE(ordered.drain(sink) == 0U);

    ordered.push(pc::PerfEvent::sample(15U, 0U, 1U, 0U, 0U));
    ordered.push(pc::PerfEvent::sample(25U, 1U, 1U, 0U, 0U));
    REQUIRE(!ordered.watermark_available());
    REQUIRE(ordered.drain(sink) == 0U);

    ordered.push(pc::PerfEvent::sample(5U, 0U, 2U, 0U, 0U));
    ordered.push(pc::PerfEvent::sample(100U, 1U, 2U, 0U, 0U));
    std::uint64_t watermark = 0U;
    REQUIRE(ordered.safe_watermark(watermark));
    REQUIRE(watermark == 25U);
    REQUIRE(ordered.drain(sink) == 4U);

    ordered.advance_cpu(1U, 26U);
    REQUIRE(ordered.safe_watermark(watermark));
    REQUIRE(watermark == 26U);
    REQUIRE(ordered.drain(sink) == 1U);

    ordered.set_cpu_active(1U, false);
    REQUIRE(ordered.safe_watermark(watermark));
    REQUIRE(watermark == 50U);
    REQUIRE(ordered.drain(sink) == 0U);
    ordered.set_cpu_active(0U, false);
    REQUIRE(ordered.drain(sink) == 1U);
    ordered.set_cpu_active(2U, false);
    REQUIRE(ordered.drain(sink) == 1U);
    REQUIRE(ordered.queued() == 0U);

    REQUIRE(output.size() == 7U);
    const std::uint64_t expected[] = {5U, 10U, 15U, 20U, 25U, 50U, 100U};
    for (std::size_t i = 0U; i < output.size(); ++i) {
        REQUIRE(output[i].timestamp == expected[i]);
    }

    pc::OrderedEvents tied(2U);
    std::vector<pc::PerfEvent> tied_output;
    auto tied_sink = [&tied_output](const pc::PerfEvent& event) {
        tied_output.push_back(event);
    };
    tied.push(pc::PerfEvent::sample(7U, 2U, 1U, 0U, 0U));
    tied.push(pc::PerfEvent::sample(7U, 1U, 0U, 0U, 0U));
    tied.push(pc::PerfEvent::sample(7U, 2U, 0U, 0U, 0U));
    tied.push(pc::PerfEvent::sample(7U, 1U, 1U, 0U, 0U));
    tied.advance_cpu(0U, 8U);
    tied.advance_cpu(1U, 8U);
    REQUIRE(tied.drain(tied_sink) == 4U);
    REQUIRE(tied_output[0].cpu == 0U);
    REQUIRE(tied_output[0].sequence == 1U);
    REQUIRE(tied_output[1].cpu == 0U);
    REQUIRE(tied_output[1].sequence == 2U);
    REQUIRE(tied_output[2].cpu == 1U);
    REQUIRE(tied_output[2].sequence == 1U);
    REQUIRE(tied_output[3].cpu == 1U);
    REQUIRE(tied_output[3].sequence == 2U);
}

void test_interval_tree() {
    pc::MappingIntervalTree tree;
    REQUIRE(tree.insert(1000U, 1000U, 0U, 5U, 0U, 1U, "A"));

    REQUIRE(tree.insert(1300U, 200U, 0x20U, 5U, 0U, 2U, "B"));
    REQUIRE(tree.size() == 3U);

    auto resolved = tree.resolve(1400U);
    REQUIRE(resolved.has_value());
    REQUIRE(resolved->mapping->module == "B");
    REQUIRE(resolved->offset == 0x20U + 100U);

    resolved = tree.resolve(1299U);
    REQUIRE(resolved.has_value());
    REQUIRE(resolved->mapping->module == "A");
    REQUIRE(resolved->offset == 299U);

    resolved = tree.resolve(1500U);
    REQUIRE(resolved.has_value());
    REQUIRE(resolved->mapping->module == "A");
    REQUIRE(resolved->offset == 500U);

    REQUIRE(tree.remove(1100U, 500U));
    REQUIRE(!tree.resolve(1200U).has_value());
    resolved = tree.resolve(1605U);
    REQUIRE(resolved.has_value());
    REQUIRE(resolved->mapping->module == "A");
    REQUIRE(resolved->offset == 605U);

    REQUIRE(tree.remove_containing(1700U));
    REQUIRE(!tree.resolve(1700U).has_value());
    REQUIRE(tree.resolve(1001U).has_value());

    pc::MappingIntervalTree replace;
    REQUIRE(replace.insert(0x1000U, 0x1000U, 0U, 0U, 0U, 1U, "old"));
    REQUIRE(replace.insert(0x1800U, 0x1000U, 0U, 0U, 0U, 2U, "new"));
    resolved = replace.resolve(0x1a00U);
    REQUIRE(resolved.has_value());
    REQUIRE(resolved->mapping->module == "new");
    REQUIRE(replace.resolve(0x1700U)->mapping->module == "old");

    pc::AddressSpaceResolver resolver;
    pc::PerfEvent mapping = pc::PerfEvent::mmap2(10U,
                                                 1U,
                                                 0U,
                                                 0U,
                                                 0U,
                                                 0U,
                                                 0x8000U,
                                                 0x1000U,
                                                 0U,
                                                 0U,
                                                 0U,
                                                 "lib-x.so");
    REQUIRE(resolver.apply(mapping));
    REQUIRE(resolver.resolve(0x8100U)->mapping->module == "lib-x.so");

    pc::PerfEvent removal;
    removal.type = static_cast<std::uint32_t>(pc::PerfRecordType::Mmap2);
    removal.timestamp = 11U;
    removal.addr = 0x8000U;
    removal.length = 0U;
    REQUIRE(resolver.apply(removal));
    REQUIRE(!resolver.resolve(0x8100U).has_value());
}

constexpr std::size_t kStressCpus = 8U;
constexpr std::size_t kStressRounds = 4000U;
constexpr std::size_t kBurstRounds = 64U;
constexpr std::size_t kStressRingCapacity = 512U;
constexpr std::uint64_t kRegionSpan = 0x20000ULL;
constexpr std::uint64_t kRegionBase = 0x100000000ULL;

struct StressKey {
    std::uint64_t timestamp = 0;
    std::uint32_t cpu = 0;
    std::uint64_t sequence = 0;
};

bool key_strictly_after(const StressKey& left, const StressKey& right) {
    if (left.timestamp != right.timestamp) {
        return left.timestamp > right.timestamp;
    }
    if (left.cpu != right.cpu) {
        return left.cpu > right.cpu;
    }
    return left.sequence > right.sequence;
}

struct RefMapping {
    std::uint64_t end = 0;
    std::uint64_t pgoff = 0;
    std::string module;
};

struct RefResolution {
    std::string module;
    std::uint64_t offset = 0;
};

// Independent reference model for the stress test's delivered timeline.
class ReferenceAddressSpace {
public:
    bool add(std::uint64_t start,
             std::uint64_t length,
             std::uint64_t pgoff,
             std::string module) {
        if (length == 0U || length > UINT64_MAX - start) {
            return false;
        }
        const std::uint64_t end = start + length;
        erase_range(start, end);
        mappings_[start] = RefMapping{end, pgoff, std::move(module)};
        return true;
    }

    bool remove(std::uint64_t start, std::uint64_t length) {
        if (length == 0U || length > UINT64_MAX - start) {
            return false;
        }
        erase_range(start, start + length);
        return true;
    }

    bool remove_containing(std::uint64_t address) {
        auto it = mappings_.upper_bound(address);
        if (it == mappings_.begin()) {
            return false;
        }
        --it;
        if (address < it->first || address >= it->second.end) {
            return false;
        }
        mappings_.erase(it);
        return true;
    }

    std::optional<RefResolution> resolve(std::uint64_t address) const {
        auto it = mappings_.upper_bound(address);
        if (it == mappings_.begin()) {
            return std::nullopt;
        }
        --it;
        if (address < it->first || address >= it->second.end) {
            return std::nullopt;
        }
        return RefResolution{it->second.module,
                             it->second.pgoff + (address - it->first)};
    }

    bool apply(const pc::PerfEvent& event) {
        if (event.length == 0U) {
            return remove_containing(event.addr);
        }
        if ((event.flags & pc::kMmapEntryRemoved) != 0U) {
            return remove(event.addr, event.length);
        }
        return add(event.addr, event.length, event.pgoff, event.name);
    }

private:
    void erase_range(std::uint64_t begin, std::uint64_t end) {
        auto it = mappings_.lower_bound(begin);
        if (it != mappings_.begin()) {
            auto previous = std::prev(it);
            if (previous->second.end > begin) {
                it = previous;
            }
        }

        while (it != mappings_.end() && it->first < end) {
            const std::uint64_t start = it->first;
            const RefMapping current = it->second;
            if (current.end <= begin) {
                ++it;
                continue;
            }
            if (start >= end) {
                break;
            }
            it = mappings_.erase(it);

            if (start < begin) {
                mappings_[start] = RefMapping{begin, current.pgoff, current.module};
            }
            if (current.end > end) {
                mappings_[end] =
                    RefMapping{current.end,
                               current.pgoff + (end - start),
                               current.module};
            }
        }
    }

    std::map<std::uint64_t, RefMapping> mappings_;
};

struct StressState {
    ReferenceAddressSpace reference;
    pc::AddressSpaceResolver resolver;
    StressKey last;
    bool has_last = false;
    std::uint64_t total = 0U;
    std::uint64_t samples = 0U;
    std::uint64_t mmaps = 0U;
    std::uint64_t comms = 0U;
    std::uint64_t forks = 0U;
    std::uint64_t exits = 0U;
    std::uint64_t lost_events = 0U;
    std::uint64_t resolved_samples = 0U;
    std::array<std::uint64_t, kStressCpus> lost_by_cpu{};

    void operator()(const pc::PerfEvent& event) {
        const StressKey current{event.timestamp, event.cpu, event.sequence};
        if (has_last) {
            REQUIRE(key_strictly_after(current, last));
        }
        last = current;
        has_last = true;
        ++total;

        switch (static_cast<pc::PerfRecordType>(event.type)) {
        case pc::PerfRecordType::Sample: {
            ++samples;
            const std::optional<pc::AddressResolution> actual =
                resolver.resolve(event.ip);
            const std::optional<RefResolution> expected =
                reference.resolve(event.ip);
            REQUIRE(actual.has_value() == expected.has_value());
            if (actual.has_value() && expected.has_value()) {
                REQUIRE(actual->mapping->module == expected->module);
                REQUIRE(actual->offset == expected->offset);
                ++resolved_samples;
            }
            break;
        }
        case pc::PerfRecordType::Mmap2: {
            ++mmaps;
            const bool actual = resolver.apply(event);
            const bool expected = reference.apply(event);
            REQUIRE(actual == expected);
            break;
        }
        case pc::PerfRecordType::Comm:
            ++comms;
            break;
        case pc::PerfRecordType::Fork:
            ++forks;
            break;
        case pc::PerfRecordType::Exit:
            ++exits;
            break;
        case pc::PerfRecordType::Lost:
            REQUIRE(event.cpu < kStressCpus);
            REQUIRE(event.lost_count > 0U);
            lost_events += event.lost_count;
            lost_by_cpu[event.cpu] += event.lost_count;
            break;
        }
    }
};

std::string module_name(std::uint32_t cpu, std::uint64_t phase) {
    return std::string("libcpu-") + std::to_string(cpu) + "-" +
           std::to_string(phase) + ".so";
}

void producer_worker(std::uint32_t cpu,
                     pc::PerfRingBuffer::Producer* producer,
                     std::atomic<bool>* start,
                     std::atomic<std::size_t>* burst_reached,
                     std::atomic<std::size_t>* done_count,
                     std::atomic<bool>* abort) {
    try {
        while (!start->load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }

        const std::uint64_t region = kRegionBase + static_cast<std::uint64_t>(cpu) * 0x1000000ULL;
        const std::uint32_t pid = 1000U + cpu;
        const std::uint32_t tid = 2000U + cpu;
        const std::uint64_t id = 3000U + cpu;
        std::uint64_t phase = 1U;
        std::uint64_t last_timestamp = 1U;

        for (std::size_t round = 1U; round <= kStressRounds; ++round) {
            if (abort->load(std::memory_order_relaxed)) {
                break;
            }

            std::uint64_t timestamp = static_cast<std::uint64_t>(round) * 8ULL;
            if ((round % 13U) != 0U) {
                timestamp += cpu;
            }
            last_timestamp = timestamp;
            pc::PerfEvent event;

            if ((round % 16U) == 0U) {
                ++phase;
                event = pc::PerfEvent::mmap2(timestamp,
                                             static_cast<std::uint64_t>(round),
                                             cpu,
                                             id,
                                             pid,
                                             tid,
                                             region,
                                             kRegionSpan,
                                             phase * kRegionSpan,
                                             5U,
                                             0U,
                                             module_name(cpu, phase));
            } else if ((round % 31U) == 0U) {
                event = pc::PerfEvent::mmap2(timestamp,
                                             static_cast<std::uint64_t>(round),
                                             cpu,
                                             id,
                                             pid,
                                             tid,
                                             region + 0x4000ULL,
                                             0x4000ULL,
                                             0x4000ULL,
                                             5U,
                                             pc::kMmapEntryRemoved,
                                             "");
            } else if ((round % 127U) == 0U) {
                event = pc::PerfEvent::comm(timestamp,
                                            static_cast<std::uint64_t>(round),
                                            cpu,
                                            id,
                                            pid,
                                            tid,
                                            "stress-worker");
            } else if ((round % 257U) == 0U) {
                event = pc::PerfEvent::fork(timestamp,
                                            static_cast<std::uint64_t>(round),
                                            cpu,
                                            id,
                                            pid,
                                            tid,
                                            pid - 1U,
                                            tid - 1U);
            } else if ((round % 251U) == 0U) {
                event = pc::PerfEvent::exit(timestamp,
                                            static_cast<std::uint64_t>(round),
                                            cpu,
                                            id,
                                            pid,
                                            tid,
                                            pid - 1U,
                                            tid - 1U);
            } else {
                const std::uint64_t ip = region + ((static_cast<std::uint64_t>(round) * 7919ULL) % kRegionSpan);
                event = pc::PerfEvent::sample(timestamp,
                                              static_cast<std::uint64_t>(round),
                                              cpu,
                                              id,
                                              ip,
                                              pid,
                                              tid);
            }

            const pc::PushResult result = producer->push(event);
            if (result == pc::PushResult::Invalid) {
                throw std::runtime_error("stress producer generated an invalid frame");
            }

            if (round == kBurstRounds) {
                burst_reached->fetch_add(1U, std::memory_order_release);
            }
            if (round > kBurstRounds && (round % 32U) == 0U) {
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        }

        while (producer->pending_lost_count() != 0U &&
               !abort->load(std::memory_order_relaxed)) {
            static_cast<void>(producer->flush_lost(last_timestamp));
            std::this_thread::yield();
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "producer %u failed: %s\n", cpu, error.what());
        abort->store(true, std::memory_order_relaxed);
    } catch (...) {
        std::fprintf(stderr, "producer %u failed with an unknown exception\n", cpu);
        abort->store(true, std::memory_order_relaxed);
    }
    done_count->fetch_add(1U, std::memory_order_release);
}

void test_eight_core_stress() {
    std::vector<std::unique_ptr<pc::PerfRingBuffer>> rings;
    std::vector<std::unique_ptr<pc::PerfRingBuffer::Producer>> producers;
    std::vector<std::unique_ptr<pc::PerfRingBuffer::Consumer>> consumers;
    rings.reserve(kStressCpus);
    producers.reserve(kStressCpus);
    consumers.reserve(kStressCpus);
    for (std::size_t cpu = 0U; cpu < kStressCpus; ++cpu) {
        rings.emplace_back(new pc::PerfRingBuffer(kStressRingCapacity));
        producers.emplace_back(new pc::PerfRingBuffer::Producer(*rings.back()));
        consumers.emplace_back(new pc::PerfRingBuffer::Consumer(*rings.back()));
    }

    std::atomic<bool> start{false};
    std::atomic<std::size_t> burst_reached{0U};
    std::atomic<std::size_t> done_count{0U};
    std::atomic<bool> abort{false};
    std::atomic<bool> consumer_failed{false};
    std::atomic<std::uint64_t> consumed{0U};

    pc::OrderedEvents ordered(kStressCpus);
    StressState state;

    std::thread consumer_thread([&]() {
        try {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            while (burst_reached.load(std::memory_order_acquire) < kStressCpus) {
                if (abort.load(std::memory_order_relaxed)) {
                    return;
                }
                std::this_thread::yield();
            }

            pc::PerfEvent event;
            auto drain_all_rings_once = [&]() -> bool {
                bool progress = false;
                for (std::size_t cpu = 0U; cpu < kStressCpus; ++cpu) {
                    for (std::size_t batch = 0U; batch < 32U; ++batch) {
                        const pc::PopResult result = consumers[cpu]->pop(event);
                        if (result == pc::PopResult::Empty) {
                            break;
                        }
                        REQUIRE(result == pc::PopResult::Record);
                        REQUIRE(event.cpu == cpu);
                        ordered.push(event);
                        consumed.fetch_add(1U, std::memory_order_relaxed);
                        progress = true;
                    }
                }
                static_cast<void>(ordered.drain(state));
                return progress;
            };

            while (done_count.load(std::memory_order_acquire) < kStressCpus) {
                if (abort.load(std::memory_order_relaxed)) {
                    return;
                }
                if (!drain_all_rings_once()) {
                    std::this_thread::yield();
                }
            }

            bool progress = true;
            while (progress) {
                progress = drain_all_rings_once();
            }

            for (std::size_t cpu = 0U; cpu < kStressCpus; ++cpu) {
                ordered.set_cpu_active(static_cast<std::uint32_t>(cpu), false);
            }
            static_cast<void>(ordered.drain_all(state));
        } catch (const std::exception& error) {
            std::fprintf(stderr, "consumer failed: %s\n", error.what());
            for (std::size_t cpu = 0U; cpu < kStressCpus; ++cpu) {
                const pc::RingStats stats = rings[cpu]->stats();
                std::fprintf(stderr,
                             "cpu %zu latest=%llu queued=%zu head=%llu tail=%llu frames=%llu lost_pub=%llu lost_read=%llu\n",
                             cpu,
                             static_cast<unsigned long long>(
                                 ordered.latest_observed(static_cast<std::uint32_t>(cpu))),
                             ordered.queued(),
                             static_cast<unsigned long long>(rings[cpu]->data_head()),
                             static_cast<unsigned long long>(rings[cpu]->data_tail()),
                             static_cast<unsigned long long>(stats.frames_read),
                             static_cast<unsigned long long>(stats.lost_frames_published),
                             static_cast<unsigned long long>(stats.lost_frames_read));
            }
            consumer_failed.store(true, std::memory_order_relaxed);
            abort.store(true, std::memory_order_relaxed);
        } catch (...) {
            std::fprintf(stderr, "consumer failed with an unknown exception\n");
            consumer_failed.store(true, std::memory_order_relaxed);
            abort.store(true, std::memory_order_relaxed);
        }
    });

    std::vector<std::thread> producer_threads;
    producer_threads.reserve(kStressCpus);
    for (std::size_t cpu = 0U; cpu < kStressCpus; ++cpu) {
        producer_threads.emplace_back(producer_worker,
                                      static_cast<std::uint32_t>(cpu),
                                      producers[cpu].get(),
                                      &start,
                                      &burst_reached,
                                      &done_count,
                                      &abort);
    }

    start.store(true, std::memory_order_release);
    for (std::thread& thread : producer_threads) {
        thread.join();
    }
    consumer_thread.join();

    REQUIRE(!consumer_failed.load(std::memory_order_relaxed));
    REQUIRE(!abort.load(std::memory_order_relaxed));

    const std::uint64_t total_consumed = consumed.load(std::memory_order_relaxed);
    REQUIRE(total_consumed > 0U);
    REQUIRE(state.total == total_consumed);
    REQUIRE(ordered.delivered() == total_consumed);
    REQUIRE(ordered.queued() == 0U);
    REQUIRE(state.samples > 0U);
    REQUIRE(state.mmaps > 0U);
    REQUIRE(state.resolved_samples > 0U);
    REQUIRE(state.comms > 0U);
    REQUIRE(state.forks > 0U);
    REQUIRE(state.exits > 0U);
    REQUIRE(state.lost_events > 0U);

    std::uint64_t aggregate_dropped = 0U;
    std::uint64_t aggregate_offered = 0U;
    std::uint64_t aggregate_published = 0U;
    std::uint64_t aggregate_frames = 0U;
    for (std::size_t cpu = 0U; cpu < kStressCpus; ++cpu) {
        const pc::RingStats stats = rings[cpu]->stats();
        REQUIRE(stats.dropped_events > 0U);
        REQUIRE(stats.corrupt_frames == 0U);
        REQUIRE(stats.offered == stats.data_published + stats.dropped_events);
        REQUIRE(stats.dropped_events == stats.lost_counts_reported);
        REQUIRE(stats.data_frames_read == stats.data_published);
        REQUIRE(stats.lost_frames_read == stats.lost_frames_published);
        REQUIRE(stats.bytes_written == stats.frame_bytes_read);
        REQUIRE(stats.pending_lost_count == 0U);
        REQUIRE(stats.pending_lost_ids == 0U);
        REQUIRE(state.lost_by_cpu[cpu] == stats.dropped_events);
        aggregate_dropped += stats.dropped_events;
        aggregate_offered += stats.offered;
        aggregate_published += stats.data_published;
        aggregate_frames += stats.frames_read;
    }

    REQUIRE(state.lost_events == aggregate_dropped);
    REQUIRE(aggregate_offered == aggregate_published + aggregate_dropped);
    REQUIRE(aggregate_frames == total_consumed);
}

} // namespace

int main() {
    try {
        test_codec();
        test_ring_wraparound();
        test_lost_merge_and_conservation();
        test_lost_preflush_keeps_data_frame();
        test_ordered_watermark();
        test_interval_tree();
        test_eight_core_stress();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "test failure: %s\n", error.what());
        return 1;
    }

    std::printf("all perfcollect tests passed\n");
    return 0;
}
