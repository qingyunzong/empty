#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "kfifo/kfifo_bytes.hpp"
#include "kfifo/kfifo_record.hpp"
#include "test_helpers.hpp"

using kfifo::KfifoBytes;
using kfifo::KfifoRecord;
using kfifo_test::XorShift32;
using kfifo_test::crc32;
using kfifo_test::load_le32;
using kfifo_test::store_le32;

namespace {

constexpr std::size_t kPreamble = 8;   // sequence(4) + length(4)
constexpr std::size_t kCrcSize = 4;    // trailing CRC-32
constexpr std::size_t kMinPayload = kPreamble + kCrcSize;

std::size_t env_or(const char* name, std::size_t fallback) {
    const char* raw = std::getenv(name);
    if (raw == nullptr) {
        return fallback;
    }
    const unsigned long parsed = std::strtoul(raw, nullptr, 10);
    return parsed == 0UL ? fallback : static_cast<std::size_t>(parsed);
}

void spin_yield(unsigned& counter) {
    if (counter < 64U) {
        ++counter;
    } else {
        std::this_thread::yield();
    }
}

// Build: [sequence LE32][length LE32][random bytes][CRC32 over all before it]
std::vector<std::byte> make_payload(std::uint32_t sequence, std::size_t length,
                                    XorShift32& rng) {
    std::vector<std::byte> payload(length);
    store_le32(payload.data(), sequence);
    store_le32(payload.data() + 4, static_cast<std::uint32_t>(length));
    for (std::size_t i = kPreamble; i < length - kCrcSize; ++i) {
        payload[i] = static_cast<std::byte>(rng.next());
    }
    const std::uint32_t checksum =
        crc32(payload.data(), length - kCrcSize);
    store_le32(payload.data() + (length - kCrcSize), checksum);
    return payload;
}

bool verify_payload(const std::vector<std::byte>& payload,
                    std::uint32_t expected_sequence) {
    if (payload.size() < kMinPayload) {
        return false;
    }
    const std::uint32_t sequence = load_le32(payload.data());
    const std::uint32_t length = load_le32(payload.data() + 4);
    if (sequence != expected_sequence ||
        length != static_cast<std::uint32_t>(payload.size())) {
        return false;
    }
    const std::uint32_t expected_crc =
        crc32(payload.data(), payload.size() - kCrcSize);
    const std::uint32_t actual_crc =
        load_le32(payload.data() + (payload.size() - kCrcSize));
    return expected_crc == actual_crc;
}

template <std::size_t HeaderBytes>
void run_record_concurrency(std::size_t record_count, std::size_t capacity,
                            std::uint32_t max_length) {
    std::printf("  records=%zu capacity=%zu header=%zu max_payload=%u\n",
                record_count, capacity, HeaderBytes, max_length);
    KfifoRecord<HeaderBytes> fifo(capacity);

    std::atomic<bool> producer_done{false};
    std::atomic<std::uint64_t> crc_failures{0};
    std::atomic<std::uint64_t> sequence_failures{0};

    auto start = std::chrono::steady_clock::now();

    std::thread producer([&] {
        XorShift32 rng(0x9E3779B9U);
        unsigned backoff = 0;
        for (std::uint32_t sequence = 0;
             sequence < static_cast<std::uint32_t>(record_count);
             ++sequence) {
            const std::size_t length =
                static_cast<std::size_t>(rng.range(
                    static_cast<std::uint32_t>(kMinPayload), max_length));
            const std::vector<std::byte> payload =
                make_payload(sequence, length, rng);
            while (!fifo.push_record(payload.data(), payload.size())) {
                spin_yield(backoff);
            }
            backoff = 0;
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        std::uint32_t expected = 0;
        unsigned backoff = 0;
        std::vector<std::byte> buffer(max_length + 1);
        while (expected < static_cast<std::uint32_t>(record_count)) {
            const long got = fifo.pop_record(buffer.data(), buffer.size());
            if (got == -1) {
                if (producer_done.load(std::memory_order_acquire) &&
                    expected == static_cast<std::uint32_t>(record_count)) {
                    break;
                }
                spin_yield(backoff);
                continue;
            }
            backoff = 0;
            CHECK(got >= static_cast<long>(kMinPayload));
            std::vector<std::byte> payload(
                buffer.begin(),
                buffer.begin() + static_cast<std::ptrdiff_t>(got));
            if (!verify_payload(payload, expected)) {
                // Distinguish header/ordering corruption from CRC damage.
                if (load_le32(payload.data()) != expected) {
                    sequence_failures.fetch_add(1, std::memory_order_relaxed);
                } else {
                    crc_failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
            ++expected;
        }
    });

    producer.join();
    consumer.join();

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    std::printf("  elapsed=%lld ms  crc_failures=%llu seq_failures=%llu\n",
                static_cast<long long>(elapsed),
                static_cast<unsigned long long>(crc_failures.load()),
                static_cast<unsigned long long>(sequence_failures.load()));

    CHECK(crc_failures.load() == 0);
    CHECK(sequence_failures.load() == 0);
    CHECK(fifo.empty());
}

// Byte-level SPSC stress: fixed-size telemetry blocks carrying the same
// framed payload, verified through the two-segment peek view.
void run_bytes_concurrency(std::size_t block_count, std::size_t block_length,
                           std::size_t capacity) {
    std::printf("  blocks=%zu block_length=%zu capacity=%zu\n", block_count,
                block_length, capacity);
    KfifoBytes fifo(capacity);
    std::atomic<bool> producer_done{false};
    std::atomic<std::uint64_t> crc_failures{0};
    std::atomic<std::uint64_t> sequence_failures{0};

    auto start = std::chrono::steady_clock::now();

    std::thread producer([&] {
        XorShift32 rng(0xDEADBEEFU);
        unsigned backoff = 0;
        for (std::uint32_t sequence = 0;
             sequence < static_cast<std::uint32_t>(block_count);
             ++sequence) {
            const std::vector<std::byte> block =
                make_payload(sequence, block_length, rng);
            while (!fifo.push(block.data(), block.size())) {
                spin_yield(backoff);
            }
            backoff = 0;
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        std::uint32_t expected = 0;
        unsigned backoff = 0;
        while (expected < static_cast<std::uint32_t>(block_count)) {
            auto view = fifo.peek_read(block_length);
            if (view.empty()) {
                if (producer_done.load(std::memory_order_acquire) &&
                    expected == static_cast<std::uint32_t>(block_count)) {
                    break;
                }
                spin_yield(backoff);
                continue;
            }
            if (view.size() != block_length) {
                // Only complete blocks are verified; wait for the rest.
                spin_yield(backoff);
                continue;
            }
            backoff = 0;
            std::vector<std::byte> block(view.size());
            CHECK(kfifo::copy_out(block.data(), block.size(), view));
            if (!verify_payload(block, expected)) {
                if (load_le32(block.data()) != expected) {
                    sequence_failures.fetch_add(1, std::memory_order_relaxed);
                } else {
                    crc_failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
            fifo.consume_read(view.size());
            ++expected;
        }
    });

    producer.join();
    consumer.join();

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    std::printf("  elapsed=%lld ms  crc_failures=%llu seq_failures=%llu\n",
                static_cast<long long>(elapsed),
                static_cast<unsigned long long>(crc_failures.load()),
                static_cast<unsigned long long>(sequence_failures.load()));

    CHECK(crc_failures.load() == 0);
    CHECK(sequence_failures.load() == 0);
    CHECK(fifo.empty());
}

}  // namespace

int main() {
    const std::size_t count = env_or("KFIFO_TEST_RECORDS", 2'000'000);
    kfifo_test::begin_case("SPSC KfifoRecord 2-byte header, random records");
    run_record_concurrency<2>(count, 1024, 200);
    kfifo_test::end_case();

    kfifo_test::begin_case("SPSC KfifoRecord 1-byte header, small ring");
    run_record_concurrency<1>(count / 4, 256, 140);
    kfifo_test::end_case();

    kfifo_test::begin_case("SPSC KfifoRecord 4-byte header");
    run_record_concurrency<4>(count / 4, 2048, 500);
    kfifo_test::end_case();

    kfifo_test::begin_case("SPSC KfifoBytes fixed telemetry blocks");
    run_bytes_concurrency(count / 2, 64, 512);
    kfifo_test::end_case();

    return kfifo_test::finish("kfifo_concurrency");
}
