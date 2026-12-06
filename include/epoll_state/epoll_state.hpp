#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace epollsm {

inline constexpr std::uint32_t EPOLLSM_EPOLLIN = 0x00000001U;
inline constexpr std::uint32_t EPOLLSM_EPOLLPRI = 0x00000002U;
inline constexpr std::uint32_t EPOLLSM_EPOLLOUT = 0x00000004U;
inline constexpr std::uint32_t EPOLLSM_EPOLLERR = 0x00000008U;
inline constexpr std::uint32_t EPOLLSM_EPOLLHUP = 0x00000010U;
inline constexpr std::uint32_t EPOLLSM_EPOLLNVAL = 0x00000020U;
inline constexpr std::uint32_t EPOLLSM_EPOLLRDNORM = 0x00000040U;
inline constexpr std::uint32_t EPOLLSM_EPOLLRDBAND = 0x00000080U;
inline constexpr std::uint32_t EPOLLSM_EPOLLWRNORM = 0x00000100U;
inline constexpr std::uint32_t EPOLLSM_EPOLLWRBAND = 0x00000200U;
inline constexpr std::uint32_t EPOLLSM_EPOLLMSG = 0x00000400U;
inline constexpr std::uint32_t EPOLLSM_EPOLLRDHUP = 0x00002000U;

inline constexpr std::uint32_t EPOLLSM_EPOLLEXCLUSIVE = 1U << 28;
inline constexpr std::uint32_t EPOLLSM_EPOLLWAKEUP = 1U << 29;
inline constexpr std::uint32_t EPOLLSM_EPOLLONESHOT = 1U << 30;
inline constexpr std::uint32_t EPOLLSM_EPOLLET = 1U << 31;

inline constexpr int EPOLLSM_CTL_ADD = 1;
inline constexpr int EPOLLSM_CTL_DEL = 2;
inline constexpr int EPOLLSM_CTL_MOD = 3;

inline constexpr int EPOLLSM_OK = 0;
inline constexpr int EPOLLSM_ENOENT = 2;
inline constexpr int EPOLLSM_EBADF = 9;
inline constexpr int EPOLLSM_EEXIST = 17;
inline constexpr int EPOLLSM_EINVAL = 22;
inline constexpr int EPOLLSM_ELOOP = 40;

inline constexpr int EPOLLSM_MAX_NESTING_DEPTH = 5;

struct Event {
  std::uint32_t events = 0;
  std::uint64_t data = 0;
};

struct Statistics {
  std::uint64_t notify_count = 0;
  std::uint64_t wait_count = 0;
  std::uint64_t returned_events = 0;
  std::uint64_t overflow_enqueued = 0;
  std::uint64_t overflow_merged = 0;
  std::size_t ready_list_size = 0;
  std::size_t overflow_list_size = 0;
  bool scan_active = false;
};

class EpollNetwork {
 public:
  struct Impl;

  EpollNetwork();
  ~EpollNetwork();

  EpollNetwork(const EpollNetwork&) = delete;
  EpollNetwork& operator=(const EpollNetwork&) = delete;

  int create_epoll(std::uint32_t flags = 0);
  int close_epoll(int epfd);

  int ctl(int epfd, int op, int fd, const Event& event);
  int wait(int epfd, Event* events, int capacity, int timeout_ms);

  int notify(int fd, std::uint32_t events = EPOLLSM_EPOLLIN);
  int set_ready(int fd, std::uint32_t mask);
  int clear_ready(int fd, std::uint32_t mask);

  Statistics statistics(int epfd) const;
  void set_scan_hook(std::function<void(int)> hook);

 private:
  std::unique_ptr<Impl> impl_;
};

class Epoll {
 public:
  explicit Epoll(EpollNetwork& network, std::uint32_t flags = 0);
  ~Epoll();

  Epoll(const Epoll&) = delete;
  Epoll& operator=(const Epoll&) = delete;

  int fd() const noexcept { return fd_; }
  bool valid() const noexcept { return fd_ >= 0; }

  int add(int fd, Event event);
  int modify(int fd, Event event);
  int remove(int fd);
  int wait(Event* events, int capacity, int timeout_ms);
  int notify(int fd, std::uint32_t events = EPOLLSM_EPOLLIN);
  Statistics statistics() const;

 private:
  EpollNetwork& network_;
  int fd_;
  bool closed_;
};

}  // namespace epollsm
