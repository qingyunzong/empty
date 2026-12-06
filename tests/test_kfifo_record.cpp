#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

#include "kfifo/kfifo_record.hpp"
#include "test_helpers.hpp"

using kfifo::KfifoRecord;
using kfifo_test::XorShift32;

namespace {

using Record = std::vector<std::byte>;

std::vector<std::byte> make_record(std::size_t length, std::uint8_t seed) {
    std::vector<std::byte> record(length);
    for (std::size_t i = 0; i < length; ++i) {
        record[i] =
            static_cast<std::byte>(seed + static_cast<std::uint8_t>(i * 7));
    }
    return record;
}

template <std::size_t HeaderBytes>
void test_basic_records() {
    kfifo_test::begin_case("KfifoRecord basic framing");
    KfifoRecord<HeaderBytes> fifo(64);
    CHECK(fifo.kHeaderSize == HeaderBytes);
    CHECK(fifo.empty());
    CHECK(fifo.peek_length() == -1);

    const Record a = make_record(10, 1);
    const Record b = make_record(1, 200);
    const Record empty_record;
    CHECK(fifo.push_record(a.data(), a.size()));
    CHECK(fifo.push_record(b.data(), b.size()));
    CHECK(fifo.push_record(empty_record.data(), empty_record.size()));
    CHECK(!fifo.empty());

    CHECK(fifo.peek_length() == static_cast<long>(a.size()));
    std::array<std::byte, 10> buffer{};
    CHECK(fifo.pop_record(buffer.data(), buffer.size()) == 10);
    CHECK(std::memcmp(buffer.data(), a.data(), a.size()) == 0);

    CHECK(fifo.peek_length() == 1);
    CHECK(fifo.skip_record());

    // Zero-length record: peek reports 0 and it still consumes a frame.
    CHECK(fifo.peek_length() == 0);
    auto zero_view = fifo.peek_record();
    CHECK(zero_view.empty());
    fifo.consume_record(zero_view);
    CHECK(fifo.empty());
    CHECK(fifo.peek_length() == -1);
    CHECK(!fifo.skip_record());
    kfifo_test::end_case();
}

template <std::size_t HeaderBytes>
void test_atomic_full_rejection() {
    kfifo_test::begin_case("KfifoRecord all-or-nothing / full boundary");
    KfifoRecord<HeaderBytes> fifo(32);

    const Record large = make_record(32 - HeaderBytes + 1, 9);
    CHECK(!fifo.push_record(large.data(), large.size()));
    CHECK(fifo.empty());

    // Exactly capacity minus header fits.
    const Record exact = make_record(32 - HeaderBytes, 11);
    CHECK(fifo.push_record(exact.data(), exact.size()));
    CHECK(fifo.byte_size() == 32);

    const std::byte one_more = std::byte{1};
    CHECK(!fifo.push_record(&one_more, 1));
    CHECK(fifo.byte_size() == 32);

    std::vector<std::byte> out(exact.size());
    CHECK(fifo.pop_record(out.data(), out.size()) ==
          static_cast<long>(exact.size()));
    CHECK(out == exact);
    CHECK(fifo.empty());

    // pop_record keeps the frame when the destination is too small.
    const Record frame = make_record(20, 4);
    CHECK(fifo.push_record(frame.data(), frame.size()));
    std::array<std::byte, 8> small{};
    CHECK(fifo.pop_record(small.data(), small.size()) == -3);
    CHECK(fifo.peek_length() == 20);
    std::vector<std::byte> big(20);
    CHECK(fifo.pop_record(big.data(), big.size()) == 20);
    CHECK(big == frame);
    kfifo_test::end_case();
}

template <std::size_t HeaderBytes>
void test_peek_two_segments_and_skip_batch() {
    kfifo_test::begin_case("KfifoRecord peek scatter view + batch skip");
    constexpr std::size_t kCapacity = 256;
    KfifoRecord<HeaderBytes> fifo(kCapacity);

    // Place `out` at mid-capacity so a payload can both straddle the
    // physical end and fit inside the ring's logical capacity.
    constexpr std::uint32_t kOffset =
        static_cast<std::uint32_t>(kCapacity / 2);
    fifo.bytes().debug_reset_at(kOffset, 0);
    CHECK(fifo.bytes().out_index() == kOffset);

    const std::size_t payload_offset =
        static_cast<std::size_t>(kOffset) + HeaderBytes;
    const std::size_t physical_remaining = kCapacity - payload_offset;
    // Payload larger than the physical tail (so it wraps) but smaller than
    // the whole logical capacity (so the frame still fits once).
    const std::size_t first_length = physical_remaining + (physical_remaining / 2U);
    CHECK(first_length < kCapacity - HeaderBytes);
    CHECK(first_length > physical_remaining);
    const Record first = make_record(first_length, 30);
    const Record second = make_record(6, 70);
    CHECK(fifo.push_record(first.data(), first.size()));

    auto view = fifo.peek_record();
    CHECK(view.size() == first.size());
    CHECK(view.segments_count() == 2);
    CHECK(view.segment(0).size() == kCapacity - payload_offset);
    CHECK(view.segment(1).size() ==
          first.size() - (kCapacity - payload_offset));
    std::vector<std::byte> gathered(view.size());
    CHECK(kfifo::copy_out(gathered.data(), gathered.size(), view));
    CHECK(gathered == first);

    // Peek is non-destructive.
    CHECK(fifo.peek_length() == static_cast<long>(first.size()));
    // A second record fits in whatever logical space remains.
    CHECK(fifo.push_record(second.data(), second.size()));
    CHECK(fifo.skip_record());  // drop first
    CHECK(fifo.skip_records(10) == 1);
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

template <std::size_t HeaderBytes>
void test_zero_copy_reserve_commit() {
    kfifo_test::begin_case("KfifoRecord zero-copy reserve/commit");
    KfifoRecord<HeaderBytes> fifo(32);

    const Record warm = make_record(12, 2);
    CHECK(fifo.push_record(warm.data(), warm.size()));
    CHECK(fifo.skip_record());

    const Record payload = make_record(15, 60);
    auto reserved = fifo.reserve_record(payload.size());
    CHECK(reserved.size() == payload.size());
    CHECK(kfifo::copy_in(reserved, payload.data(), payload.size()));
    CHECK(fifo.empty());  // not committed yet
    fifo.commit_record(reserved);
    CHECK(!fifo.empty());

    auto view = fifo.peek_record();
    CHECK(view.size() == payload.size());
    std::vector<std::byte> got(view.size());
    CHECK(kfifo::copy_out(got.data(), got.size(), view));
    CHECK(got == payload);
    fifo.consume_record(view);
    CHECK(fifo.empty());

    // Oversized reservation returns an empty view and reserves nothing.
    CHECK(fifo.reserve_record(64).empty());
    CHECK(fifo.empty());

    // Cancel leaves the ring untouched.
    auto cancelled = fifo.reserve_record(4);
    CHECK(cancelled.size() == 4);
    fifo.cancel_record();
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

template <std::size_t HeaderBytes>
void test_forced_wrap_framing() {
    kfifo_test::begin_case("KfifoRecord forced uint32 wrap framing");
    constexpr std::size_t kCapacity = 32;
    KfifoRecord<HeaderBytes> fifo(kCapacity);
    const std::uint32_t near_top = 0xFFFFFFF4U;  // 12 bytes from wrap
    fifo.debug_reset_at(near_top, 0);

    XorShift32 rng(static_cast<std::uint32_t>(0x5151 + HeaderBytes));
    std::deque<Record> shadow;
    std::size_t queued_bytes = 0;

    for (int iteration = 0; iteration < 30000; ++iteration) {
        const bool producer_turn =
            shadow.empty() || (rng.next() & 1U) != 0U;
        if (producer_turn) {
            const std::size_t length =
                static_cast<std::size_t>(rng.range(0, 20));
            const Record record = make_record(
                length, static_cast<std::uint8_t>(rng.next()));
            const std::size_t frame = HeaderBytes + length;
            if (queued_bytes + frame <= kCapacity) {
                CHECK(fifo.push_record(record.data(), record.size()));
                shadow.push_back(record);
                queued_bytes += frame;
            } else {
                CHECK(!fifo.push_record(record.data(), record.size()));
            }
        } else {
            const Record& expected = shadow.front();
            CHECK(fifo.peek_length() == static_cast<long>(expected.size()));
            auto view = fifo.peek_record();
            CHECK(view.size() == expected.size());
            std::vector<std::byte> got(view.size());
            if (view.size() > 0) {
                CHECK(kfifo::copy_out(got.data(), got.size(), view));
                CHECK(got == expected);
            }
            fifo.consume_record(view);
            queued_bytes -= HeaderBytes + expected.size();
            shadow.pop_front();
        }
        CHECK(fifo.byte_size() == queued_bytes);
    }

    // Drain remainder past the natural wrap point(s).
    while (!shadow.empty()) {
        const Record expected = shadow.front();
        std::vector<std::byte> got(expected.size() + 1);
        const long result = fifo.pop_record(got.data(), got.size());
        CHECK(result == static_cast<long>(expected.size()));
        got.resize(expected.size());
        CHECK(got == expected);
        shadow.pop_front();
    }
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

template <std::size_t HeaderBytes>
void test_header_straddles_physical_end() {
    kfifo_test::begin_case("KfifoRecord length header split across wrap");
    constexpr std::size_t kCapacity = 16;
    KfifoRecord<HeaderBytes> fifo(kCapacity);

    // Advance out so only HeaderBytes-1 physical slots remain before the
    // physical end: the length prefix itself must be read in two segments.
    const std::size_t offset = kCapacity - (HeaderBytes - 1U);
    // Park an empty ring at a monotonic index whose physical slot is
    // `offset` (index may itself be just `offset`, the ring starts empty).
    fifo.bytes().debug_reset_at(static_cast<std::uint32_t>(offset), 0);
    CHECK(fifo.bytes().out_index() == offset);

    const Record frame = make_record(2, 77);
    CHECK(fifo.push_record(frame.data(), frame.size()));
    CHECK(fifo.bytes().out_index() == offset);
    auto header_view = fifo.bytes().peek_read_relaxed(HeaderBytes);
    if (HeaderBytes == 1U) {
        // A 1-byte header cannot be split; it starts exactly at slot 0.
        CHECK(header_view.segments_count() == 1);
        CHECK(header_view.segment(0).size() == 1U);
    } else {
        CHECK(header_view.segments_count() == 2);
        CHECK(header_view.segment(0).size() == HeaderBytes - 1U);
        CHECK(header_view.segment(1).size() == 1U);
    }

    CHECK(fifo.peek_length() == static_cast<long>(frame.size()));
    auto payload_view = fifo.peek_record();
    std::vector<std::byte> got(payload_view.size());
    CHECK(kfifo::copy_out(got.data(), got.size(), payload_view));
    CHECK(got == frame);
    fifo.consume_record(payload_view);
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

template <std::size_t HeaderBytes>
void test_drain_visitor() {
    kfifo_test::begin_case("KfifoRecord drain visitor batch consume");
    KfifoRecord<HeaderBytes> fifo(64);
    for (std::uint8_t i = 0; i < 5; ++i) {
        const Record record = make_record(3, i);
        CHECK(fifo.push_record(record.data(), record.size()));
    }

    int visited = 0;
    const std::size_t consumed = fifo.drain(
        [&visited](kfifo::ConstScatterView view) {
            CHECK(view.size() == 3);
            ++visited;
            return visited < 3;  // stop after consuming two records
        });
    CHECK(consumed == 2);
    CHECK(fifo.peek_length() == 3);
    CHECK(fifo.skip_records(10) == 3);
    CHECK(fifo.empty());
    kfifo_test::end_case();
}

}  // namespace

int main() {
    test_basic_records<1>();
    test_basic_records<2>();
    test_basic_records<4>();
    test_atomic_full_rejection<1>();
    test_atomic_full_rejection<2>();
    test_atomic_full_rejection<4>();
    test_peek_two_segments_and_skip_batch<1>();
    test_peek_two_segments_and_skip_batch<2>();
    test_peek_two_segments_and_skip_batch<4>();
    test_zero_copy_reserve_commit<1>();
    test_zero_copy_reserve_commit<2>();
    test_zero_copy_reserve_commit<4>();
    test_forced_wrap_framing<1>();
    test_forced_wrap_framing<2>();
    test_forced_wrap_framing<4>();
    test_header_straddles_physical_end<1>();
    test_header_straddles_physical_end<2>();
    test_header_straddles_physical_end<4>();
    test_drain_visitor<1>();
    test_drain_visitor<2>();
    test_drain_visitor<4>();
    return kfifo_test::finish("kfifo_record");
}
