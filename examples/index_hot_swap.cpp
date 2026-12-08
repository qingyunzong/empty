#include "hot_handle/hot_handle.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace hot_handle;

namespace {

class ExampleIndex {
public:
  static constexpr std::size_t kEntryCount = 64;

  ExampleIndex(std::uint64_t generation, std::atomic<std::size_t>& live_count)
      : generation_(generation), live_count_( & live_count) {
    for (std::size_t i = 0; i < kEntryCount; ++i) {
      keys_[i] = generation * 1'000ULL + static_cast<std::uint64_t>(i);
      values_[i] = generation * 100ULL + static_cast<std::uint64_t>(i);
    }
    live_count_->fetch_add(1, std::memory_order_relaxed);
  }

  ExampleIndex(const ExampleIndex&) = delete;
  ExampleIndex& operator=(const ExampleIndex&) = delete;

  ExampleIndex(ExampleIndex&& other) noexcept
      : generation_(other.generation_),
        keys_(other.keys_),
        values_(other.values_),
        live_count_(other.live_count_) {
    other.live_count_ = nullptr;
  }

  ExampleIndex& operator=(ExampleIndex&&) = delete;

  ~ExampleIndex() {
    if (live_count_ != nullptr) {
      live_count_->fetch_sub(1, std::memory_order_relaxed);
    }
  }

  std::uint64_t key_at(std::size_t index) const noexcept {
    return keys_[index];
  }

  std::uint64_t value_at(std::size_t index) const noexcept {
    return values_[index];
  }

  std::uint64_t search(std::uint64_t key) const noexcept {
    std::size_t low = 0;
    std::size_t high = kEntryCount;
    while (low < high) {
      const std::size_t middle = low + (high - low) / 2;
      if (keys_[middle] == key) {
        return values_[middle];
      }
      if (keys_[middle] < key) {
        low = middle + 1;
      } else {
        high = middle;
      }
    }
    return 0;
  }

private:
  std::uint64_t generation_ = 0;
  std::array<std::uint64_t, kEntryCount> keys_{};
  std::array<std::uint64_t, kEntryCount> values_{};
  std::atomic<std::size_t>* live_count_ = nullptr;
};

struct ExampleReleaser {
  std::atomic<std::uint64_t>* released = nullptr;

  void release(ExampleIndex&) noexcept {
    released->fetch_add(1, std::memory_order_relaxed);
  }
};

}  // namespace

int main() {
  std::atomic<std::size_t> live_sets{0};
  std::atomic<std::uint64_t> released_sets{0};
  HazardDomain hazards;

  constexpr std::uint64_t kVersions = 17;

  {
    HandlePublisher<ExampleIndex, ExampleReleaser> publisher(
        ExampleReleaser{&released_sets}, hazards);
    publisher.publish(ExampleIndex{1, live_sets});

    std::atomic<bool> stop_readers{false};
    std::vector<std::thread> readers;
    readers.reserve(4);

    for (unsigned reader_index = 0; reader_index < 4; ++reader_index) {
      readers.emplace_back([&publisher, &hazards, &stop_readers,
                            reader_index] {
        ReaderContext reader(hazards);
        std::uint64_t checks = 0;
        while (!stop_readers.load(std::memory_order_acquire)) {
          Snapshot<ExampleIndex, ExampleReleaser> snapshot =
              publisher.acquire(reader.slot());
          if (snapshot.valid()) {
            const std::size_t entry =
                static_cast<std::size_t>(checks % ExampleIndex::kEntryCount);
            const std::uint64_t key = snapshot->key_at(entry);
            const std::uint64_t expected = snapshot->value_at(entry);
            if (snapshot->search(key) != expected) {
              std::fprintf(stderr, "reader %u observed corrupt index\n",
                           reader_index);
              std::abort();
            }
          }
          ++checks;
          if ((checks & 1023ULL) == 0) {
            std::this_thread::yield();
          }
        }
      });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    for (std::uint64_t generation = 2; generation <= kVersions;
         ++generation) {
      publisher.publish(ExampleIndex{generation, live_sets});
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    stop_readers.store(true, std::memory_order_release);
    for (std::thread& reader : readers) {
      reader.join();
    }

    if (!publisher.wait_settled(std::chrono::seconds(5))) {
      std::fprintf(stderr, "example: reclamation did not settle\n");
      return 1;
    }

    std::printf("hot-switch example: old versions released=%llu, "
                "live sets=%zu (current)\n",
                static_cast<unsigned long long>(
                    released_sets.load(std::memory_order_relaxed)),
                live_sets.load(std::memory_order_relaxed));
  }

  std::printf("hot-switch example: after shutdown released=%llu, "
              "live sets=%zu\n",
              static_cast<unsigned long long>(
                  released_sets.load(std::memory_order_relaxed)),
              live_sets.load(std::memory_order_relaxed));

  return released_sets.load() == kVersions && live_sets.load() == 0 ? 0 : 1;
}
