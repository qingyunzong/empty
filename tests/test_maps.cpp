// SPDX-License-Identifier: MIT
#include "test_framework.hpp"

#include "skmap/sock_map.hpp"
#include "skmap/socket.hpp"
#include "skmap/types.hpp"

#include <memory>
#include <utility>

namespace {

std::shared_ptr<skmap::SkSocket> make_socket(std::uint64_t id,
                                              const skmap::Tuple4& tuple = {}) {
    return std::make_shared<skmap::SkSocket>(id, tuple, skmap::SocketConfig{});
}

skmap::Tuple4 tuple(std::uint32_t local, std::uint32_t remote,
                     std::uint16_t lp, std::uint16_t rp) {
    return skmap::Tuple4{local, remote, lp, rp};
}

} // namespace

SK_TEST(sockmap_fixed_array_slots) {
    skmap::SockMap map(4);
    auto socket = make_socket(101);

    SK_CHECK_EQ(map.max_entries(), static_cast<std::size_t>(4));
    SK_CHECK(map.set(0, socket));
    SK_CHECK(map.set(3, socket));
    SK_CHECK_EQ(map.size(), static_cast<std::size_t>(2));
    SK_CHECK(map.contains(0));
    SK_CHECK(map.contains(3));
    SK_CHECK(!map.contains(1));

    std::shared_ptr<skmap::SkSocket> got = map.get(0);
    SK_CHECK(got != nullptr);
    SK_CHECK_EQ(got->id(), static_cast<std::uint64_t>(101));

    SK_CHECK(map.erase(0));
    SK_CHECK(!map.contains(0));
    SK_CHECK_EQ(map.size(), static_cast<std::size_t>(1));
    SK_CHECK(!map.erase(0));
}

SK_TEST(sockmap_rejects_invalid_arguments) {
    skmap::SockMap map(2);
    auto socket = make_socket(1);
    SK_CHECK(!map.set(2, socket));
    SK_CHECK(!map.set(100, socket));
    SK_CHECK(!map.set(0, nullptr));
    SK_CHECK(map.get(99) == nullptr);
    SK_CHECK(!map.erase(99));
}

SK_TEST(sockmap_socket_bound_to_multiple_slots_unbinds_all) {
    skmap::SockMap map(16);
    auto first = make_socket(201);
    auto second = make_socket(202);

    SK_CHECK(map.set(0, first));
    SK_CHECK(map.set(5, first));
    SK_CHECK(map.set(12, first));
    SK_CHECK(map.set(1, second));
    SK_CHECK_EQ(map.size(), static_cast<std::size_t>(4));

    SK_CHECK_EQ(map.unbind_socket(201), static_cast<std::size_t>(3));
    SK_CHECK_EQ(map.size(), static_cast<std::size_t>(1));
    SK_CHECK(map.get(0) == nullptr);
    SK_CHECK(map.get(5) == nullptr);
    SK_CHECK(map.get(12) == nullptr);
    SK_CHECK(map.get(1) != nullptr);

    // Repeated removal is a no-op: no double removal / dangling state.
    SK_CHECK_EQ(map.unbind_socket(201), static_cast<std::size_t>(0));
    SK_CHECK_EQ(map.unbind_socket(999), static_cast<std::size_t>(0));
    SK_CHECK_EQ(map.size(), static_cast<std::size_t>(1));
}

SK_TEST(sockmap_snapshot_reports_occupancy) {
    skmap::SockMap map(8);
    map.set(2, make_socket(7));
    map.set(6, make_socket(8));

    std::vector<std::pair<std::size_t, std::uint64_t>> snapshot = map.snapshot();
    SK_CHECK_EQ(snapshot.size(), static_cast<std::size_t>(2));
    SK_CHECK_EQ(snapshot[0].first, static_cast<std::size_t>(2));
    SK_CHECK_EQ(snapshot[0].second, static_cast<std::uint64_t>(7));
    SK_CHECK_EQ(snapshot[1].first, static_cast<std::size_t>(6));
    SK_CHECK_EQ(snapshot[1].second, static_cast<std::uint64_t>(8));
}

SK_TEST(sockhash_tuple_insert_and_lookup) {
    skmap::SockHash hash;
    const skmap::Tuple4 key_a = tuple(0x0A000001U, 0x0A000002U, 1000U, 2000U);
    const skmap::Tuple4 key_b = tuple(0x0A000003U, 0x0A000004U, 3000U, 4000U);
    auto socket_a = make_socket(301, key_a);
    auto socket_b = make_socket(302, key_b);

    SK_CHECK_EQ(hash.insert(key_a, socket_a), skmap::Status::Ok);
    SK_CHECK_EQ(hash.insert(key_b, socket_b), skmap::Status::Ok);
    SK_CHECK_EQ(hash.size(), static_cast<std::size_t>(2));

    std::shared_ptr<skmap::SkSocket> found = hash.lookup(key_a);
    SK_CHECK(found != nullptr);
    SK_CHECK_EQ(found->id(), static_cast<std::uint64_t>(301));
    SK_CHECK(hash.contains(key_b));

    const skmap::Tuple4 missing = tuple(1U, 2U, 1U, 2U);
    SK_CHECK(hash.lookup(missing) == nullptr);
    SK_CHECK(!hash.erase(missing));
    SK_CHECK(hash.erase(key_a));
    SK_CHECK_EQ(hash.size(), static_cast<std::size_t>(1));
    SK_CHECK(hash.lookup(key_a) == nullptr);
}

SK_TEST(sockhash_rejects_null_and_replaces_key) {
    skmap::SockHash hash;
    const skmap::Tuple4 key = tuple(1, 2, 3, 4);
    SK_CHECK_EQ(hash.insert(key, nullptr), skmap::Status::InvalidArgument);

    auto first = make_socket(401, key);
    auto second = make_socket(402, key);
    SK_CHECK_EQ(hash.insert(key, first), skmap::Status::Ok);
    SK_CHECK_EQ(hash.insert(key, second), skmap::Status::Ok);
    SK_CHECK_EQ(hash.size(), static_cast<std::size_t>(1));
    SK_CHECK_EQ(hash.lookup(key)->id(), static_cast<std::uint64_t>(402));
}

SK_TEST(sockhash_socket_under_multiple_tuples_unbinds_all) {
    skmap::SockHash hash;
    const skmap::Tuple4 key_1 = tuple(10, 20, 1111, 2222);
    const skmap::Tuple4 key_2 = tuple(10, 30, 1111, 3333);
    const skmap::Tuple4 key_3 = tuple(40, 50, 4444, 5555);
    auto shared = make_socket(501);
    auto other = make_socket(502);

    hash.insert(key_1, shared);
    hash.insert(key_2, shared);
    hash.insert(key_3, other);
    SK_CHECK_EQ(hash.size(), static_cast<std::size_t>(3));

    SK_CHECK_EQ(hash.unbind_socket(501), static_cast<std::size_t>(2));
    SK_CHECK_EQ(hash.size(), static_cast<std::size_t>(1));
    SK_CHECK(hash.lookup(key_1) == nullptr);
    SK_CHECK(hash.lookup(key_2) == nullptr);
    SK_CHECK(hash.lookup(key_3) != nullptr);
    SK_CHECK_EQ(hash.unbind_socket(501), static_cast<std::size_t>(0));
}

SK_TEST(tuple4_hash_distinguishes_fields) {
    skmap::Tuple4Hash hasher;
    const skmap::Tuple4 a = tuple(1, 2, 3, 4);
    const skmap::Tuple4 b = tuple(1, 2, 3, 5);
    const skmap::Tuple4 c = tuple(1, 2, 4, 4);
    SK_CHECK_EQ(hasher(a), hasher(a));
    SK_CHECK(hasher(a) != hasher(b));
    SK_CHECK(hasher(a) != hasher(c));
    SK_CHECK(a != b);
    SK_CHECK(a != c);
    SK_CHECK(a == tuple(1, 2, 3, 4));
}
