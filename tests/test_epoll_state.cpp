#include "epoll_state/epoll_state.hpp"

#include <atomic>
#include <array>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

using epollsm::Event;
using epollsm::Epoll;
using epollsm::EpollNetwork;
using namespace epollsm;

namespace {

int g_checks = 0;
int g_failures = 0;

#define EXPECT_TRUE(condition)                                                  \
  do {                                                                         \
    ++g_checks;                                                                \
    if (!(condition)) {                                                        \
      ++g_failures;                                                           \
      std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_TRUE(%s)\n", __FILE__,       \
                    __LINE__, #condition);                                     \
    }                                                                          \
  } while (0)

#define EXPECT_EQ(actual, expected)                                             \
  do {                                                                         \
    const auto actual_value = (actual);                                        \
    const auto expected_value = (expected);                                    \
    ++g_checks;                                                                \
    if (!(actual_value == expected_value)) {                                   \
      ++g_failures;                                                           \
      std::fprintf(stderr, "[FAIL] %s:%d: %s == %s (%lld != %lld)\n",         \
                    __FILE__, __LINE__, #actual, #expected,                     \
                    static_cast<long long>(actual_value),                      \
                    static_cast<long long>(expected_value));                   \
    }                                                                          \
  } while (0)

bool WaitOne(EpollNetwork& network, int epfd, Event& event,
             int timeout_ms = 1000) {
  Event events[8]{};
  const int count = network.wait(epfd, events, 8, timeout_ms);
  if (count != 1) {
    std::fprintf(stderr, "WaitOne expected 1 event, got %d\n", count);
    return false;
  }
  event = events[0];
  return true;
}

void test_ctl_lifecycle_and_validation() {
  EpollNetwork network;
  const int epfd = network.create_epoll();
  EXPECT_TRUE(epfd >= epollsm::EPOLLSM_OK);

  Event event{EPOLLSM_EPOLLIN, 101};
  EXPECT_EQ(network.ctl(-1, epollsm::EPOLLSM_CTL_ADD, 10, event),
            epollsm::EPOLLSM_EBADF);
  EXPECT_EQ(network.ctl(epfd, 99, 10, event), epollsm::EPOLLSM_EINVAL);
  Event invalid_mask{EPOLLSM_EPOLLIN | (1U << 27), 1};
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 10, invalid_mask),
            epollsm::EPOLLSM_EINVAL);

  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 10, event),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 10, event),
            epollsm::EPOLLSM_EEXIST);
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_MOD, 11, event),
            epollsm::EPOLLSM_ENOENT);
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_DEL, 10, Event{}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_DEL, 10, Event{}),
            epollsm::EPOLLSM_ENOENT);

  Event output[2]{};
  EXPECT_EQ(network.wait(epfd, nullptr, 2, 0), -epollsm::EPOLLSM_EINVAL);
  EXPECT_EQ(network.wait(epfd, output, 0, 0), -epollsm::EPOLLSM_EINVAL);

  EXPECT_EQ(network.close_epoll(epfd), epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.close_epoll(epfd), epollsm::EPOLLSM_EBADF);
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 12, event),
            epollsm::EPOLLSM_EBADF);

  Epoll raii_ep(network);
  EXPECT_TRUE(raii_ep.valid());
  EXPECT_EQ(raii_ep.add(13, Event{EPOLLSM_EPOLLOUT, 13}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(raii_ep.remove(13), epollsm::EPOLLSM_OK);
}

void test_level_trigger_requeue_and_clear() {
  EpollNetwork network;
  const int epfd = network.create_epoll();
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 100,
                       Event{EPOLLSM_EPOLLIN, 1001}),
            epollsm::EPOLLSM_OK);

  Event events[4]{};
  EXPECT_EQ(network.wait(epfd, events, 4, 0), 0);
  EXPECT_EQ(network.notify(100, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);

  EXPECT_EQ(network.wait(epfd, events, 4, 1000), 1);
  EXPECT_EQ(events[0].events & EPOLLSM_EPOLLIN, EPOLLSM_EPOLLIN);
  EXPECT_EQ(events[0].data, 1001U);

  EXPECT_EQ(network.wait(epfd, events, 4, 0), 1);
  EXPECT_EQ(events[0].data, 1001U);

  EXPECT_EQ(network.set_ready(100, 0), epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.wait(epfd, events, 4, 50), 0);
  EXPECT_EQ(network.wait(epfd, events, 4, 50), 0);

  EXPECT_EQ(network.notify(100, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.wait(epfd, events, 4, 1000), 1);
  EXPECT_EQ(events[0].data, 1001U);
}

void test_edge_trigger_only_on_new_notification() {
  EpollNetwork network;
  const int epfd = network.create_epoll();
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 101,
                       Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLET, 101}),
            epollsm::EPOLLSM_OK);

  Event events[4]{};
  EXPECT_EQ(network.wait(epfd, events, 4, 0), 0);
  EXPECT_EQ(network.notify(101, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.wait(epfd, events, 4, 1000), 1);
  EXPECT_EQ(events[0].data, 101U);

  EXPECT_EQ(network.wait(epfd, events, 4, 50), 0);
  for (int i = 0; i < 8; ++i) {
    EXPECT_EQ(network.notify(101, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  }
  EXPECT_EQ(network.wait(epfd, events, 4, 1000), 1);
  EXPECT_EQ(events[0].data, 101U);
  EXPECT_EQ(network.wait(epfd, events, 4, 50), 0);

  EXPECT_EQ(network.notify(102, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 102,
                       Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLET, 102}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.wait(epfd, events, 4, 1000), 1);
  EXPECT_EQ(events[0].data, 102U);
  EXPECT_EQ(network.wait(epfd, events, 4, 50), 0);
}

void test_oneshot_rearms_only_by_mod() {
  const std::uint32_t modes[] = {0U, EPOLLSM_EPOLLET};
  for (std::uint32_t mode : modes) {
    EpollNetwork network;
    const int epfd = network.create_epoll();
    const int fd = 200 + static_cast<int>(mode != 0);
    EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, fd,
                          Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLONESHOT | mode,
                                1}),
              epollsm::EPOLLSM_OK);

    EXPECT_EQ(network.notify(fd, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
    Event event{};
    EXPECT_TRUE(WaitOne(network, epfd, event));
    EXPECT_EQ(event.data, 1U);

    EXPECT_EQ(network.notify(fd, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
    Event events[2]{};
    EXPECT_EQ(network.wait(epfd, events, 2, 50), 0);

    EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_MOD, fd,
                          Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLONESHOT | mode,
                                2}),
              epollsm::EPOLLSM_OK);
    EXPECT_TRUE(WaitOne(network, epfd, event));
    EXPECT_EQ(event.data, 2U);

    EXPECT_EQ(network.notify(fd, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
    EXPECT_EQ(network.wait(epfd, events, 2, 50), 0);

    EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_MOD, fd,
                          Event{EPOLLSM_EPOLLIN, 3}),
              epollsm::EPOLLSM_OK);
    EXPECT_TRUE(WaitOne(network, epfd, event));
    EXPECT_EQ(event.data, 3U);
    EXPECT_EQ(network.wait(epfd, events, 2, 0), 1);
    EXPECT_EQ(events[0].data, 3U);
    EXPECT_EQ(network.set_ready(fd, 0), epollsm::EPOLLSM_OK);
    EXPECT_EQ(network.wait(epfd, events, 2, 50), 0);
  }
}

void test_event_mask_filtering_and_del() {
  EpollNetwork network;
  const int epfd = network.create_epoll();
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 300,
                       Event{EPOLLSM_EPOLLOUT, 300}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.notify(300, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  Event events[4]{};
  EXPECT_EQ(network.wait(epfd, events, 4, 50), 0);
  EXPECT_EQ(network.notify(300, EPOLLSM_EPOLLOUT), epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.wait(epfd, events, 4, 1000), 1);
  EXPECT_EQ(events[0].events & EPOLLSM_EPOLLOUT, EPOLLSM_EPOLLOUT);

  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_DEL, 300, Event{}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.notify(300, EPOLLSM_EPOLLOUT), epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.wait(epfd, events, 4, 50), 0);
}

void test_exclusive_routing_and_immutable_rules() {
  EpollNetwork network;
  const int first = network.create_epoll();
  const int second = network.create_epoll();
  const int normal = network.create_epoll();

  EXPECT_EQ(network.ctl(first, epollsm::EPOLLSM_CTL_ADD, 400,
                       Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE, 401}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(second, epollsm::EPOLLSM_CTL_ADD, 400,
                        Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE, 402}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(normal, epollsm::EPOLLSM_CTL_ADD, 400,
                       Event{EPOLLSM_EPOLLIN, 403}),
            epollsm::EPOLLSM_OK);

  EXPECT_EQ(network.notify(400, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  Event event{};
  EXPECT_TRUE(WaitOne(network, first, event));
  EXPECT_EQ(event.data, 401U);
  Event events[4]{};
  EXPECT_EQ(network.wait(second, events, 4, 50), 0);
  EXPECT_TRUE(WaitOne(network, normal, event));
  EXPECT_EQ(event.data, 403U);

  EXPECT_EQ(network.ctl(first, epollsm::EPOLLSM_CTL_MOD, 400,
                         Event{EPOLLSM_EPOLLIN, 499}),
            epollsm::EPOLLSM_EINVAL);
  EXPECT_EQ(network.ctl(normal, epollsm::EPOLLSM_CTL_MOD, 400,
                        Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE, 404}),
            epollsm::EPOLLSM_EINVAL);

  const int parent = network.create_epoll();
  const int child = network.create_epoll();
  EXPECT_EQ(network.ctl(parent, epollsm::EPOLLSM_CTL_ADD, child,
                        Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE, 1}),
            epollsm::EPOLLSM_EINVAL);
  EXPECT_EQ(network.wait(parent, events, 4, 0), 0);

  EXPECT_EQ(network.ctl(first, epollsm::EPOLLSM_CTL_ADD, 401,
                       Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE |
                                 EPOLLSM_EPOLLONESHOT,
                             1}),
            epollsm::EPOLLSM_EINVAL);

  const int edge_first = network.create_epoll();
  const int edge_second = network.create_epoll();
  EXPECT_EQ(network.ctl(edge_first, epollsm::EPOLLSM_CTL_ADD, 402,
                       Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE |
                                 EPOLLSM_EPOLLET,
                             501}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(edge_second, epollsm::EPOLLSM_CTL_ADD, 402,
                        Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE |
                                  EPOLLSM_EPOLLET,
                              502}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.notify(402, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  EXPECT_TRUE(WaitOne(network, edge_first, event));
  EXPECT_EQ(event.data, 501U);
  EXPECT_EQ(network.wait(edge_second, events, 4, 50), 0);
  EXPECT_EQ(network.wait(edge_first, events, 4, 50), 0);
  EXPECT_EQ(network.notify(402, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  EXPECT_TRUE(WaitOne(network, edge_first, event));
  EXPECT_EQ(event.data, 501U);
  EXPECT_EQ(network.wait(edge_second, events, 4, 50), 0);

  const int removable_first = network.create_epoll();
  const int removable_second = network.create_epoll();
  EXPECT_EQ(network.ctl(removable_first, epollsm::EPOLLSM_CTL_ADD, 403,
                        Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE |
                                  EPOLLSM_EPOLLET,
                              601}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(removable_second, epollsm::EPOLLSM_CTL_ADD, 403,
                        Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLEXCLUSIVE |
                                  EPOLLSM_EPOLLET,
                              602}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.notify(403, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  EXPECT_TRUE(WaitOne(network, removable_first, event));
  EXPECT_EQ(event.data, 601U);
  EXPECT_EQ(network.ctl(removable_first, epollsm::EPOLLSM_CTL_DEL, 403,
                        Event{}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.notify(403, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  EXPECT_TRUE(WaitOne(network, removable_second, event));
  EXPECT_EQ(event.data, 602U);
}

struct Chain {
  std::vector<int> epolls;
  int top = -1;
  int bottom = -1;
  int base_fd = -1;
};

Chain BuildNestedChain(EpollNetwork& network, int depth, int base_fd,
                      std::uint32_t nested_flags, std::uint64_t seed) {
  Chain chain;
  chain.base_fd = base_fd;
  chain.epolls.reserve(static_cast<std::size_t>(depth + 1));
  for (int i = 0; i <= depth; ++i) {
    chain.epolls.push_back(network.create_epoll());
  }
  EXPECT_EQ(network.ctl(chain.epolls[static_cast<std::size_t>(depth)],
                        epollsm::EPOLLSM_CTL_ADD, base_fd,
                        Event{EPOLLSM_EPOLLIN, seed + static_cast<uint64_t>(depth)}),
            epollsm::EPOLLSM_OK);
  for (int i = depth - 1; i >= 0; --i) {
    const int child = chain.epolls[static_cast<std::size_t>(i + 1)];
    const int parent = chain.epolls[static_cast<std::size_t>(i)];
    EXPECT_EQ(network.ctl(parent, epollsm::EPOLLSM_CTL_ADD, child,
                          Event{EPOLLSM_EPOLLIN | nested_flags,
                                seed + static_cast<uint64_t>(i)}),
              epollsm::EPOLLSM_OK);
  }
  chain.top = chain.epolls.front();
  chain.bottom = chain.epolls.back();
  return chain;
}

void test_topology_cycles_depth_and_cascade() {
  EpollNetwork network;
  const int self = network.create_epoll();
  EXPECT_EQ(network.ctl(self, epollsm::EPOLLSM_CTL_ADD, self,
                       Event{EPOLLSM_EPOLLIN, 1}),
            epollsm::EPOLLSM_ELOOP);

  const int a = network.create_epoll();
  const int b = network.create_epoll();
  const int c = network.create_epoll();
  EXPECT_EQ(network.ctl(a, epollsm::EPOLLSM_CTL_ADD, b,
                       Event{EPOLLSM_EPOLLIN, 1}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(b, epollsm::EPOLLSM_CTL_ADD, c,
                       Event{EPOLLSM_EPOLLIN, 2}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.ctl(c, epollsm::EPOLLSM_CTL_ADD, a,
                       Event{EPOLLSM_EPOLLIN, 3}),
            epollsm::EPOLLSM_ELOOP);
  EXPECT_EQ(network.ctl(b, epollsm::EPOLLSM_CTL_ADD, a,
                       Event{EPOLLSM_EPOLLIN, 4}),
            epollsm::EPOLLSM_ELOOP);

  EXPECT_EQ(network.ctl(c, epollsm::EPOLLSM_CTL_ADD, 500,
                       Event{EPOLLSM_EPOLLIN, 500}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.notify(500, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  Event event{};
  EXPECT_TRUE(WaitOne(network, c, event));
  EXPECT_EQ(event.data, 500U);

  const Chain chain =
      BuildNestedChain(network, EPOLLSM_MAX_NESTING_DEPTH, 600,
                       EPOLLSM_EPOLLET, 1000);
  EXPECT_EQ(chain.epolls.size(),
            static_cast<std::size_t>(EPOLLSM_MAX_NESTING_DEPTH + 1));
  Event before[4]{};
  EXPECT_EQ(network.wait(chain.top, before, 4, 0), 0);

  EXPECT_EQ(network.notify(chain.base_fd, EPOLLSM_EPOLLIN),
            epollsm::EPOLLSM_OK);
  for (std::size_t i = 0; i < chain.epolls.size(); ++i) {
    Event events[4]{};
    const int count = network.wait(chain.epolls[i], events, 4, 2000);
    EXPECT_EQ(count, 1);
    if (count == 1) {
      const std::uint64_t expected =
          1000U + static_cast<std::uint64_t>(i);
      EXPECT_EQ(events[0].data, expected);
      EXPECT_TRUE((events[0].events & EPOLLSM_EPOLLIN) != 0);
    }
  }

  const int extra_root = network.create_epoll();
  EXPECT_EQ(network.ctl(extra_root, epollsm::EPOLLSM_CTL_ADD, chain.top,
                        Event{EPOLLSM_EPOLLIN, 999}),
            epollsm::EPOLLSM_EINVAL);
}

void test_ovflist_handoff_during_scan() {
  EpollNetwork network;
  const int epfd = network.create_epoll();
  EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 700,
                       Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLET, 700}),
            epollsm::EPOLLSM_OK);
  EXPECT_EQ(network.notify(700, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);

  std::atomic<int> hook_calls{0};
  network.set_scan_hook([&](int hooked_epfd) {
    if (hooked_epfd != epfd) {
      return;
    }
    if (hook_calls.fetch_add(1, std::memory_order_acq_rel) == 0) {
      EXPECT_EQ(network.notify(700, EPOLLSM_EPOLLIN),
                epollsm::EPOLLSM_OK);
    }
  });

  Event events[8]{};
  EXPECT_EQ(network.wait(epfd, events, 8, 1000), 1);
  EXPECT_EQ(events[0].data, 700U);
  EXPECT_EQ(hook_calls.load(std::memory_order_acquire), 1);

  const epollsm::Statistics stats = network.statistics(epfd);
  EXPECT_TRUE(stats.overflow_enqueued >= 1);
  EXPECT_TRUE(stats.overflow_merged >= 1);

  EXPECT_EQ(network.wait(epfd, events, 8, 1000), 1);
  EXPECT_EQ(events[0].data, 700U);
  network.set_scan_hook(nullptr);
}

void test_wait_capacity_preserves_unprocessed_entries() {
  EpollNetwork network;
  const int epfd = network.create_epoll();
  for (int fd = 800; fd < 805; ++fd) {
    EXPECT_EQ(network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, fd,
                         Event{EPOLLSM_EPOLLIN | EPOLLSM_EPOLLET,
                               static_cast<std::uint64_t>(fd)}),
              epollsm::EPOLLSM_OK);
    EXPECT_EQ(network.notify(fd, EPOLLSM_EPOLLIN), epollsm::EPOLLSM_OK);
  }

  Event first_batch[2]{};
  EXPECT_EQ(network.wait(epfd, first_batch, 2, 1000), 2);
  EXPECT_EQ(first_batch[0].data, 800U);
  EXPECT_EQ(first_batch[1].data, 801U);

  Event second_batch[8]{};
  EXPECT_EQ(network.wait(epfd, second_batch, 8, 1000), 3);
  EXPECT_EQ(second_batch[0].data, 802U);
  EXPECT_EQ(second_batch[1].data, 803U);
  EXPECT_EQ(second_batch[2].data, 804U);
}

struct Mailbox {
  mutable std::mutex mutex;
  std::queue<std::uint64_t> messages;
  std::uint64_t produced = 0;
};

void test_concurrent_send_receive_zero_lost() {
  constexpr int kFds = 16;
  constexpr int kProducersPerFd = 4;
  constexpr int kMessagesPerProducer = 250;
  constexpr std::uint64_t kTotal =
      static_cast<std::uint64_t>(kFds) * kProducersPerFd *
      kMessagesPerProducer;
  constexpr int kBaseFd = 1000;

  EpollNetwork network;
  Epoll epoll(network);
  std::array<Mailbox, kFds> mailboxes;
  std::atomic<std::uint64_t> sequence{0};
  std::atomic<int> notify_errors{0};

  for (int index = 0; index < kFds; ++index) {
    const int fd = kBaseFd + index;
    const std::uint32_t mode =
        (index % 2 == 0) ? 0U : EPOLLSM_EPOLLET;
    EXPECT_EQ(epoll.add(fd, Event{EPOLLSM_EPOLLIN | mode,
                                  static_cast<std::uint64_t>(fd)}),
              epollsm::EPOLLSM_OK);
  }

  std::vector<std::thread> producers;
  producers.reserve(static_cast<std::size_t>(kFds * kProducersPerFd));
  for (int index = 0; index < kFds; ++index) {
    for (int producer = 0; producer < kProducersPerFd; ++producer) {
      producers.emplace_back([&, index]() {
        const int fd = kBaseFd + index;
        Mailbox& mailbox = mailboxes[static_cast<std::size_t>(index)];
        for (int message = 0; message < kMessagesPerProducer; ++message) {
          const std::uint64_t id =
              sequence.fetch_add(1, std::memory_order_relaxed);
          {
            std::lock_guard<std::mutex> lock(mailbox.mutex);
            mailbox.messages.push(id);
            ++mailbox.produced;
          }
          if (network.notify(fd, EPOLLSM_EPOLLIN) != epollsm::EPOLLSM_OK) {
            notify_errors.fetch_add(1, std::memory_order_relaxed);
          }
          if ((message & 7) == 0) {
            std::this_thread::yield();
          }
        }
      });
    }
  }

  std::uint64_t received = 0;
  Event events[256]{};
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(20);
  while (received < kTotal &&
         std::chrono::steady_clock::now() < deadline) {
    const int count = epoll.wait(events, 256, 50);
    if (count < 0) {
      EXPECT_TRUE(false);
      std::fprintf(stderr, "stress wait failed: %d\n", count);
      break;
    }
    for (int i = 0; i < count; ++i) {
      const int fd = static_cast<int>(events[i].data);
      const int index = fd - kBaseFd;
      if (index < 0 || index >= kFds) {
        EXPECT_TRUE(false);
        continue;
      }
      Mailbox& mailbox = mailboxes[static_cast<std::size_t>(index)];
      std::queue<std::uint64_t> batch;
      std::size_t drained = 0;
      {
        std::lock_guard<std::mutex> lock(mailbox.mutex);
        drained = mailbox.messages.size();
        batch.swap(mailbox.messages);
      }
      received += static_cast<std::uint64_t>(drained);
    }
  }

  for (std::thread& producer : producers) {
    producer.join();
  }
  EXPECT_EQ(notify_errors.load(std::memory_order_acquire), 0);

  const auto final_deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(5);
  while (received < kTotal &&
         std::chrono::steady_clock::now() < final_deadline) {
    const int count = epoll.wait(events, 256, 100);
    if (count <= 0) {
      break;
    }
    for (int i = 0; i < count; ++i) {
      const int fd = static_cast<int>(events[i].data);
      const int index = fd - kBaseFd;
      Mailbox& mailbox = mailboxes[static_cast<std::size_t>(index)];
      std::queue<std::uint64_t> batch;
      std::size_t drained = 0;
      {
        std::lock_guard<std::mutex> lock(mailbox.mutex);
        drained = mailbox.messages.size();
        batch.swap(mailbox.messages);
      }
      received += static_cast<std::uint64_t>(drained);
    }
  }

  std::uint64_t produced_total = 0;
  for (const Mailbox& mailbox : mailboxes) {
    std::lock_guard<std::mutex> lock(mailbox.mutex);
    produced_total += mailbox.produced;
    EXPECT_TRUE(mailbox.messages.empty());
  }

  EXPECT_EQ(produced_total, kTotal);
  EXPECT_EQ(received, kTotal);
  const epollsm::Statistics stats = epoll.statistics();
  std::printf("stress: received=%llu overflow_enqueued=%llu "
              "overflow_merged=%llu\n",
              static_cast<unsigned long long>(received),
              static_cast<unsigned long long>(stats.overflow_enqueued),
              static_cast<unsigned long long>(stats.overflow_merged));
}

void test_real_pipe_concurrent_io_zero_lost() {
  constexpr int kPipeCount = 8;
  constexpr int kWritersPerPipe = 2;
  constexpr int kBytesPerWriter = 500;
  constexpr std::uint64_t kTotalBytes =
      static_cast<std::uint64_t>(kPipeCount) * kWritersPerPipe *
      kBytesPerWriter;

  std::vector<std::array<int, 2>> pipes(
      static_cast<std::size_t>(kPipeCount), std::array<int, 2>{-1, -1});
  for (int i = 0; i < kPipeCount; ++i) {
    const int rc = ::pipe2(pipes[static_cast<std::size_t>(i)].data(),
                           O_NONBLOCK | O_CLOEXEC);
    EXPECT_EQ(rc, 0);
    if (rc != 0) {
      std::fprintf(stderr, "pipe2 failed: %s\n", std::strerror(errno));
      return;
    }
  }

  EpollNetwork network;
  Epoll epoll(network);
  for (int i = 0; i < kPipeCount; ++i) {
    const int read_fd = pipes[static_cast<std::size_t>(i)][0];
    EXPECT_EQ(epoll.add(read_fd,
                        Event{EPOLLSM_EPOLLIN,
                              static_cast<std::uint64_t>(read_fd)}),
              EPOLLSM_OK);
  }

  std::atomic<bool> bridge_stop{false};
  std::atomic<std::uint64_t> written_bytes{0};
  std::atomic<std::uint64_t> write_errors{0};

  std::vector<pollfd> poll_descriptors;
  poll_descriptors.reserve(static_cast<std::size_t>(kPipeCount));
  for (int i = 0; i < kPipeCount; ++i) {
    pollfd descriptor{};
    descriptor.fd = pipes[static_cast<std::size_t>(i)][0];
    descriptor.events = static_cast<short>(POLLIN);
    descriptor.revents = 0;
    poll_descriptors.push_back(descriptor);
  }

  std::thread bridge([&]() {
    while (!bridge_stop.load(std::memory_order_acquire)) {
      const int ready = ::poll(poll_descriptors.data(),
                               static_cast<nfds_t>(poll_descriptors.size()),
                               10);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        std::fprintf(stderr, "poll bridge failed: %s\n",
                     std::strerror(errno));
        break;
      }
      for (std::size_t i = 0; i < poll_descriptors.size(); ++i) {
        if ((poll_descriptors[i].revents &
             (POLLIN | POLLERR | POLLHUP)) != 0) {
          network.notify(poll_descriptors[i].fd, EPOLLSM_EPOLLIN);
        }
      }
    }
  });

  std::vector<std::thread> writers;
  writers.reserve(static_cast<std::size_t>(kPipeCount * kWritersPerPipe));
  for (int pipe_index = 0; pipe_index < kPipeCount; ++pipe_index) {
    for (int writer_index = 0; writer_index < kWritersPerPipe;
         ++writer_index) {
      writers.emplace_back([&, pipe_index, writer_index]() {
        const int write_fd =
            pipes[static_cast<std::size_t>(pipe_index)][1];
        for (int byte_index = 0; byte_index < kBytesPerWriter;
             ++byte_index) {
          const unsigned char value = static_cast<unsigned char>(
              (pipe_index * 37 + writer_index * 13 + byte_index) & 0xff);
          const ssize_t result = ::write(write_fd, &value, sizeof(value));
          if (result == 1) {
            written_bytes.fetch_add(1, std::memory_order_relaxed);
          } else {
            write_errors.fetch_add(1, std::memory_order_relaxed);
          }
          if ((byte_index & 15) == 0) {
            std::this_thread::yield();
          }
        }
      });
    }
  }

  std::uint64_t received_bytes = 0;
  char buffer[256]{};
  Event events[64]{};
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (received_bytes < kTotalBytes &&
         std::chrono::steady_clock::now() < deadline) {
    const int count = epoll.wait(events, 64, 50);
    if (count < 0) {
      EXPECT_TRUE(false);
      std::fprintf(stderr, "pipe stress wait failed: %d\n", count);
      break;
    }
    for (int i = 0; i < count; ++i) {
      const int read_fd = static_cast<int>(events[i].data);
      while (true) {
        const ssize_t result = ::read(read_fd, buffer, sizeof(buffer));
        if (result > 0) {
          received_bytes += static_cast<std::uint64_t>(result);
        } else {
          break;
        }
      }
    }
  }

  bridge_stop.store(true, std::memory_order_release);
  bridge.join();
  for (std::thread& writer : writers) {
    writer.join();
  }

  EXPECT_EQ(write_errors.load(std::memory_order_acquire), 0U);
  EXPECT_EQ(written_bytes.load(std::memory_order_acquire), kTotalBytes);
  EXPECT_EQ(received_bytes, kTotalBytes);

  for (auto& pipe_fds : pipes) {
    if (pipe_fds[0] >= 0) {
      ::close(pipe_fds[0]);
    }
    if (pipe_fds[1] >= 0) {
      ::close(pipe_fds[1]);
    }
  }

  std::printf("real-pipe stress: written=%llu read=%llu errors=%llu\n",
              static_cast<unsigned long long>(written_bytes.load()),
              static_cast<unsigned long long>(received_bytes),
              static_cast<unsigned long long>(write_errors.load()));
}

using TestFunction = void (*)();

struct NamedTest {
  const char* name;
  TestFunction function;
};

}  // namespace

int main() {
  const NamedTest tests[] = {
      {"ctl_lifecycle_and_validation", test_ctl_lifecycle_and_validation},
      {"level_trigger_requeue_and_clear", test_level_trigger_requeue_and_clear},
      {"edge_trigger_only_on_new_notification",
       test_edge_trigger_only_on_new_notification},
      {"oneshot_rearms_only_by_mod", test_oneshot_rearms_only_by_mod},
      {"event_mask_filtering_and_del", test_event_mask_filtering_and_del},
      {"exclusive_routing_and_immutable_rules",
       test_exclusive_routing_and_immutable_rules},
      {"topology_cycles_depth_and_cascade",
       test_topology_cycles_depth_and_cascade},
      {"ovflist_handoff_during_scan", test_ovflist_handoff_during_scan},
      {"wait_capacity_preserves_unprocessed_entries",
       test_wait_capacity_preserves_unprocessed_entries},
      {"concurrent_send_receive_zero_lost",
       test_concurrent_send_receive_zero_lost},
      {"real_pipe_concurrent_io_zero_lost",
       test_real_pipe_concurrent_io_zero_lost},
  };

  for (const NamedTest& test : tests) {
    std::printf("[RUN] %s\n", test.name);
    test.function();
    std::printf("[DONE] %s failures=%d checks=%d\n", test.name, g_failures,
                g_checks);
  }

  if (g_failures != 0) {
    std::fprintf(stderr, "epoll_state tests failed: %d check failures\n",
                 g_failures);
    return 1;
  }
  std::printf("epoll_state tests passed: %d checks\n", g_checks);
  return 0;
}
