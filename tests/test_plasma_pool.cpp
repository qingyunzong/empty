#include "plasma_pool/plasma_pool.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace pp = plasma_pool;

using namespace std::chrono_literals;

namespace {

std::atomic<long> g_checks{0};
std::atomic<long> g_failures{0};

template <typename Actual, typename Expected>
void ExpectEqImpl(const Actual& actual, const Expected& expected,
                  const char* actual_expression,
                  const char* expected_expression, const char* file,
                  int line) {
  ++g_checks;
  if (static_cast<bool>(actual == expected)) {
    return;
  }
  ++g_failures;
  std::cerr << "[FAIL] " << file << ':' << line << " EXPECT_EQ("
            << actual_expression << ", " << expected_expression << ")\n";
}

void ExpectTrueImpl(bool condition, const char* expression, const char* file,
                    int line) {
  ++g_checks;
  if (condition) {
    return;
  }
  ++g_failures;
  std::cerr << "[FAIL] " << file << ':' << line << " EXPECT_TRUE("
            << expression << ")\n";
}

#define EXPECT_EQ(actual, expected)                                          \
  ::ExpectEqImpl((actual), (expected), #actual, #expected, __FILE__,         \
                 __LINE__)

#define EXPECT_TRUE(condition)                                                \
  ::ExpectTrueImpl(static_cast<bool>(condition), #condition, __FILE__,       \
                   __LINE__)

#define EXPECT_FALSE(condition) EXPECT_TRUE(!(condition))

#define EXPECT_NE(actual, expected)                                           \
  ::ExpectTrueImpl(!((actual) == (expected)), #actual " != " #expected,       \
                   __FILE__, __LINE__)

#define EXPECT_OK(expression)                                                 \
  do {                                                                        \
    const pp::Status expect_ok_status = (expression);                         \
    EXPECT_EQ(expect_ok_status, pp::Status::Ok);                             \
  } while (0)

std::string ToHex(const pp::Digest& digest) {
  static const char digits[] = "0123456789abcdef";
  std::string result;
  result.resize(digest.size() * 2U);
  for (std::size_t index = 0; index < digest.size(); ++index) {
    result[index * 2U] = digits[(digest[index] >> 4) & 0x0FU];
    result[index * 2U + 1U] = digits[digest[index] & 0x0FU];
  }
  return result;
}

std::uint8_t PatternByte(std::uint8_t seed, std::size_t index) {
  return static_cast<std::uint8_t>(static_cast<unsigned int>(seed) + index);
}

void FillPattern(pp::MutableObjectView& view, std::uint8_t seed) {
  for (std::size_t index = 0; index < view.data_size(); ++index) {
    view.data()[index] = PatternByte(seed, index);
  }
  for (std::size_t index = 0; index < view.metadata_size(); ++index) {
    view.metadata()[index] = PatternByte(seed, index + 0x80U);
  }
}

bool CheckPattern(const pp::ObjectView& view, std::uint8_t seed) {
  for (std::size_t index = 0; index < view.data_size(); ++index) {
    if (view.data()[index] != PatternByte(seed, index)) {
      return false;
    }
  }
  for (std::size_t index = 0; index < view.metadata_size(); ++index) {
    if (view.metadata()[index] != PatternByte(seed, index + 0x80U)) {
      return false;
    }
  }
  return true;
}

bool ContainsId(const std::vector<pp::ObjectId>& ids,
                 const pp::ObjectId& id) {
  for (const auto& candidate : ids) {
    if (candidate == id) {
      return true;
    }
  }
  return false;
}

template <typename Predicate>
bool WaitUntil(Predicate predicate,
               std::chrono::milliseconds timeout = 3000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(5ms);
  }
  return predicate();
}

pp::Status CreateSealed(pp::PlasmaObjectPool& pool,
                        const pp::ObjectId& id, std::size_t data_size,
                        std::uint8_t seed) {
  pp::MutableObjectView writer;
  pp::Status status = pool.Create(id, data_size, 0, &writer);
  if (status != pp::Status::Ok) {
    return status;
  }
  FillPattern(writer, seed);
  return pool.Seal(id);
}

void TestDigestAndStateMachine() {
  pp::PlasmaObjectPool pool(1024ULL * 1024ULL);

  pp::MutableObjectView abc;
  EXPECT_OK(pool.Create("sha256-abc", 3, 0, &abc));
  std::memcpy(abc.data(), "abc", 3);
  pp::Digest digest{};
  EXPECT_OK(pool.Seal("sha256-abc", &digest));
  EXPECT_EQ(ToHex(digest),
            std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

  EXPECT_EQ(pool.Create("", 16, 0), pp::Status::InvalidArgument);
  EXPECT_EQ(pool.Create("zero-size", 0, 0), pp::Status::InvalidArgument);

  constexpr std::size_t kDataSize = 128;
  constexpr std::size_t kMetaSize = 32;
  const std::size_t used_before_lifecycle = pool.UsedBytes();
  pp::MutableObjectView writer;
  EXPECT_OK(pool.Create("lifecycle", kDataSize, kMetaSize, &writer));
  FillPattern(writer, 0x10U);

  pp::ObjectInfo info;
  EXPECT_OK(pool.GetInfo("lifecycle", info));
  EXPECT_EQ(info.state, pp::ObjectState::Created);
  EXPECT_EQ(info.data_size, kDataSize);
  EXPECT_EQ(info.metadata_size, kMetaSize);
  EXPECT_EQ(info.payload_bytes, kDataSize + kMetaSize);
  EXPECT_EQ(info.ref_count, 0U);
  EXPECT_FALSE(info.pinned);
  EXPECT_EQ(pool.UsedBytes(), used_before_lifecycle + kDataSize + kMetaSize);

  pp::ObjectView invisible;
  EXPECT_EQ(pool.TryGet("reader", "lifecycle", invisible),
            pp::Status::InvalidState);
  EXPECT_EQ(pool.ObjectRefCount("lifecycle"), 0U);

  std::atomic<int> reader_status{-1};
  std::atomic<bool> pattern_ok{false};
  std::thread blocking_reader([&]() {
    pp::ObjectView view;
    const pp::Status status =
        pool.Get("blocking-reader", "lifecycle", view, 5000ms);
    reader_status.store(static_cast<int>(status),
                        std::memory_order_release);
    if (status == pp::Status::Ok) {
      pattern_ok.store(CheckPattern(view, 0x10U),
                       std::memory_order_release);
      EXPECT_OK(pool.Release("blocking-reader", "lifecycle"));
    }
  });
  std::this_thread::sleep_for(120ms);
  EXPECT_EQ(pool.ObjectRefCount("lifecycle"), 0U);

  EXPECT_OK(pool.Seal("lifecycle"));
  blocking_reader.join();
  EXPECT_EQ(reader_status.load(std::memory_order_acquire),
            static_cast<int>(pp::Status::Ok));
  EXPECT_TRUE(pattern_ok.load(std::memory_order_acquire));
  EXPECT_EQ(pool.ObjectRefCount("lifecycle"), 0U);

  const std::vector<pp::ObjectId> expected_lru{
      "sha256-abc", "lifecycle"};
  EXPECT_EQ(pool.LRUOrder(), expected_lru);
  EXPECT_EQ(pool.Seal("lifecycle"), pp::Status::AlreadySealed);
  EXPECT_EQ(pool.Seal("missing"), pp::Status::NotFound);

  const std::size_t used_before_abort = pool.UsedBytes();
  pp::MutableObjectView abort_writer;
  EXPECT_OK(pool.Create("abort-me", 64, 16, &abort_writer));
  FillPattern(abort_writer, 0x20U);

  std::atomic<int> abort_reader_status{-1};
  std::thread abort_reader([&]() {
    pp::ObjectView view;
    const pp::Status status =
        pool.Get("abort-reader", "abort-me", view, 2000ms);
    abort_reader_status.store(static_cast<int>(status),
                              std::memory_order_release);
  });
  std::this_thread::sleep_for(100ms);
  EXPECT_OK(pool.Abort("abort-me"));
  abort_reader.join();
  EXPECT_EQ(abort_reader_status.load(std::memory_order_acquire),
            static_cast<int>(pp::Status::Aborted));
  EXPECT_EQ(pool.UsedBytes(), used_before_abort);

  EXPECT_OK(pool.Create("abort-me", 64, 16, &abort_writer));
  EXPECT_OK(pool.GetInfo("abort-me", info));
  EXPECT_EQ(info.state, pp::ObjectState::Created);
  EXPECT_OK(pool.Abort("abort-me"));
  EXPECT_EQ(pool.UsedBytes(), used_before_abort);
  EXPECT_EQ(pool.Abort("lifecycle"), pp::Status::InvalidState);
  EXPECT_EQ(pool.Abort("missing"), pp::Status::NotFound);
}

void TestReferenceAccounting() {
  pp::PlasmaObjectPool pool(1024ULL * 1024ULL);
  EXPECT_OK(CreateSealed(pool, "accounted", 4096, 0x30U));

  pp::ObjectView alice_view;
  pp::ObjectView bob_view;
  EXPECT_OK(pool.Get("alice", "accounted", alice_view));
  EXPECT_EQ(pool.ClientRefCount("alice", "accounted"), 1U);
  EXPECT_EQ(pool.ObjectRefCount("accounted"), 1U);

  EXPECT_OK(pool.Get("alice", "accounted", alice_view));
  EXPECT_EQ(pool.ClientRefCount("alice", "accounted"), 2U);
  EXPECT_EQ(pool.ObjectRefCount("accounted"), 2U);

  EXPECT_OK(pool.Get("bob", "accounted", bob_view));
  EXPECT_EQ(pool.ClientRefCount("bob", "accounted"), 1U);
  EXPECT_EQ(pool.ObjectRefCount("accounted"), 3U);

  EXPECT_OK(pool.Release("alice", "accounted"));
  EXPECT_EQ(pool.ClientRefCount("alice", "accounted"), 1U);
  EXPECT_EQ(pool.ObjectRefCount("accounted"), 2U);

  EXPECT_OK(pool.Release("bob", "accounted"));
  EXPECT_EQ(pool.ClientRefCount("bob", "accounted"), 0U);
  EXPECT_EQ(pool.ObjectRefCount("accounted"), 1U);

  EXPECT_EQ(pool.Release("bob", "accounted"), pp::Status::RefNotFound);
  EXPECT_EQ(pool.ObjectRefCount("accounted"), 1U);
  EXPECT_EQ(pool.ClientRefCount("alice", "accounted"), 1U);

  EXPECT_EQ(pool.Release("unknown-client", "accounted"),
            pp::Status::ClientNotFound);

  EXPECT_OK(pool.Release("alice", "accounted"));
  EXPECT_EQ(pool.ClientRefCount("alice", "accounted"), 0U);
  EXPECT_EQ(pool.ObjectRefCount("accounted"), 0U);
  EXPECT_EQ(pool.Release("alice", "accounted"), pp::Status::RefNotFound);
  EXPECT_EQ(pool.ObjectRefCount("accounted"), 0U);

  const std::vector<pp::ObjectId> expected_lru{"accounted"};
  EXPECT_EQ(pool.LRUOrder(), expected_lru);
}

void TestObjectLeaseRAII() {
  pp::PlasmaObjectPool pool(1024ULL * 1024ULL);
  EXPECT_OK(CreateSealed(pool, "lease-object", 256, 0x40U));

  {
    pp::ObjectView view;
    EXPECT_OK(pool.TryGet("lease-client", "lease-object", view));
    pp::ObjectLease lease(pool, "lease-client", "lease-object", view);
    EXPECT_TRUE(lease.active());
    EXPECT_EQ(pool.ObjectRefCount("lease-object"), 1U);
    EXPECT_TRUE(CheckPattern(lease.view(), 0x40U));
    EXPECT_OK(lease.release());
    EXPECT_FALSE(lease.active());
  }
  EXPECT_EQ(pool.ObjectRefCount("lease-object"), 0U);

  {
    pp::ObjectView view;
    EXPECT_OK(pool.TryGet("lease-client-2", "lease-object", view));
    pp::ObjectLease lease(pool, "lease-client-2", "lease-object", view);
  }
  EXPECT_EQ(pool.ObjectRefCount("lease-object"), 0U);
  const std::vector<pp::ObjectId> expected_lru{"lease-object"};
  EXPECT_EQ(pool.LRUOrder(), expected_lru);
}

void TestConcurrentReferences() {
  constexpr int kThreadCount = 8;
  constexpr int kIterations = 900;
  constexpr std::size_t kObjectCount = 16;
  constexpr std::size_t kObjectSize = 4096;

  pp::PlasmaObjectPool pool(64ULL * 1024ULL * 1024ULL);
  std::vector<pp::ObjectId> ids;
  ids.reserve(kObjectCount);
  for (std::size_t index = 0; index < kObjectCount; ++index) {
    ids.push_back("concurrent-" + std::to_string(index));
    EXPECT_OK(CreateSealed(pool, ids.back(), kObjectSize,
                           static_cast<std::uint8_t>(index + 1U)));
  }

  std::atomic<bool> start{false};
  std::atomic<int> errors{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);

  for (int thread_index = 0; thread_index < kThreadCount; ++thread_index) {
    threads.emplace_back([&, thread_index]() {
      const pp::ClientId client =
          "concurrent-client-" + std::to_string(thread_index);
      std::mt19937 rng(static_cast<unsigned int>(0x5EEDU + thread_index));
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      for (int iteration = 0; iteration < kIterations; ++iteration) {
        const std::size_t object_index =
            static_cast<std::size_t>(rng()) % kObjectCount;
        pp::ObjectView view;
        const pp::Status status =
            pool.Get(client, ids[object_index], view, 2000ms);
        if (status != pp::Status::Ok) {
          errors.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        if (!CheckPattern(view,
                          static_cast<std::uint8_t>(object_index + 1U))) {
          errors.fetch_add(1, std::memory_order_relaxed);
        }
        if ((iteration & 3) == 0) {
          std::this_thread::yield();
        }
        if (pool.Release(client, ids[object_index]) != pp::Status::Ok) {
          errors.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  start.store(true, std::memory_order_release);
  for (std::thread& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(errors.load(), 0);
  for (const pp::ObjectId& id : ids) {
    EXPECT_EQ(pool.ObjectRefCount(id), 0U);
  }
  for (int thread_index = 0; thread_index < kThreadCount; ++thread_index) {
    const pp::ClientId client =
        "concurrent-client-" + std::to_string(thread_index);
    EXPECT_EQ(pool.ClientTotalRefs(client), 0U);
    EXPECT_OK(pool.DisconnectClient(client));
    EXPECT_FALSE(pool.IsClientConnected(client));
  }
}

void TestDisconnectCleanup() {
  constexpr std::size_t kBlock = 4096;
  pp::PlasmaObjectPool pool(2ULL * kBlock);
  const std::vector<pp::ObjectId> ids{"disc-a", "disc-b"};
  EXPECT_OK(CreateSealed(pool, ids[0], kBlock, 0x61U));
  EXPECT_OK(CreateSealed(pool, ids[1], kBlock, 0x62U));

  pp::ObjectView view_a;
  pp::ObjectView view_b;
  EXPECT_OK(pool.Get("crashed-client", ids[0], view_a));
  EXPECT_OK(pool.Get("crashed-client", ids[0], view_a));
  EXPECT_OK(pool.Get("crashed-client", ids[1], view_b));
  EXPECT_EQ(pool.ClientRefCount("crashed-client", ids[0]), 2U);
  EXPECT_EQ(pool.ClientRefCount("crashed-client", ids[1]), 1U);
  EXPECT_EQ(pool.ObjectRefCount(ids[0]), 2U);
  EXPECT_EQ(pool.ObjectRefCount(ids[1]), 1U);

  std::size_t released_references = 0;
  std::size_t released_objects = 0;
  EXPECT_OK(pool.DisconnectClient("crashed-client", &released_references,
                                  &released_objects));
  EXPECT_EQ(released_references, 3U);
  EXPECT_EQ(released_objects, 2U);
  EXPECT_EQ(pool.ObjectRefCount(ids[0]), 0U);
  EXPECT_EQ(pool.ObjectRefCount(ids[1]), 0U);
  EXPECT_FALSE(pool.IsClientConnected("crashed-client"));
  EXPECT_EQ(pool.DisconnectClient("crashed-client"),
            pp::Status::ClientNotFound);

  const std::vector<pp::ObjectId> lru = pool.LRUOrder();
  EXPECT_EQ(lru.size(), 2U);
  EXPECT_TRUE(ContainsId(lru, ids[0]));
  EXPECT_TRUE(ContainsId(lru, ids[1]));

  pp::MutableObjectView create_view;
  const std::size_t evictions_before = pool.EvictionCount();
  EXPECT_OK(pool.Create("disc-c", kBlock, 0, &create_view));
  EXPECT_OK(pool.Create("disc-d", kBlock, 0, &create_view));
  EXPECT_EQ(pool.EvictionCount(), evictions_before + 2U);

  pp::ObjectInfo info;
  EXPECT_OK(pool.GetInfo(ids[0], info));
  EXPECT_EQ(info.state, pp::ObjectState::Evicted);
  EXPECT_OK(pool.GetInfo(ids[1], info));
  EXPECT_EQ(info.state, pp::ObjectState::Evicted);
  EXPECT_OK(pool.Abort("disc-c"));
  EXPECT_OK(pool.Abort("disc-d"));
}

void TestDisconnectKeepsOtherClientPins() {
  constexpr std::size_t kBlock = 4096;
  pp::PlasmaObjectPool pool(kBlock);
  EXPECT_OK(CreateSealed(pool, "shared-pinned", kBlock, 0x70U));

  pp::ObjectView alice_view;
  pp::ObjectView bob_view;
  EXPECT_OK(pool.Get("alice", "shared-pinned", alice_view));
  EXPECT_OK(pool.Get("bob", "shared-pinned", bob_view));

  EXPECT_OK(pool.DisconnectClient("alice"));
  EXPECT_EQ(pool.ObjectRefCount("shared-pinned"), 1U);

  pp::MutableObjectView overflow_view;
  EXPECT_EQ(pool.Create("after-disconnect", kBlock, 0, &overflow_view),
            pp::Status::OutOfMemory);

  EXPECT_OK(pool.Release("bob", "shared-pinned"));
  EXPECT_EQ(pool.ObjectRefCount("shared-pinned"), 0U);
  EXPECT_OK(pool.Create("after-disconnect", kBlock, 0, &overflow_view));

  pp::ObjectInfo info;
  EXPECT_OK(pool.GetInfo("shared-pinned", info));
  EXPECT_EQ(info.state, pp::ObjectState::Evicted);
  EXPECT_OK(pool.Abort("after-disconnect"));
}

void TestLRUEvictionAndPinnedProtection() {
  constexpr std::size_t kBlock = 4096;
  pp::PlasmaObjectPool pool(3ULL * kBlock);
  EXPECT_OK(CreateSealed(pool, "lru-a", kBlock, 0xA1U));
  EXPECT_OK(CreateSealed(pool, "lru-b", kBlock, 0xB2U));
  EXPECT_OK(CreateSealed(pool, "lru-c", kBlock, 0xC3U));

  pp::ObjectView pinned_view;
  EXPECT_OK(pool.Get("pinner", "lru-b", pinned_view));
  const std::vector<pp::ObjectId> expected_after_pin{"lru-a", "lru-c"};
  EXPECT_EQ(pool.LRUOrder(), expected_after_pin);

  pp::MutableObjectView d_view;
  EXPECT_OK(pool.Create("lru-d", kBlock, 0, &d_view));
  pp::ObjectInfo info;
  EXPECT_OK(pool.GetInfo("lru-a", info));
  EXPECT_EQ(info.state, pp::ObjectState::Evicted);
  const std::vector<pp::ObjectId> expected_after_d{"lru-c"};
  EXPECT_EQ(pool.LRUOrder(), expected_after_d);

  pp::MutableObjectView e_view;
  EXPECT_OK(pool.Create("lru-e", kBlock, 0, &e_view));
  EXPECT_OK(pool.GetInfo("lru-c", info));
  EXPECT_EQ(info.state, pp::ObjectState::Evicted);
  EXPECT_EQ(pool.LRUOrder().size(), 0U);

  pp::MutableObjectView f_view;
  EXPECT_EQ(pool.Create("lru-f", kBlock, 0, &f_view),
            pp::Status::OutOfMemory);
  EXPECT_OK(pool.GetInfo("lru-b", info));
  EXPECT_EQ(info.state, pp::ObjectState::Sealed);
  EXPECT_EQ(info.ref_count, 1U);
  EXPECT_TRUE(info.pinned);
  EXPECT_TRUE(CheckPattern(pinned_view, 0xB2U));

  EXPECT_OK(pool.Release("pinner", "lru-b"));
  EXPECT_EQ(pool.ObjectRefCount("lru-b"), 0U);
  EXPECT_OK(pool.Create("lru-f", kBlock, 0, &f_view));
  EXPECT_OK(pool.GetInfo("lru-b", info));
  EXPECT_EQ(info.state, pp::ObjectState::Evicted);
  EXPECT_EQ(pool.EvictionCount(), 3U);
  EXPECT_OK(pool.Abort("lru-d"));
  EXPECT_OK(pool.Abort("lru-e"));
  EXPECT_OK(pool.Abort("lru-f"));
}

void TestMinimumNecessaryLRUEviction() {
  pp::PlasmaObjectPool pool(7000);
  EXPECT_OK(CreateSealed(pool, "size-small", 1000, 0x01U));
  EXPECT_OK(CreateSealed(pool, "size-medium", 2000, 0x02U));
  EXPECT_OK(CreateSealed(pool, "size-large", 3000, 0x03U));

  pp::MutableObjectView extra;
  EXPECT_OK(pool.Create("size-extra", 1500, 0, &extra));

  pp::ObjectInfo info;
  EXPECT_OK(pool.GetInfo("size-small", info));
  EXPECT_EQ(info.state, pp::ObjectState::Evicted);
  EXPECT_OK(pool.GetInfo("size-medium", info));
  EXPECT_EQ(info.state, pp::ObjectState::Sealed);
  EXPECT_OK(pool.GetInfo("size-large", info));
  EXPECT_EQ(info.state, pp::ObjectState::Sealed);
  const std::vector<pp::ObjectId> expected_lru{"size-medium",
                                                 "size-large"};
  EXPECT_EQ(pool.LRUOrder(), expected_lru);
  EXPECT_OK(pool.Abort("size-extra"));
}

void TestWaitTimeoutAndInvalidRequests() {
  pp::PlasmaObjectPool pool(1024ULL * 1024ULL);
  EXPECT_OK(pool.Create("wait-timeout-target", 32, 0, nullptr));

  pp::WaitResult result;
  const auto start = std::chrono::steady_clock::now();
  const pp::Status status =
      pool.Wait({"wait-timeout-target"}, 1, 120ms, result);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);
  EXPECT_EQ(status, pp::Status::Timeout);
  EXPECT_EQ(result.status, pp::Status::Timeout);
  EXPECT_TRUE(elapsed >= 100ms);
  EXPECT_OK(pool.Abort("wait-timeout-target"));

  pp::WaitResult invalid_result;
  EXPECT_EQ(pool.Wait({}, 1, 10ms, invalid_result),
            pp::Status::InvalidArgument);
  EXPECT_EQ(pool.Wait({"missing"}, 0, 10ms, invalid_result),
            pp::Status::InvalidArgument);
  EXPECT_EQ(pool.Wait({"one", "two"}, 3, 10ms, invalid_result),
            pp::Status::InvalidArgument);

  EXPECT_OK(pool.Create("impossible-threshold", 16, 0, nullptr));
  EXPECT_OK(pool.Abort("impossible-threshold"));
  pp::WaitResult impossible_result;
  EXPECT_EQ(pool.Wait({"impossible-threshold", "never-created"}, 2, 100ms,
                       impossible_result),
            pp::Status::Aborted);
  EXPECT_EQ(impossible_result.failed_ids.size(), 1U);
}

void TestMultipleConsumersWaitThreshold() {
  constexpr int kConsumerCount = 3;
  pp::PlasmaObjectPool pool(1024ULL * 1024ULL);
  const std::vector<pp::ObjectId> ids{"wait-a", "wait-b", "wait-c"};
  for (const pp::ObjectId& id : ids) {
    EXPECT_OK(pool.Create(id, 64, 0, nullptr));
  }

  std::vector<pp::Status> statuses(kConsumerCount, pp::Status::Canceled);
  std::vector<pp::WaitResult> results(kConsumerCount);
  std::vector<std::thread> consumers;
  consumers.reserve(kConsumerCount);
  for (int index = 0; index < kConsumerCount; ++index) {
    consumers.emplace_back([&, index]() {
      pp::WaitResult result;
      statuses[index] = pool.Wait(ids, 2, 5000ms, result);
      results[index] = std::move(result);
    });
  }

  std::this_thread::sleep_for(150ms);
  EXPECT_OK(pool.Seal("wait-a"));
  std::this_thread::sleep_for(80ms);
  EXPECT_OK(pool.Seal("wait-b"));

  for (std::thread& consumer : consumers) {
    consumer.join();
  }

  for (int index = 0; index < kConsumerCount; ++index) {
    EXPECT_EQ(statuses[index], pp::Status::Ok);
    EXPECT_EQ(results[index].ready_ids.size(), 2U);
    EXPECT_TRUE(ContainsId(results[index].ready_ids, "wait-a"));
    EXPECT_TRUE(ContainsId(results[index].ready_ids, "wait-b"));
  }
  EXPECT_OK(pool.Abort("wait-c"));
}

void TestSubscribeReadyCallbacks() {
  pp::PlasmaObjectPool pool(1024ULL * 1024ULL);

  std::atomic<int> single_calls{0};
  std::promise<pp::WaitResult> single_promise;
  std::future<pp::WaitResult> single_future = single_promise.get_future();
  const pp::SubscriptionId single_subscription =
      pool.SubscribeObject("callback-object",
                           [&](const pp::WaitResult& result) {
                             ++single_calls;
                             single_promise.set_value(result);
                           });
  EXPECT_NE(single_subscription, pp::kInvalidSubscription);

  pp::MutableObjectView writer;
  EXPECT_OK(pool.Create("callback-object", 16, 0, &writer));
  EXPECT_OK(pool.Seal("callback-object"));
  EXPECT_EQ(single_calls.load(), 1);
  EXPECT_EQ(single_future.wait_for(2000ms), std::future_status::ready);
  const pp::WaitResult single_result = single_future.get();
  EXPECT_EQ(single_result.status, pp::Status::Ok);
  EXPECT_EQ(single_result.ready_ids.size(), 1U);
  EXPECT_EQ(single_result.ready_ids[0], pp::ObjectId("callback-object"));
  EXPECT_FALSE(pool.Unsubscribe(single_subscription));

  std::atomic<int> multi_calls{0};
  std::vector<pp::SubscriptionId> subscriptions;
  for (int index = 0; index < 4; ++index) {
    subscriptions.push_back(pool.SubscribeObject(
        "multi-callback-object",
        [&](const pp::WaitResult&) { ++multi_calls; }));
  }
  EXPECT_OK(pool.Create("multi-callback-object", 16, 0, nullptr));
  EXPECT_OK(pool.Seal("multi-callback-object"));
  EXPECT_EQ(multi_calls.load(), 4);
  for (pp::SubscriptionId subscription : subscriptions) {
    EXPECT_FALSE(pool.Unsubscribe(subscription));
  }

  std::atomic<int> canceled_calls{0};
  const pp::SubscriptionId canceled_subscription =
      pool.SubscribeObject("canceled-callback",
                           [&](const pp::WaitResult&) { ++canceled_calls; });
  EXPECT_TRUE(pool.Unsubscribe(canceled_subscription));
  EXPECT_OK(pool.Create("canceled-callback", 16, 0, nullptr));
  EXPECT_OK(pool.Seal("canceled-callback"));
  std::this_thread::sleep_for(80ms);
  EXPECT_EQ(canceled_calls.load(), 0);

  std::promise<pp::WaitResult> threshold_promise;
  std::future<pp::WaitResult> threshold_future =
      threshold_promise.get_future();
  const pp::SubscriptionId threshold_subscription = pool.Subscribe(
      {"threshold-a", "threshold-b"}, 2,
      [&](const pp::WaitResult& result) { threshold_promise.set_value(result); });
  EXPECT_NE(threshold_subscription, pp::kInvalidSubscription);
  EXPECT_OK(pool.Create("threshold-a", 16, 0, nullptr));
  EXPECT_OK(pool.Create("threshold-b", 16, 0, nullptr));
  EXPECT_OK(pool.Seal("threshold-a"));
  EXPECT_EQ(threshold_future.wait_for(30ms), std::future_status::timeout);
  EXPECT_OK(pool.Seal("threshold-b"));
  EXPECT_EQ(threshold_future.wait_for(2000ms), std::future_status::ready);
  const pp::WaitResult threshold_result = threshold_future.get();
  EXPECT_EQ(threshold_result.status, pp::Status::Ok);
  EXPECT_EQ(threshold_result.ready_ids.size(), 2U);

  std::promise<pp::Status> abort_promise;
  std::future<pp::Status> abort_future = abort_promise.get_future();
  pool.SubscribeObject("subscribe-abort", [&](const pp::WaitResult& result) {
    abort_promise.set_value(result.status);
  });
  EXPECT_OK(pool.Create("subscribe-abort", 16, 0, nullptr));
  EXPECT_OK(pool.Abort("subscribe-abort"));
  EXPECT_EQ(abort_future.wait_for(2000ms), std::future_status::ready);
  EXPECT_EQ(abort_future.get(), pp::Status::Aborted);
}

void TestSpillHookAsyncMarking() {
  constexpr std::size_t kDataSize = 1024;
  constexpr std::size_t kMetaSize = 64;
  pp::PlasmaObjectPool pool(4096);

  pp::MutableObjectView writer;
  EXPECT_OK(pool.Create("cold-spill", kDataSize, kMetaSize, &writer));
  FillPattern(writer, 0x55U);
  EXPECT_OK(pool.Seal("cold-spill"));

  std::atomic<int> hook_calls{0};
  std::atomic<int> complete_status{-1};
  std::vector<std::uint8_t> copied_data;
  std::vector<std::uint8_t> copied_metadata;
  std::thread spill_worker;

  EXPECT_OK(pool.SetSpillHook(
      [&](const pp::SpillDescriptor& descriptor) -> bool {
        ++hook_calls;
        if (descriptor.id != "cold-spill" ||
            descriptor.data_size != kDataSize ||
            descriptor.metadata_size != kMetaSize) {
          return false;
        }
        copied_data.assign(descriptor.data,
                           descriptor.data + descriptor.data_size);
        copied_metadata.assign(descriptor.metadata,
                              descriptor.metadata + descriptor.metadata_size);
        spill_worker = std::thread([&]() {
          std::this_thread::sleep_for(30ms);
          complete_status.store(static_cast<int>(pool.CompleteSpill("cold-spill")),
                                std::memory_order_release);
        });
        return true;
      }));

  EXPECT_OK(pool.RequestSpill("cold-spill"));
  EXPECT_EQ(hook_calls.load(), 1);

  pp::ObjectInfo info;
  EXPECT_OK(pool.GetInfo("cold-spill", info));
  EXPECT_EQ(info.state, pp::ObjectState::Spilling);

  const bool spilled = WaitUntil([&]() {
    pp::ObjectInfo current;
    return pool.GetInfo("cold-spill", current) == pp::Status::Ok &&
           current.state == pp::ObjectState::Spilled;
  });
  EXPECT_TRUE(spilled);
  if (spill_worker.joinable()) {
    spill_worker.join();
  }
  EXPECT_EQ(complete_status.load(std::memory_order_acquire),
            static_cast<int>(pp::Status::Ok));
  EXPECT_EQ(pool.SpilledCount(), 1U);
  EXPECT_EQ(pool.UsedBytes(), 0U);
  EXPECT_OK(pool.GetInfo("cold-spill", info));
  EXPECT_EQ(info.state, pp::ObjectState::Spilled);

  pp::ObjectView spilled_view;
  EXPECT_EQ(pool.TryGet("disk-reader", "cold-spill", spilled_view),
            pp::Status::Spilled);

  for (std::size_t index = 0; index < copied_data.size(); ++index) {
    EXPECT_EQ(copied_data[index], PatternByte(0x55U, index));
  }
  for (std::size_t index = 0; index < copied_metadata.size(); ++index) {
    EXPECT_EQ(copied_metadata[index], PatternByte(0x55U, index + 0x80U));
  }
}

void TestSpillHookMissingAndRejection() {
  pp::PlasmaObjectPool missing_hook_pool(1024ULL * 1024ULL);
  EXPECT_OK(CreateSealed(missing_hook_pool, "no-hook", 64, 0x80U));
  EXPECT_EQ(missing_hook_pool.RequestSpill("no-hook"),
            pp::Status::SpillHookMissing);

  pp::PlasmaObjectPool rejected_pool(1024ULL * 1024ULL);
  EXPECT_OK(CreateSealed(rejected_pool, "rejected-spill", 128, 0x81U));
  EXPECT_OK(rejected_pool.SetSpillHook(
      [](const pp::SpillDescriptor&) { return false; }));
  EXPECT_EQ(rejected_pool.RequestSpill("rejected-spill"),
            pp::Status::SpillRejected);

  pp::ObjectInfo info;
  EXPECT_OK(rejected_pool.GetInfo("rejected-spill", info));
  EXPECT_EQ(info.state, pp::ObjectState::Sealed);
  const std::vector<pp::ObjectId> expected_lru{"rejected-spill"};
  EXPECT_EQ(rejected_pool.LRUOrder(), expected_lru);
}

}  // namespace

int main() {
  TestDigestAndStateMachine();
  TestReferenceAccounting();
  TestObjectLeaseRAII();
  TestConcurrentReferences();
  TestDisconnectCleanup();
  TestDisconnectKeepsOtherClientPins();
  TestLRUEvictionAndPinnedProtection();
  TestMinimumNecessaryLRUEviction();
  TestWaitTimeoutAndInvalidRequests();
  TestMultipleConsumersWaitThreshold();
  TestSubscribeReadyCallbacks();
  TestSpillHookAsyncMarking();
  TestSpillHookMissingAndRejection();

  std::cout << "plasma_pool tests: " << g_checks.load() << " checks, "
            << g_failures.load() << " failures\n";
  return g_failures.load() == 0 ? 0 : 1;
}
