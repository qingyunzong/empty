#include "hot_handle/hot_handle.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <thread>
#include <vector>

using namespace hot_handle;

namespace {

struct ResourceCounters {
  std::atomic<std::uint64_t> live{0};
  std::atomic<std::uint64_t> released{0};
  std::atomic<std::uint64_t> constructed{0};
};

struct TrackedResource {
  std::uint64_t id = 0;
  std::vector<std::uint64_t> keys;
  ResourceCounters* counters = nullptr;
  bool physical_released = false;

  TrackedResource(std::uint64_t resource_id, std::size_t count,
                  ResourceCounters& counter_set)
      : id(resource_id), keys(count), counters(&counter_set) {
    for (std::size_t i = 0; i < count; ++i) {
      keys[i] = id * 1000ULL + static_cast<std::uint64_t>(i);
    }
    counters->live.fetch_add(1, std::memory_order_relaxed);
    counters->constructed.fetch_add(1, std::memory_order_relaxed);
  }

  TrackedResource(const TrackedResource&) = delete;
  TrackedResource& operator=(const TrackedResource&) = delete;

  TrackedResource(TrackedResource&& other) noexcept
      : id(other.id),
        keys(std::move(other.keys)),
        counters(other.counters),
        physical_released(other.physical_released) {
    other.counters = nullptr;
  }

  TrackedResource& operator=(TrackedResource&&) = delete;

  ~TrackedResource() {
    if (counters != nullptr) {
      counters->live.fetch_sub(1, std::memory_order_relaxed);
    }
  }
};

struct TrackedReleaser {
  void release(TrackedResource& resource) noexcept {
    resource.physical_released = true;
    resource.counters->released.fetch_add(1, std::memory_order_relaxed);
    resource.keys.clear();
  }
};

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                    #condition);                                               \
      return 1;                                                                \
    }                                                                          \
  } while (false)

#define CHECK_EQ(actual, expected)                                             \
  do {                                                                         \
    auto check_actual_ = (actual);                                             \
    auto check_expected_ = (expected);                                         \
    if (check_actual_ != check_expected_) {                                    \
      std::fprintf(stderr, "CHECK_EQ failed at %s:%d: %s != %s (%llu != %llu)\n", \
                    __FILE__, __LINE__, #actual, #expected,                    \
                    static_cast<unsigned long long>(check_actual_),            \
                    static_cast<unsigned long long>(check_expected_));         \
      return 1;                                                                \
    }                                                                          \
  } while (false)

int test_empty_snapshot_and_move() {
  ResourceCounters counters;
  HazardDomain hazards;

  {
    HandlePublisher<TrackedResource, TrackedReleaser> publisher(
        TrackedReleaser{}, hazards);
    ReaderContext reader(hazards);

    Snapshot<TrackedResource, TrackedReleaser> empty =
        publisher.acquire(reader.slot());
    CHECK(!empty.valid());

    publisher.publish(TrackedResource{7, 4, counters});
    Snapshot<TrackedResource, TrackedReleaser> first =
        publisher.acquire(reader.slot());
    CHECK(first.valid());
    CHECK_EQ(first->id, 7ULL);

    Snapshot<TrackedResource, TrackedReleaser> moved = std::move(first);
    CHECK(!first.valid());
    CHECK(moved.valid());
    CHECK_EQ(moved->id, 7ULL);

    Snapshot<TrackedResource, TrackedReleaser> copied = moved;
    moved.reset();
    CHECK(copied.valid());
    CHECK_EQ(copied->id, 7ULL);

    copied.reset();
    CHECK(publisher.wait_settled(std::chrono::seconds(2)));
    CHECK_EQ(counters.released.load(), 0ULL);
    CHECK_EQ(counters.live.load(), 1ULL);
  }

  CHECK_EQ(counters.released.load(), 1ULL);
  CHECK_EQ(counters.live.load(), 0ULL);
  CHECK_EQ(counters.constructed.load(), 1ULL);
  return 0;
}

int test_snapshot_delays_physical_release() {
  ResourceCounters counters;
  HazardDomain hazards;
  constexpr std::size_t kKeyCount = 16;

  {
    HandlePublisher<TrackedResource, TrackedReleaser> publisher(
        TrackedReleaser{}, hazards);
    ReaderContext reader(hazards);

    publisher.publish(TrackedResource{1, kKeyCount, counters});
    Snapshot<TrackedResource, TrackedReleaser> old_version =
        publisher.acquire(reader.slot());
    CHECK(old_version.valid());

    Snapshot<TrackedResource, TrackedReleaser> old_reader =
        publisher.acquire(reader.slot());
    CHECK(old_reader.valid());
    CHECK_EQ(old_reader->id, 1ULL);

    publisher.publish(TrackedResource{2, kKeyCount, counters});
    Snapshot<TrackedResource, TrackedReleaser> new_version =
        publisher.acquire(reader.slot());
    CHECK(new_version.valid());
    CHECK_EQ(new_version->id, 2ULL);

    Snapshot<TrackedResource, TrackedReleaser> current_reader =
        publisher.acquire(reader.slot());
    CHECK(current_reader.valid());
    CHECK_EQ(current_reader->id, 2ULL);

    std::uint64_t searched_key = old_reader->keys[7];
    const std::vector<std::uint64_t>& old_keys = old_reader->keys;
    auto found = std::lower_bound(old_keys.begin(), old_keys.end(),
                                 searched_key);
    CHECK(found != old_keys.end());
    CHECK_EQ(*found, searched_key);

    old_reader.reset();
    CHECK_EQ(counters.released.load(), 0ULL);

    Snapshot<TrackedResource, TrackedReleaser> old_copy = old_version;
    old_version.reset();
    CHECK_EQ(counters.released.load(), 0ULL);

    old_copy.reset();
    CHECK(publisher.wait_settled(std::chrono::seconds(5)));
    CHECK_EQ(counters.released.load(), 1ULL);
    CHECK_EQ(counters.live.load(), 1ULL);

    current_reader.reset();
    new_version.reset();
    CHECK(publisher.wait_settled(std::chrono::seconds(2)));
    CHECK_EQ(counters.released.load(), 1ULL);
    CHECK_EQ(counters.live.load(), 1ULL);
  }

  CHECK_EQ(counters.released.load(), 2ULL);
  CHECK_EQ(counters.live.load(), 0ULL);
  CHECK_EQ(counters.constructed.load(), 2ULL);
  return 0;
}

int test_many_sequential_switches() {
  ResourceCounters counters;
  HazardDomain hazards;
  constexpr std::uint64_t kVersionCount = 256;

  {
    HandlePublisher<TrackedResource, TrackedReleaser> publisher(
        TrackedReleaser{}, hazards);
    ReaderContext reader(hazards);

    for (std::uint64_t version = 0; version < kVersionCount; ++version) {
      publisher.publish(TrackedResource{version, 8, counters});
      Snapshot<TrackedResource, TrackedReleaser> snapshot =
          publisher.acquire(reader.slot());
      CHECK(snapshot.valid());
      CHECK_EQ(snapshot->id, version);
    }

    CHECK(publisher.wait_settled(std::chrono::seconds(10)));
    CHECK_EQ(counters.released.load(), kVersionCount - 1);
    CHECK_EQ(counters.live.load(), 1ULL);
  }

  CHECK_EQ(counters.released.load(), kVersionCount);
  CHECK_EQ(counters.live.load(), 0ULL);
  CHECK_EQ(counters.constructed.load(), kVersionCount);
  return 0;
}

int test_concurrent_snapshot_copies() {
  ResourceCounters counters;
  HazardDomain hazards;
  constexpr int kThreads = 8;
  constexpr int kCopiesPerThread = 200;

  {
    HandlePublisher<TrackedResource, TrackedReleaser> publisher(
        TrackedReleaser{}, hazards);
    publisher.publish(TrackedResource{42, 32, counters});

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
      threads.emplace_back([&publisher, &hazards, thread_index] {
        ReaderContext reader(hazards);
        for (int i = 0; i < kCopiesPerThread; ++i) {
          Snapshot<TrackedResource, TrackedReleaser> snapshot =
              publisher.acquire(reader.slot());
          if (!snapshot.valid() || snapshot->id != 42) {
            std::fprintf(stderr, "bad snapshot in thread %d\n",
                         thread_index);
            std::abort();
          }
          Snapshot<TrackedResource, TrackedReleaser> copy = snapshot;
          if (!copy.valid() || copy->keys.size() != 32) {
            std::abort();
          }
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }

    CHECK(publisher.wait_settled(std::chrono::seconds(5)));
    CHECK_EQ(counters.released.load(), 0ULL);
    CHECK_EQ(counters.live.load(), 1ULL);
  }

  CHECK_EQ(counters.released.load(), 1ULL);
  CHECK_EQ(counters.live.load(), 0ULL);
  return 0;
}

}  // namespace

int main() {
  struct TestCase {
    const char* name;
    int (*function)();
  };

  const TestCase cases[] = {
      {"empty_snapshot_and_move", test_empty_snapshot_and_move},
      {"snapshot_delays_physical_release",
       test_snapshot_delays_physical_release},
      {"many_sequential_switches", test_many_sequential_switches},
      {"concurrent_snapshot_copies", test_concurrent_snapshot_copies},
  };

  for (const TestCase& test_case : cases) {
    std::printf("[ RUN      ] %s\n", test_case.name);
    const int result = test_case.function();
    if (result != 0) {
      std::fprintf(stderr, "[  FAILED  ] %s\n", test_case.name);
      return result;
    }
    std::printf("[       OK ] %s\n", test_case.name);
  }

  std::printf("[  PASSED  ] %zu test(s)\n", sizeof(cases) / sizeof(cases[0]));
  return 0;
}
