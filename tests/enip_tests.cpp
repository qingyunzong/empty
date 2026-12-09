#include "enip/enip.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ranges>
#include <span>
#include <thread>
#include <vector>

namespace {

using enip::CpfItemType;
using enip::ParseStatus;

int g_failures = 0;

#define CHECK(expression) do { \
    if (!(expression)) { \
        std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #expression, __FILE__, __LINE__); \
        ++g_failures; \
    } \
} while (false)

void put_be16(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 1] = static_cast<std::uint8_t>(value);
}

void put_be16(std::uint8_t* bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 1] = static_cast<std::uint8_t>(value);
}

void put_be32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        bytes[offset++] = static_cast<std::uint8_t>(value >> shift);
    }
}

void put_be64(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        bytes[offset++] = static_cast<std::uint8_t>(value >> shift);
    }
}

void append_be16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 8));
    bytes.push_back(static_cast<std::uint8_t>(value));
}

void append_item(std::vector<std::uint8_t>& cpf, std::uint16_t type, std::span<const std::uint8_t> data) {
    append_be16(cpf, type);
    append_be16(cpf, static_cast<std::uint16_t>(data.size()));
    cpf.insert(cpf.end(), data.begin(), data.end());
}

std::vector<std::uint8_t> make_rr_frame(std::uint32_t interface_handle, std::span<const std::uint8_t> cip_data) {
    std::vector<std::uint8_t> cpf;
    append_be16(cpf, 2);
    const std::array<std::uint8_t, 0> no_data{};
    append_item(cpf, static_cast<std::uint16_t>(CpfItemType::null_address), no_data);
    append_item(cpf, static_cast<std::uint16_t>(CpfItemType::unconnected_data), cip_data);

    std::vector<std::uint8_t> payload;
    payload.resize(6);
    put_be32(payload, 0, interface_handle);
    put_be16(payload, 4, 0x1234);
    payload.insert(payload.end(), cpf.begin(), cpf.end());

    std::vector<std::uint8_t> frame(24);
    put_be16(frame, 0, static_cast<std::uint16_t>(enip::Command::send_rr_data));
    put_be16(frame, 2, static_cast<std::uint16_t>(payload.size()));
    put_be32(frame, 4, 0x40000001);
    put_be64(frame, 12, 0x1122334455667788ULL);
    put_be32(frame, 20, 0);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

std::vector<std::uint8_t> make_rr_frame() {
    const std::array<std::uint8_t, 5> cip{0x01, 0x02, 0x03, 0x04, 0x05};
    return make_rr_frame(0, cip);
}

void test_header_and_stream() {
    const auto frame = make_rr_frame();
    auto result = enip::parse_frame(frame);
    CHECK(result.ok());
    CHECK(result.frame_size == frame.size());
    CHECK(result.frame.command == static_cast<std::uint16_t>(enip::Command::send_rr_data));
    CHECK(result.frame.payload_length == frame.size() - 24);
    CHECK(result.frame.has_send);
    CHECK(result.frame.send.timeout == 0x1234);
    CHECK(result.frame.send.interface_handle == 0);
    CHECK(result.frame.send.cpf.item_count == 2);
    CHECK(result.frame.send.cpf.data.length == 5);

    auto truncated = frame;
    truncated.pop_back();
    result = enip::parse_frame(truncated);
    CHECK(result.status == ParseStatus::need_more_data);
    CHECK(result.frame_size == frame.size());

    auto stream = frame;
    stream.insert(stream.end(), frame.begin(), frame.end());
    auto validation = enip::validate_stream(stream);
    auto fast_validation = enip::validate_stream_fast(stream);
    CHECK(validation.status == ParseStatus::ok);
    CHECK(fast_validation.status == ParseStatus::ok);
    CHECK(validation.frames == 2);
    CHECK(fast_validation.frames == 2);
    CHECK(validation.bytes_consumed == stream.size());
    CHECK(fast_validation.bytes_consumed == stream.size());

    auto partial = stream;
    partial.pop_back();
    validation = enip::validate_stream(partial);
    fast_validation = enip::validate_stream_fast(partial);
    CHECK(validation.status == ParseStatus::ok);
    CHECK(fast_validation.status == ParseStatus::ok);
    CHECK(validation.frames == 1);
    CHECK(fast_validation.frames == 1);
    CHECK(validation.bytes_consumed == frame.size());
    CHECK(fast_validation.bytes_consumed == frame.size());
}

void test_length_limit_and_datagram() {
    std::array<std::uint8_t, 24> header{};
    put_be16(header.data(), 0, static_cast<std::uint16_t>(enip::Command::nop));
    put_be16(header.data(), 2, 65511);
    std::vector<std::uint8_t> max_frame(header.begin(), header.end());
    max_frame.resize(24 + 65511, 0);
    auto result = enip::parse_frame(max_frame);
    CHECK(result.ok());
    CHECK(result.frame_size == 24 + 65511);

    put_be16(header.data(), 2, 65512);
    result = enip::parse_frame(header);
    CHECK(result.status == ParseStatus::length_exceeds_protocol_limit);
    CHECK(result.error_offset == 2);
    CHECK(enip::validate_stream_fast(header).status == ParseStatus::length_exceeds_protocol_limit);

    const auto good = make_rr_frame();
    auto with_tail = good;
    with_tail.push_back(0);
    result = enip::parse_datagram(with_tail);
    CHECK(result.status == ParseStatus::datagram_trailing_bytes);

    result = enip::parse_datagram(good);
    CHECK(result.ok());

    result = enip::parse_datagram(good | std::views::take(2));
    CHECK(result.status == ParseStatus::datagram_truncated);
}

void test_send_validation() {
    const std::array<std::uint8_t, 5> cip{1, 2, 3, 4, 5};
    auto bad_handle = make_rr_frame(0x00000001, cip);
    auto result = enip::parse_frame(bad_handle);
    CHECK(result.status == ParseStatus::invalid_interface_handle);
    CHECK(result.error_offset == 24);
    CHECK(enip::validate_stream_fast(bad_handle).status == ParseStatus::invalid_interface_handle);

    enip::ParseOptions relaxed{};
    relaxed.require_zero_interface_handle = false;
    result = enip::parse_frame(bad_handle, relaxed);
    CHECK(result.ok());
    CHECK(result.frame.send.interface_handle == 1);

    auto frame = make_rr_frame();
    auto short_prefix = frame;
    short_prefix.resize(27);
    put_be16(short_prefix.data(), 2, 3);
    result = enip::parse_frame(short_prefix);
    CHECK(result.status == ParseStatus::invalid_send_prefix);
}

void test_cpf_closure() {
    std::vector<std::uint8_t> cpf;
    append_be16(cpf, 2);
    const std::array<std::uint8_t, 0> no_data{};
    append_item(cpf, static_cast<std::uint16_t>(CpfItemType::null_address), no_data);
    append_item(cpf, static_cast<std::uint16_t>(CpfItemType::unconnected_data), no_data);

    enip::CpfReader reader;
    auto open_result = enip::open_cpf(cpf, reader);
    CHECK(open_result.ok());
    CHECK(reader.item_count() == 2);

    enip::CpfItemView item;
    CHECK(reader.next(item).ok());
    CHECK(item.type_id == static_cast<std::uint16_t>(CpfItemType::null_address));
    CHECK(reader.next(item).ok());
    CHECK(item.type_id == static_cast<std::uint16_t>(CpfItemType::unconnected_data));
    CHECK(reader.finish().ok());
    CHECK(reader.next(item).status == ParseStatus::cpf_reader_exhausted);

    std::vector<std::uint8_t> missing_header{0x00, 0x01, 0x00, 0xb2, 0x00, 0x01};
    enip::CpfView view;
    CHECK(enip::parse_cpf(missing_header, view).status == ParseStatus::cpf_truncated_item_data);

    auto trailing = cpf;
    trailing.push_back(0);
    CHECK(enip::parse_cpf(trailing, view).status == ParseStatus::cpf_tail_not_consumed);

    auto count_mismatch = cpf;
    put_be16(count_mismatch.data(), 0, 1);
    CHECK(enip::parse_cpf(count_mismatch, view).status == ParseStatus::cpf_tail_not_consumed);

    std::vector<std::uint8_t> one_byte{0x00};
    CHECK(enip::parse_cpf(one_byte, view).status == ParseStatus::cpf_truncated_item_count);

    std::vector<std::uint8_t> empty;
    CHECK(enip::parse_cpf(empty, view).status == ParseStatus::cpf_truncated_item_count);

    std::vector<std::uint8_t> zero_items{0, 0};
    CHECK(enip::parse_cpf(zero_items, view).ok());
    CHECK(view.item_count == 0);
}

void test_send_item_pairs() {
    const auto rr = make_rr_frame();
    CHECK(enip::parse_datagram(rr).ok());

    auto bad_rr = rr;
    const std::size_t cpf_count_offset = 30;
    put_be16(bad_rr.data(), cpf_count_offset, 1);
    CHECK(enip::parse_frame(bad_rr).status == ParseStatus::cpf_tail_not_consumed);

    auto only_one_item = rr;
    put_be16(only_one_item.data(), cpf_count_offset, 1);
    const auto current_payload_length = enip::read_be16(only_one_item.data(), 2);
    const std::uint16_t new_payload_length = static_cast<std::uint16_t>(current_payload_length - 9);
    put_be16(only_one_item.data(), 2, new_payload_length);
    only_one_item.resize(24 + static_cast<std::size_t>(new_payload_length));
    CHECK(enip::parse_frame(only_one_item).status == ParseStatus::invalid_send_item_count);

    auto bad_type = rr;
    put_be16(bad_type.data(), 32, static_cast<std::uint16_t>(CpfItemType::connected_address));
    CHECK(enip::parse_frame(bad_type).status == ParseStatus::invalid_send_address_item);
    CHECK(enip::validate_stream_fast(bad_type).status == ParseStatus::invalid_send_address_item);

    std::vector<std::uint8_t> cpf;
    append_be16(cpf, 2);
    const std::array<std::uint8_t, 4> connected_id{0, 0, 0, 7};
    append_item(cpf, static_cast<std::uint16_t>(CpfItemType::connected_address), connected_id);
    const std::array<std::uint8_t, 2> cip{0x42, 0x03};
    append_item(cpf, static_cast<std::uint16_t>(CpfItemType::connected_data), cip);

    std::vector<std::uint8_t> payload;
    payload.resize(6, 0);
    payload.insert(payload.end(), cpf.begin(), cpf.end());
    std::vector<std::uint8_t> unit(24, 0);
    put_be16(unit.data(), 0, static_cast<std::uint16_t>(enip::Command::send_unit_data));
    put_be16(unit.data(), 2, static_cast<std::uint16_t>(payload.size()));
    unit.insert(unit.end(), payload.begin(), payload.end());

    auto result = enip::parse_datagram(unit);
    CHECK(result.ok());
    CHECK(result.frame.send.cpf.address.length == 4);
    CHECK(result.frame.send.cpf.data.type_id == static_cast<std::uint16_t>(CpfItemType::connected_data));
}

void test_options_and_generic_cpf() {
    std::vector<std::uint8_t> cpf;
    append_be16(cpf, 3);
    const std::array<std::uint8_t, 2> first{0x01, 0x02};
    const std::array<std::uint8_t, 3> second{0x03, 0x04, 0x05};
    const std::array<std::uint8_t, 1> third{0x06};
    append_item(cpf, 0x1234, first);
    append_item(cpf, 0x5678, second);
    append_item(cpf, 0x9abc, third);

    enip::CpfView view;
    auto result = enip::parse_cpf(cpf, view);
    CHECK(result.ok());
    CHECK(view.item_count == 3);
    CHECK(view.parsed_item_count == 3);
    CHECK(view.encoded_size == cpf.size());

    auto frame = make_rr_frame();
    enip::ParseOptions options{};
    options.validate_send_commands = false;
    result = enip::parse_frame(frame, options);
    CHECK(result.ok());
    CHECK(!result.frame.has_send);

    options = enip::ParseOptions{};
    options.require_send_address_data_pair = false;
    result = enip::parse_frame(frame, options);
    CHECK(result.ok());
    CHECK(result.frame.has_send);

    auto bad_closure = frame;
    bad_closure.push_back(0);
    put_be16(bad_closure.data(), 2, enip::read_be16(bad_closure.data(), 2) + 1);
    CHECK(enip::validate_stream_fast(bad_closure, options).status == ParseStatus::cpf_tail_not_consumed);
}

void test_fuzz_like_bounds() {
    const auto reference = make_rr_frame();
    for (std::uint16_t value = 65500; value != 0; ++value) {
        std::vector<std::uint8_t> bytes(reference.begin(), reference.end());
        put_be16(bytes.data(), 2, value);
        bytes.resize(std::min(bytes.size(), static_cast<std::size_t>(24) + value), 0);
        auto result = enip::parse_frame(bytes);
        if (value <= 65511) {
            CHECK(result.status == ParseStatus::need_more_data || result.ok());
        } else {
            CHECK(result.status == ParseStatus::length_exceeds_protocol_limit);
        }
    }
}

void test_concurrent_readers() {
    const auto frame = make_rr_frame();
    constexpr int thread_count = 8;
    constexpr int iterations = 5000;
    std::vector<std::thread> threads;
    std::array<int, thread_count> failures{};

    for (int worker = 0; worker < thread_count; ++worker) {
        threads.emplace_back([&, worker] {
            for (int iteration = 0; iteration < iterations; ++iteration) {
                auto result = enip::parse_datagram(frame);
                if (!result.ok() || result.frame_size != frame.size()) {
                    ++failures[static_cast<std::size_t>(worker)];
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(std::ranges::all_of(failures, [](int count) { return count == 0; }));
}

constexpr bool compile_time_parse() {
    std::array<std::uint8_t, 15> cpf{
        0x00, 0x02,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0xb2, 0x00, 0x05,
        0x01, 0x02, 0x03, 0x04, 0x05
    };
    enip::CpfView view;
    auto result = enip::parse_cpf(cpf, view);
    return result.ok() && view.data.length == 5 && view.encoded_size == cpf.size();
}

static_assert(compile_time_parse());

}  // namespace

int main() {
    test_header_and_stream();
    test_length_limit_and_datagram();
    test_send_validation();
    test_cpf_closure();
    test_send_item_pairs();
    test_options_and_generic_cpf();
    test_fuzz_like_bounds();
    test_concurrent_readers();
    return g_failures;
}
