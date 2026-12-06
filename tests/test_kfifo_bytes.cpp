#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "kfifo/kfifo_bytes.hpp"
#include "test_helpers.hpp"

using kfifo::ConstScatterView;
using kfifo::KfifoBytes;
using kfifo::MutableScatterView;
using kfifo_test::XorShift32;

namespace {

constexpr std::size_t kCapacity = 16;

std::vector<std::byte> make_pattern(std::size_t length, std::uint8_t seed) {
    std::vector<std::byte> data(length);
    for (std::size_t i = 0; i < length; ++i) {
        data[i] = static_cast<std::byte>(
            static_cast<std::uint8_t>(seed + static_cast<std::uint8_t>(i)));
    }
    return data;
}

std::vector<std::byte> gather(const ConstScatterView& view) {
    std::vector<std::byte> out(view.size());
    if (view.size() > 0) {
        CHECK(kfifo::copy_out(out.data(), out.size(), view));
    }
    return out;
}

void test_basic_push_pop() {
    kfifo_test::begin_case("KfifoBytes basic push/pop");
    KfifoBytes fifo(kCapacity);
    CHECK(fifo.capacity() == kCapacity);
    CHECK(fifo.empty());
    CHECK(fifo.size() == 0);

    const auto input = make_pattern(10, 1);
    CHECK(fifo.push(input.data(), input.size()));
    CHECK(fifo.size() == 10);
    CHECK(!fifo.empty());

    std::array<std::byte, 10> output{};
    CHECK(fifo.pop(output.data(), output.size()) == 10);
    CHECK(std::memcmp(output.data(), input.data(), 10) == 0);
    CHECK(fifo.empty());

    // Pop on empty ring returns zero.
    CHECK(fifo.pop(output.data(), output.size()) == 0);

    // Partial pop honors max_length and keeps the remainder.
    CHECK(fifo.push(input.data(), input.size()));
    std::array<std::byte, 4> head{};
    CHECK(fifo.pop(head.data(), head.size()) == 4);
    CHECK(std::memcmp(head.data(), input.data(), 4) == 0);
    CHECK(fifo.size() == 6);
    CHECK(fifo.pop(output.data(), output.size()) == 6);
    CHECK(std::memcmp(output.data(), input.data() + 4, 6) == 0);
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

void test_full_boundary_and_rejection() {
    kfifo_test::begin_case("KfifoBytes full boundary / oversize rejection");
    KfifoBytes fifo(kCapacity);
    const auto full = make_pattern(kCapacity, 7);
    CHECK(fifo.push(full.data(), full.size()));
    CHECK(fifo.size() == kCapacity);

    // One more byte must fail without any partial write.
    const std::byte extra = std::byte{0xAB};
    CHECK(!fifo.push(&extra, 1));
    CHECK(fifo.size() == kCapacity);

    std::vector<std::byte> drained(kCapacity);
    CHECK(fifo.pop(drained.data(), drained.size()) == kCapacity);
    CHECK(drained == full);
    CHECK(fifo.empty());

    // Oversized requests are always rejected, even on an empty ring.
    const auto too_big = make_pattern(kCapacity + 1, 3);
    CHECK(!fifo.push(too_big.data(), too_big.size()));
    CHECK(fifo.empty());

    // Zero-length push/pop are harmless.
    CHECK(fifo.push(nullptr, 0));
    CHECK(fifo.empty());
    CHECK(fifo.pop(nullptr, 0) == 0);
    kfifo_test::end_case();
}

void test_physical_wrap_two_segments() {
    kfifo_test::begin_case("KfifoBytes physical end two-segment memcpy");
    KfifoBytes fifo(kCapacity);

    // Offset the consumer so the next write starts mid-array and must split.
    const auto warm = make_pattern(6, 1);
    CHECK(fifo.push(warm.data(), warm.size()));
    std::array<std::byte, 6> discard{};
    CHECK(fifo.pop(discard.data(), discard.size()) == 6);

    const auto split = make_pattern(12, 20);
    CHECK(fifo.push(split.data(), split.size()));

    ConstScatterView peek = fifo.peek_read(12);
    CHECK(peek.size() == 12);
    CHECK(peek.segments_count() == 2);
    CHECK(peek.segment(0).size() == 10);
    CHECK(peek.segment(1).size() == 2);
    const auto collected = gather(peek);
    CHECK(collected == split);

    // Peek must not consume.
    CHECK(fifo.size() == 12);
    std::vector<std::byte> popped(12);
    CHECK(fifo.pop(popped.data(), popped.size()) == 12);
    CHECK(popped == split);
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

void test_zero_copy_reserve_commit() {
    kfifo_test::begin_case("KfifoBytes zero-copy reserve/commit scatter view");
    KfifoBytes fifo(kCapacity);

    // Drive the head near the physical end.
    const auto warm = make_pattern(11, 5);
    CHECK(fifo.push(warm.data(), warm.size()));
    std::array<std::byte, 11> discard{};
    CHECK(fifo.pop(discard.data(), discard.size()) == 11);

    MutableScatterView reserved = fifo.reserve_write(10);
    CHECK(reserved.size() == 10);
    CHECK(reserved.segments_count() == 2);
    CHECK(reserved.segment(0).size() == 5);
    CHECK(reserved.segment(1).size() == 5);

    const auto payload = make_pattern(10, 40);
    CHECK(kfifo::copy_in(reserved, payload.data(), payload.size()));
    // Before commit the consumer sees nothing.
    CHECK(fifo.empty());
    fifo.commit_write(reserved);
    CHECK(fifo.size() == 10);

    ConstScatterView read = fifo.peek_read(10);
    CHECK(gather(read) == payload);
    fifo.consume_read(10);

    // Reservation bigger than free space yields an empty view only.
    CHECK(fifo.reserve_write(kCapacity + 1).empty());
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

void test_forced_uint32_wrap() {
    kfifo_test::begin_case("KfifoBytes forced uint32 0xFFFFFFFF -> 0 wrap");
    KfifoBytes fifo(kCapacity);
    const std::uint32_t near_top = 0xFFFFFFF8U;  // 8 bytes before wrap

    // Empty ring with both indices parked 16 below the wrap boundary.
    fifo.debug_reset_at(near_top, 0);
    CHECK(fifo.in_index() == near_top);
    CHECK(fifo.out_index() == near_top);
    CHECK(fifo.empty());

    // A 10-byte frame must split into 8 bytes before the physical end and
    // 2 bytes after it, while the logical index crosses 2^32 to 2.
    const auto crossing = make_pattern(10, 99);
    CHECK(fifo.push(crossing.data(), crossing.size()));
    CHECK(fifo.in_index() == near_top + 10U);  // 0x00000002
    CHECK(fifo.out_index() == near_top);
    CHECK(fifo.size() == 10);

    ConstScatterView view = fifo.peek_read(10);
    CHECK(view.segments_count() == 2);
    CHECK(view.segment(0).size() == 8);
    CHECK(view.segment(1).size() == 10 - 8);
    CHECK(gather(view) == crossing);

    std::vector<std::byte> output(10);
    CHECK(fifo.pop(output.data(), output.size()) == 10);
    CHECK(output == crossing);
    CHECK(fifo.out_index() == near_top + 10U);
    CHECK(fifo.empty());

    // Also exercise a full-capacity write landing exactly on the boundary.
    const auto full = make_pattern(kCapacity, 7);
    CHECK(fifo.push(full.data(), full.size()));
    CHECK(fifo.in_index() == (near_top + 10U + kCapacity));  // == 18
    std::vector<std::byte> full_out(kCapacity);
    CHECK(fifo.pop(full_out.data(), full_out.size()) == kCapacity);
    CHECK(full_out == full);
    CHECK(fifo.empty());

    // Steady-state churn driven from the wrap boundary itself.
    fifo.debug_reset_at(near_top, 0);
    XorShift32 rng(0xC0FFEE);
    std::vector<std::byte> shadow;
    shadow.reserve(4 * kCapacity);
    for (int iteration = 0; iteration < 20000; ++iteration) {
        if ((rng.next() & 1U) != 0U) {
            const std::size_t length =
                static_cast<std::size_t>(rng.range(1, kCapacity));
            const auto chunk = make_pattern(
                length, static_cast<std::uint8_t>(rng.next()));
            if (fifo.size() + length <= kCapacity) {
                CHECK(fifo.push(chunk.data(), chunk.size()));
                shadow.insert(shadow.end(), chunk.begin(), chunk.end());
            } else {
                CHECK(!fifo.push(chunk.data(), chunk.size()));
            }
        } else {
            const std::size_t max_length =
                static_cast<std::size_t>(rng.range(1, kCapacity));
            std::vector<std::byte> chunk(max_length);
            const std::size_t got = fifo.pop(chunk.data(), max_length);
            chunk.resize(got);
            CHECK(got <= shadow.size());
            CHECK(std::memcmp(chunk.data(), shadow.data(), got) == 0);
            shadow.erase(shadow.begin(),
                         shadow.begin() + static_cast<std::ptrdiff_t>(got));
        }
        CHECK(fifo.size() == shadow.size());
    }
    kfifo_test::end_case();
}

void test_wrap_with_preloaded_data() {
    kfifo_test::begin_case("KfifoBytes wrap boundary with preloaded payload");
    KfifoBytes fifo(kCapacity);
    const std::uint32_t near_top = 0xFFFFFFF8U;  // 8 bytes from wrap
    fifo.debug_reset_at(near_top, 4);            // 4 used, 12 free
    CHECK(fifo.size() == 4);

    // The preloaded region is uninitialized test storage; only validate the
    // framing geometry around it.
    CHECK(fifo.peek_read(4).size() == 4);

    const auto second = make_pattern(10, 50);
    CHECK(fifo.push(second.data(), second.size()));
    CHECK(fifo.in_index() == near_top + 14U);  // 0x00000006
    CHECK(fifo.size() == 14);

    // Discard the preloaded 4 bytes, then the freshly written 10 must read
    // back intact across the physical end.
    CHECK(fifo.pop(nullptr, 4) == 4);
    std::vector<std::byte> second_out(10);
    CHECK(fifo.pop(second_out.data(), second_out.size()) == 10);
    CHECK(second_out == second);
    CHECK(fifo.out_index() == near_top + 14U);
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

void test_natural_uint32_wrap() {
    kfifo_test::begin_case("KfifoBytes natural 2^32 wrap without test hook");
    constexpr std::size_t kSmallCapacity = 4;
    KfifoBytes fifo(kSmallCapacity);

    // Park near the boundary with the debug hook, then drive every byte
    // through ordinary push/pop so the wrap itself happens on real traffic.
    const std::uint32_t start = 0xFFFFFFF0U;
    fifo.debug_reset_at(start, 0);

    XorShift32 rng(0xBADF00D);
    std::uint32_t expected_in = start;
    std::uint32_t expected_out = start;
    bool saw_wrap = false;
    std::vector<std::byte> shadow;
    shadow.reserve(4 * kSmallCapacity);

    for (int iteration = 0; iteration < 200000; ++iteration) {
        if ((rng.next() & 1U) != 0U) {
            const std::size_t tx_length =
                static_cast<std::size_t>(rng.range(1, kSmallCapacity));
            const std::vector<std::byte> chunk = make_pattern(
                tx_length, static_cast<std::uint8_t>(rng.next()));
            if (fifo.size() + tx_length <= kSmallCapacity) {
                CHECK(fifo.push(chunk.data(), chunk.size()));
                shadow.insert(shadow.end(), chunk.begin(), chunk.end());
                expected_in += static_cast<std::uint32_t>(tx_length);
            } else {
                CHECK(!fifo.push(chunk.data(), chunk.size()));
            }
        } else {
            const std::size_t rx_capacity =
                static_cast<std::size_t>(rng.range(1, kSmallCapacity));
            std::vector<std::byte> chunk(rx_capacity);
            const std::size_t got = fifo.pop(chunk.data(), rx_capacity);
            chunk.resize(got);
            CHECK(got <= shadow.size());
            CHECK(std::memcmp(chunk.data(), shadow.data(), got) == 0);
            shadow.erase(shadow.begin(),
                         shadow.begin() + static_cast<std::ptrdiff_t>(got));
            expected_out += static_cast<std::uint32_t>(got);
        }
        CHECK(fifo.in_index() == expected_in);
        CHECK(fifo.out_index() == expected_out);
        CHECK(fifo.size() ==
              static_cast<std::size_t>(expected_in - expected_out));
        CHECK(fifo.size() == shadow.size());

        if (expected_in < start) {
            saw_wrap = true;  // unsigned index crossed 2^32 naturally
        }
    }
    CHECK(saw_wrap);
    kfifo_test::end_case();
}

}  // namespace

int main() {
    test_basic_push_pop();
    test_full_boundary_and_rejection();
    test_physical_wrap_two_segments();
    test_zero_copy_reserve_commit();
    test_forced_uint32_wrap();
    test_wrap_with_preloaded_data();
    test_natural_uint32_wrap();
    return kfifo_test::finish("kfifo_bytes");
}
