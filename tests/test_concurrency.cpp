// SPDX-License-Identifier: MIT
#include "test_framework.hpp"
#include "test_helpers.hpp"

#include "skmap/engine.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

using namespace skmap;
using skmap_test::view;

SK_TEST(concurrency_standalone_map_unbind_and_lookup) {
    SockMap map(16);
    auto socket = std::make_shared<SkSocket>(9001, Tuple4{}, SocketConfig{});
    SK_CHECK(map.set(0, socket));

    std::vector<std::thread> threads;
    for (int worker = 0; worker < 8; ++worker) {
        threads.emplace_back([&map, socket, worker]() {
            for (int iteration = 0; iteration < 500; ++iteration) {
                const std::size_t slot =
                    static_cast<std::size_t>((worker + iteration) % 16);
                if ((iteration & 1) == 0) {
                    map.set(slot, socket);
                } else {
                    map.unbind_socket(9001);
                }
                std::shared_ptr<SkSocket> observed = map.get(slot);
                (void)observed;
                map.erase(slot);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    SK_CHECK_EQ(map.unbind_socket(9001), static_cast<std::size_t>(0));
    SK_CHECK_EQ(map.size(), static_cast<std::size_t>(0));
}

SK_TEST(concurrency_engine_redirect_close_and_unbind_stress) {
    SockmapEngine engine;

    constexpr std::size_t kStable = 12;
    std::vector<std::shared_ptr<SkSocket>> stable;
    std::vector<Tuple4> stable_keys;
    for (std::uint32_t i = 0; i < kStable; ++i) {
        const Tuple4 key{100U + i, 200U + i,
                         static_cast<std::uint16_t>(3000U + i),
                         static_cast<std::uint16_t>(4000U + i)};
        stable.push_back(engine.create_socket(key));
        stable_keys.push_back(key);
    }

    std::shared_ptr<SockMap> map = engine.create_sockmap(64);
    std::shared_ptr<SockHash> hash = engine.create_sockhash();
    for (std::size_t i = 0; i < kStable; ++i) {
        SK_CHECK(map->set(i, stable[i]));
        SK_CHECK(map->set(i + 12U, stable[i]));
        SK_CHECK_EQ(hash->insert(stable_keys[i], stable[i]), Status::Ok);
    }

    constexpr std::size_t kChurn = 16;
    std::vector<std::shared_ptr<SkSocket>> churn;
    std::vector<Tuple4> churn_keys;
    for (std::uint32_t i = 0; i < kChurn; ++i) {
        const Tuple4 key{500U + i, 600U + i,
                         static_cast<std::uint16_t>(7000U + i),
                         static_cast<std::uint16_t>(8000U + i)};
        churn.push_back(engine.create_socket(key));
        churn_keys.push_back(key);
        SK_CHECK(map->set(40U + i, churn[i]));
        SK_CHECK_EQ(hash->insert(churn_keys[i], churn[i]), Status::Ok);
    }

    std::atomic<std::uint64_t> slot_cursor{0};
    engine.set_policy([&](VerdictContext& context) -> Verdict {
        const std::uint64_t slot =
            slot_cursor.fetch_add(1, std::memory_order_relaxed) % 64U;
        return msg_redirect_map(context.msg, *map, static_cast<std::size_t>(slot), 0);
    });

    std::vector<std::thread> pool;

    // Writer threads hammer the SK_MSG path through the shared engine.
    for (int writer = 0; writer < 4; ++writer) {
        pool.emplace_back([&, writer]() {
            for (int iteration = 0; iteration < 120; ++iteration) {
                const std::string payload =
                    "w" + std::to_string(writer) + "-" + std::to_string(iteration) + "-payload";
                const std::size_t index =
                    static_cast<std::size_t>((writer * 7 + iteration) % static_cast<int>(kStable));
                engine.send(stable[index]->id(), view(payload));
            }
        });
    }

    // Consumer threads drain stable queues to keep backpressure moving.
    for (int consumer = 0; consumer < 2; ++consumer) {
        pool.emplace_back([&]() {
            for (int iteration = 0; iteration < 300; ++iteration) {
                for (const std::shared_ptr<SkSocket>& socket : stable) {
                    (void)engine.recv_all(socket->id());
                    (void)engine.drain_tx_all(socket->id());
                }
                std::this_thread::yield();
            }
        });
    }

    // Map/hash churn threads concurrently rebind and unbind churn sockets.
    for (int churner = 0; churner < 2; ++churner) {
        pool.emplace_back([&, churner]() {
            for (int iteration = 0; iteration < 150; ++iteration) {
                const std::size_t index =
                    static_cast<std::size_t>((churner + iteration) % static_cast<int>(kChurn));
                map->set(40U + index, churn[index]);
                hash->insert(churn_keys[index], churn[index]);
                if ((iteration & 1) == 0) {
                    map->unbind_socket(churn[index]->id());
                } else {
                    hash->unbind_socket(churn[index]->id());
                }
                std::this_thread::yield();
            }
        });
    }

    // Lifecycle thread closes every churn socket through the engine, which
    // atomically unbinds them from all registered maps and cancels pending.
    pool.emplace_back([&]() {
        for (std::size_t index = 0; index < kChurn; ++index) {
            engine.close_socket(churn[index]->id());
            std::this_thread::yield();
        }
    });

    for (std::thread& thread : pool) {
        thread.join();
    }

    SK_CHECK(engine.wait_pending_drained(std::chrono::milliseconds(3000)));
    SK_CHECK_EQ(engine.pump(), static_cast<std::size_t>(0));

    // The 24 stable slots (indices 0..23) must still reference the stable
    // sockets with no dangling or swapped handles.
    std::vector<std::pair<std::size_t, std::uint64_t>> snapshot = map->snapshot();
    std::size_t stable_bindings = 0;
    for (const auto& entry : snapshot) {
        const std::size_t slot = entry.first;
        const std::uint64_t socket_id = entry.second;
        if (slot < 24U) {
            const std::size_t expected_index = slot % kStable;
            SK_CHECK_EQ(socket_id, stable[expected_index]->id());
            ++stable_bindings;
        }
    }
    SK_CHECK_EQ(stable_bindings, static_cast<std::size_t>(24));

    for (std::size_t i = 0; i < kStable; ++i) {
        std::shared_ptr<SkSocket> found = hash->lookup(stable_keys[i]);
        SK_CHECK(found != nullptr);
        SK_CHECK_EQ(found->id(), stable[i]->id());
    }

    // Remove churn bindings that racing churner threads may have re-inserted
    // after the engine-driven close; all worker threads are joined here.
    for (const std::shared_ptr<SkSocket>& socket : churn) {
        map->unbind_socket(socket->id());
        hash->unbind_socket(socket->id());
    }

    // Closing the stable sockets after all traffic is joined must succeed and
    // leave every registered map empty of their ids.
    for (const std::shared_ptr<SkSocket>& socket : stable) {
        SK_CHECK(engine.close_socket(socket->id()));
    }
    SK_CHECK_EQ(map->size(), static_cast<std::size_t>(0));
    SK_CHECK_EQ(hash->size(), static_cast<std::size_t>(0));
}
