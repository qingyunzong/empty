// SPDX-License-Identifier: MIT
#include "test_framework.hpp"

#include "skmap/scatterlist.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace {

skmap::ByteView bytes(const std::string& text) {
    return skmap::ByteView(reinterpret_cast<const skmap::Byte*>(text.data()), text.size());
}

std::string as_string(const skmap::Byte* pointer, std::size_t length) {
    return std::string(reinterpret_cast<const char*>(pointer), length);
}

std::uint32_t xorshift32(std::uint32_t& state) {
    std::uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

} // namespace

SK_TEST(scatterlist_multi_fragment_layout) {
    skmap::SkMsg message;
    message.append(bytes("01234567"));
    message.append(bytes("ABCDEFGH"));
    message.append(bytes("ijklmnop"));

    SK_CHECK_EQ(message.size(), static_cast<std::size_t>(24));
    SK_CHECK_EQ(message.fragment_count(), static_cast<std::size_t>(3));
    SK_CHECK(message.equals(bytes("01234567ABCDEFGHijklmnop")));
    SK_CHECK_EQ(message.byte_at(0), static_cast<skmap::Byte>('0'));
    SK_CHECK_EQ(message.byte_at(23), static_cast<skmap::Byte>('p'));
}

SK_TEST(scatterlist_pull_single_fragment_zero_copy_view) {
    skmap::SkMsg message(bytes("abcdefgh"));

    SK_CHECK(message.pull_data(2, 6));
    SK_CHECK(message.has_view());
    SK_CHECK_EQ(message.data_length(), static_cast<std::size_t>(4));
    SK_CHECK(!message.view_is_copy());
    SK_CHECK_EQ(as_string(message.data(), message.data_length()), std::string("cdef"));
    SK_CHECK_EQ(message.data(), message.data_end() - 4);
}

SK_TEST(scatterlist_pull_cross_boundary_linearizes) {
    skmap::SkMsg message;
    message.append(bytes("01234567"));
    message.append(bytes("ABCDEFGH"));
    message.append(bytes("ijklmnop"));

    SK_CHECK(message.pull_data(5, 19));
    SK_CHECK_EQ(message.data_length(), static_cast<std::size_t>(14));
    SK_CHECK(message.view_is_copy());
    SK_CHECK_EQ(as_string(message.data(), message.data_length()),
                std::string("567ABCDEFGHijk"));
}

SK_TEST(scatterlist_pull_empty_interval) {
    skmap::SkMsg message(bytes("abcd"));
    SK_CHECK(message.pull_data(2, 2));
    SK_CHECK_EQ(message.data_length(), static_cast<std::size_t>(0));
    SK_CHECK(message.data() == nullptr);
}

SK_TEST(scatterlist_pull_rejects_out_of_range) {
    skmap::SkMsg message(bytes("abcd"));
    SK_CHECK(!message.pull_data(0, 5));
    SK_CHECK(!message.pull_data(20, 10));
    SK_CHECK(!message.pull_data(5, 6));
}

SK_TEST(scatterlist_push_header_at_front) {
    skmap::SkMsg message;
    message.append(bytes("payload"));

    skmap::MutableByteView header = message.push_data(0, 4);
    SK_CHECK_EQ(header.size(), static_cast<std::size_t>(4));
    for (std::size_t i = 0; i < header.size(); ++i) {
        header[i] = static_cast<skmap::Byte>('H');
    }

    SK_CHECK_EQ(message.size(), static_cast<std::size_t>(11));
    SK_CHECK_EQ(message.fragment_count(), static_cast<std::size_t>(2));
    SK_CHECK(message.equals(bytes("HHHHpayload")));

    SK_CHECK(message.pull_data(0, 11));
    SK_CHECK_EQ(as_string(message.data(), message.data_length()), std::string("HHHHpayload"));
}

SK_TEST(scatterlist_push_interior_splits_fragment) {
    skmap::SkMsg message(bytes("abcdef"));
    skmap::MutableByteView inserted = message.push_data(3, 2);
    SK_CHECK_EQ(inserted.size(), static_cast<std::size_t>(2));
    inserted[0] = static_cast<skmap::Byte>('X');
    inserted[1] = static_cast<skmap::Byte>('Y');

    SK_CHECK_EQ(message.size(), static_cast<std::size_t>(8));
    SK_CHECK_EQ(message.fragment_count(), static_cast<std::size_t>(3));
    SK_CHECK(message.equals(bytes("abcXYdef")));
}

SK_TEST(scatterlist_push_at_end_appends) {
    skmap::SkMsg message(bytes("abc"));
    skmap::MutableByteView tail = message.push_data(3, 3);
    tail[0] = static_cast<skmap::Byte>('d');
    tail[1] = static_cast<skmap::Byte>('e');
    tail[2] = static_cast<skmap::Byte>('f');
    SK_CHECK(message.equals(bytes("abcdef")));
    SK_CHECK_EQ(message.fragment_count(), static_cast<std::size_t>(2));
}

SK_TEST(scatterlist_push_rejects_bad_start) {
    skmap::SkMsg message(bytes("abc"));
    SK_CHECK(message.push_data(4, 2).empty());
    SK_CHECK(message.push_data(0, 0).empty());
    SK_CHECK_EQ(message.size(), static_cast<std::size_t>(3));
}

SK_TEST(scatterlist_pop_trim_middle_cross_fragments) {
    skmap::SkMsg message;
    message.append(bytes("01234567"));
    message.append(bytes("ABCDEFGH"));
    message.append(bytes("ijklmnop"));

    SK_CHECK(message.pop_data(4, 10));
    SK_CHECK_EQ(message.size(), static_cast<std::size_t>(14));
    SK_CHECK_EQ(message.fragment_count(), static_cast<std::size_t>(3));
    SK_CHECK(message.equals(bytes("0123GHijklmnop")));
}

SK_TEST(scatterlist_pop_reclaims_whole_fragment) {
    skmap::SkMsg message;
    message.append(bytes("01234567"));
    message.append(bytes("ABCDEFGH"));
    message.append(bytes("ijklmnop"));

    SK_CHECK(message.pop_data(8, 8));
    SK_CHECK_EQ(message.size(), static_cast<std::size_t>(16));
    SK_CHECK_EQ(message.fragment_count(), static_cast<std::size_t>(2));
    SK_CHECK(message.equals(bytes("01234567ijklmnop")));
}

SK_TEST(scatterlist_pop_front_and_back) {
    skmap::SkMsg message(bytes("abcdefgh"));
    SK_CHECK(message.pop_data(0, 3));
    SK_CHECK(message.equals(bytes("defgh")));
    SK_CHECK(message.pop_data(2, 2));
    SK_CHECK(message.equals(bytes("deh")));
    SK_CHECK(message.pop_data(2, 1));
    SK_CHECK(message.equals(bytes("de")));
}

SK_TEST(scatterlist_pop_rejects_out_of_range) {
    skmap::SkMsg message(bytes("abcd"));
    SK_CHECK(!message.pop_data(0, 5));
    SK_CHECK(!message.pop_data(20, 2));
    SK_CHECK(!message.pop_data(3, 2));
    SK_CHECK(message.equals(bytes("abcd")));
}

SK_TEST(scatterlist_ring_growth_and_many_fragments) {
    skmap::SkMsg message;
    std::string expected;
    for (std::size_t i = 0; i < 40; ++i) {
        const char ch = static_cast<char>('a' + (i % 26U));
        const std::string one(1, ch);
        message.append(bytes(one));
        expected.push_back(ch);
    }
    SK_CHECK_EQ(message.fragment_count(), static_cast<std::size_t>(40));
    SK_CHECK_EQ(message.size(), static_cast<std::size_t>(40));
    SK_CHECK(message.equals(bytes(expected)));
}

SK_TEST(fragment_ring_insert_and_erase) {
    skmap::FragmentRing ring(4);
    ring.push_back(skmap::Fragment::owned(bytes("a")));
    ring.push_back(skmap::Fragment::owned(bytes("b")));
    ring.push_back(skmap::Fragment::owned(bytes("c")));
    SK_CHECK_EQ(ring.size(), static_cast<std::size_t>(3));

    ring.insert(0, skmap::Fragment::owned(bytes("Z")));
    SK_CHECK_EQ(ring.size(), static_cast<std::size_t>(4));
    SK_CHECK_EQ(as_string(ring.at(0).data(), ring.at(0).length()), std::string("Z"));
    SK_CHECK_EQ(as_string(ring.at(1).data(), ring.at(1).length()), std::string("a"));

    ring.erase(1);
    SK_CHECK_EQ(ring.size(), static_cast<std::size_t>(3));
    SK_CHECK_EQ(as_string(ring.at(0).data(), ring.at(0).length()), std::string("Z"));
    SK_CHECK_EQ(as_string(ring.at(1).data(), ring.at(1).length()), std::string("b"));
}

SK_TEST(scatterlist_split_front_shares_payload) {
    skmap::SkMsg message;
    message.append(bytes("0123"));
    message.append(bytes("4567"));

    skmap::SkMsg head = message.split_front(5);
    SK_CHECK(head.equals(bytes("01234")));
    SK_CHECK(message.equals(bytes("567")));
    SK_CHECK_EQ(head.fragment_count(), static_cast<std::size_t>(2));
    SK_CHECK_EQ(message.fragment_count(), static_cast<std::size_t>(1));
}

SK_TEST(scatterlist_free_function_aliases_and_requests) {
    skmap::SkMsg message(bytes("abcdef"));

    SK_CHECK(skmap::msg_pull_data(message, 1, 5));
    SK_CHECK_EQ(message.data_length(), static_cast<std::size_t>(4));

    skmap::MutableByteView view = skmap::msg_push_data(message, 0, 2);
    SK_CHECK_EQ(view.size(), static_cast<std::size_t>(2));
    SK_CHECK(skmap::msg_pop_data(message, 0, 2));

    skmap::msg_apply_bytes(message, 42);
    skmap::msg_cork_bytes(message, 7);
    SK_CHECK_EQ(message.apply_request(), static_cast<std::uint64_t>(42));
    SK_CHECK_EQ(message.cork_request(), static_cast<std::uint64_t>(7));
    SK_CHECK_EQ(message.take_apply_request(), static_cast<std::uint64_t>(42));
    SK_CHECK_EQ(message.take_cork_request(), static_cast<std::uint64_t>(7));
}

SK_TEST(scatterlist_random_slice_consistency_against_model) {
    std::uint32_t rng_state = 0x12345678U;
    std::vector<skmap::Byte> model;
    skmap::SkMsg message;

    auto append_random_chunk = [&](std::size_t max_len) {
        const std::size_t len = 1U + static_cast<std::size_t>(xorshift32(rng_state) % max_len);
        std::vector<skmap::Byte> chunk(len);
        for (skmap::Byte& value : chunk) {
            value = static_cast<skmap::Byte>(xorshift32(rng_state) & 0xFFU);
        }
        model.insert(model.end(), chunk.begin(), chunk.end());
        message.append(skmap::ByteView(chunk.data(), chunk.size()));
    };

    for (std::size_t i = 0; i < 6; ++i) {
        append_random_chunk(5);
    }

    for (std::size_t step = 0; step < 400; ++step) {
        const std::uint32_t op = xorshift32(rng_state) % 4U;

        if (op == 0U || model.size() < 2U) {
            append_random_chunk(6);
        } else if (op == 1U) {
            const std::size_t start = static_cast<std::size_t>(xorshift32(rng_state) % model.size());
            const std::size_t len = 1U + static_cast<std::size_t>(xorshift32(rng_state) % 5U);
            const std::size_t actual_len = std::min(len, model.size() - start);
            const std::size_t insert_len = 1U + static_cast<std::size_t>(xorshift32(rng_state) % 4U);

            skmap::MutableByteView inserted = message.push_data(start, insert_len);
            SK_CHECK_EQ(inserted.size(), insert_len);
            std::vector<skmap::Byte> header(insert_len);
            for (skmap::Byte& value : header) {
                value = static_cast<skmap::Byte>(xorshift32(rng_state) & 0xFFU);
            }
            for (std::size_t i = 0; i < insert_len; ++i) {
                inserted[i] = header[i];
            }
            model.insert(model.begin() + static_cast<std::ptrdiff_t>(start),
                         header.begin(), header.end());
            (void)actual_len;
        } else if (op == 2U) {
            const std::size_t start = static_cast<std::size_t>(xorshift32(rng_state) % model.size());
            const std::size_t len = 1U + static_cast<std::size_t>(xorshift32(rng_state) % 6U);
            const std::size_t actual_len = std::min(len, model.size() - start);
            SK_CHECK(message.pop_data(start, actual_len));
            model.erase(model.begin() + static_cast<std::ptrdiff_t>(start),
                        model.begin() + static_cast<std::ptrdiff_t>(start + actual_len));
        } else {
            const std::size_t start = static_cast<std::size_t>(xorshift32(rng_state) % model.size());
            const std::size_t end = start + 1U +
                                    static_cast<std::size_t>(xorshift32(rng_state) %
                                                              (model.size() - start));
            SK_CHECK(message.pull_data(start, end));
            SK_CHECK_EQ(message.data_length(), end - start);
            for (std::size_t i = 0; i < end - start; ++i) {
                SK_CHECK_EQ(message.data()[i], model[start + i]);
            }
        }

        SK_CHECK_EQ(message.size(), model.size());
        SK_CHECK(message.equals(skmap::ByteView(model.data(), model.size())));
    }
}
