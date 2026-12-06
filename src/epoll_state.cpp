#include "epoll_state/epoll_state.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

namespace epollsm {
namespace {

constexpr std::uint32_t kEventBits =
    EPOLLSM_EPOLLIN | EPOLLSM_EPOLLPRI | EPOLLSM_EPOLLOUT |
    EPOLLSM_EPOLLERR | EPOLLSM_EPOLLHUP | EPOLLSM_EPOLLNVAL |
    EPOLLSM_EPOLLRDNORM | EPOLLSM_EPOLLRDBAND | EPOLLSM_EPOLLWRNORM |
    EPOLLSM_EPOLLWRBAND | EPOLLSM_EPOLLMSG | EPOLLSM_EPOLLRDHUP;

constexpr std::uint32_t kControlBits =
    EPOLLSM_EPOLLEXCLUSIVE | EPOLLSM_EPOLLWAKEUP |
    EPOLLSM_EPOLLONESHOT | EPOLLSM_EPOLLET;

constexpr std::uint32_t kValidMask = kEventBits | kControlBits;
constexpr std::uint32_t kCreateFlags = 0x00080000U;
constexpr int kHandleBase = 1'000'000;

struct Entry {
  int ep_id = 0;
  int fd = -1;
  std::uint32_t wanted = 0;
  std::uint64_t data = 0;
  bool armed = true;
  bool edge = false;
  bool oneshot = false;
  bool exclusive = false;
  bool removed = false;
  bool in_ready = false;
  bool in_overflow = false;
  bool in_scan = false;
};

using EntryPtr = std::shared_ptr<Entry>;

struct SourceState {
  std::uint32_t ready = 0;
  std::uint64_t revision = 0;
  std::list<EntryPtr> interests;
};

struct EpollState {
  int id = 0;
  std::uint32_t flags = 0;
  std::map<int, EntryPtr> entries;
  std::list<EntryPtr> rdllist;
  std::list<EntryPtr> ovflist;
  std::condition_variable cv;
  bool scanning = false;
  bool closed = false;
  std::uint64_t wait_count = 0;
  std::uint64_t returned_events = 0;
  std::uint64_t overflow_enqueued = 0;
  std::uint64_t overflow_merged = 0;
};

bool ReadyMatches(const SourceState& source, const Entry& entry) {
  const std::uint32_t wanted = entry.wanted & kEventBits;
  std::uint32_t reported = source.ready & wanted;
  reported |= source.ready & (EPOLLSM_EPOLLERR | EPOLLSM_EPOLLHUP);
  return reported != 0;
}

std::uint32_t ReportedEvents(const SourceState& source, const Entry& entry) {
  const std::uint32_t wanted = entry.wanted & kEventBits;
  std::uint32_t reported = source.ready & wanted;
  reported |= source.ready & (EPOLLSM_EPOLLERR | EPOLLSM_EPOLLHUP);
  return reported;
}

}  // namespace

struct EpollNetwork::Impl {
  mutable std::mutex mutex;
  std::map<int, std::unique_ptr<EpollState>> epolls;
  std::map<int, SourceState> sources;
  int next_handle = kHandleBase;
  std::uint64_t notify_count = 0;
  std::function<void(int)> scan_hook;
};

EpollNetwork::EpollNetwork() : impl_(std::make_unique<Impl>()) {}

EpollNetwork::~EpollNetwork() = default;

int EpollNetwork::create_epoll(std::uint32_t flags) {
  if ((flags & ~kCreateFlags) != 0) {
    return -EPOLLSM_EINVAL;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const int epfd = impl_->next_handle++;
  auto state = std::make_unique<EpollState>();
  state->id = epfd;
  state->flags = flags;
  impl_->epolls.emplace(epfd, std::move(state));
  impl_->sources.emplace(epfd, SourceState{});
  return epfd;
}

int EpollNetwork::close_epoll(int epfd) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto ep_it = impl_->epolls.find(epfd);
  if (ep_it == impl_->epolls.end()) {
    return EPOLLSM_EBADF;
  }
  EpollState& ep = *ep_it->second;
  ep.closed = true;
  for (const auto& [fd, entry] : ep.entries) {
    entry->removed = true;
    auto source_it = impl_->sources.find(fd);
    if (source_it != impl_->sources.end()) {
      source_it->second.interests.remove(entry);
    }
  }
  ep.rdllist.clear();
  ep.ovflist.clear();
  ep.entries.clear();
  ep.cv.notify_all();
  impl_->sources.erase(epfd);
  impl_->epolls.erase(ep_it);
  return EPOLLSM_OK;
}

void EpollNetwork::set_scan_hook(std::function<void(int)> hook) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->scan_hook = std::move(hook);
}

Statistics EpollNetwork::statistics(int epfd) const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  Statistics result;
  result.notify_count = impl_->notify_count;
  const auto it = impl_->epolls.find(epfd);
  if (it == impl_->epolls.end()) {
    return result;
  }
  const EpollState& ep = *it->second;
  result.wait_count = ep.wait_count;
  result.returned_events = ep.returned_events;
  result.overflow_enqueued = ep.overflow_enqueued;
  result.overflow_merged = ep.overflow_merged;
  result.ready_list_size = ep.rdllist.size();
  result.overflow_list_size = ep.ovflist.size();
  result.scan_active = ep.scanning;
  return result;
}

namespace {

EpollState* FindEpollLocked(EpollNetwork::Impl& impl, int epfd) {
  const auto it = impl.epolls.find(epfd);
  return it == impl.epolls.end() ? nullptr : it->second.get();
}

bool IsEpollHandleLocked(EpollNetwork::Impl& impl, int fd) {
  return impl.epolls.find(fd) != impl.epolls.end();
}

int CheckCycleLocked(EpollNetwork::Impl& impl, int parent, int target) {
  if (target == parent) {
    return EPOLLSM_ELOOP;
  }

  std::unordered_set<int> visited;
  std::vector<int> pending;
  pending.push_back(target);
  visited.insert(target);

  for (std::size_t index = 0; index < pending.size(); ++index) {
    const int node = pending[index];
    EpollState* ep = FindEpollLocked(impl, node);
    if (ep == nullptr) {
      continue;
    }
    for (const auto& [fd, entry] : ep->entries) {
      if (!IsEpollHandleLocked(impl, fd)) {
        continue;
      }
      if (fd == parent) {
        return EPOLLSM_ELOOP;
      }
      if (visited.insert(fd).second) {
        pending.push_back(fd);
      }
    }
  }
  return EPOLLSM_OK;
}

int CheckNestingDepthLocked(EpollNetwork::Impl& impl, int parent, int target) {
  if (!IsEpollHandleLocked(impl, target)) {
    return EPOLLSM_OK;
  }

  std::map<int, int> memo;
  const auto longest_path = [&](const auto& self, int node) -> int {
    const auto cached = memo.find(node);
    if (cached != memo.end()) {
      return cached->second;
    }

    int longest = 0;
    EpollState* ep = FindEpollLocked(impl, node);
    if (ep != nullptr) {
      for (const auto& [fd, entry] : ep->entries) {
        if (IsEpollHandleLocked(impl, fd)) {
          longest = std::max(longest, 1 + self(self, fd));
        }
      }
      if (node == parent) {
        longest = std::max(longest, 1 + self(self, target));
      }
    }
    memo.emplace(node, longest);
    return longest;
  };

  int maximum_depth = 0;
  for (const auto& [epfd, ep] : impl.epolls) {
    maximum_depth = std::max(maximum_depth, longest_path(longest_path, epfd));
  }
  return maximum_depth > EPOLLSM_MAX_NESTING_DEPTH ? EPOLLSM_EINVAL
                                                  : EPOLLSM_OK;
}

int CheckTopologyForAddLocked(EpollNetwork::Impl& impl, int parent,
                               int target) {
  const int cycle = CheckCycleLocked(impl, parent, target);
  if (cycle != EPOLLSM_OK) {
    return cycle;
  }
  return CheckNestingDepthLocked(impl, parent, target);
}

void LinkReadyLocked(const EntryPtr& entry, EpollState& ep) {
  if (entry->removed || entry->in_ready) {
    return;
  }
  ep.rdllist.push_back(entry);
  entry->in_ready = true;
}

void LinkOverflowLocked(const EntryPtr& entry, EpollState& ep) {
  if (entry->removed || entry->in_overflow) {
    return;
  }
  ep.ovflist.push_back(entry);
  entry->in_overflow = true;
  ++ep.overflow_enqueued;
}

void ScheduleEntryLocked(EpollNetwork::Impl& impl, const EntryPtr& entry,
                        EpollState& ep) {
  if (entry->removed || !entry->armed) {
    return;
  }
  const auto source_it = impl.sources.find(entry->fd);
  if (source_it == impl.sources.end() ||
      !ReadyMatches(source_it->second, *entry)) {
    return;
  }
  if (ep.scanning) {
    LinkOverflowLocked(entry, ep);
  } else {
    LinkReadyLocked(entry, ep);
  }
}

std::vector<int> DispatchSourceLocked(EpollNetwork::Impl& impl,
                                     SourceState& source) {
  std::vector<EntryPtr> ordinary;
  EntryPtr exclusive_owner;

  for (const EntryPtr& entry : source.interests) {
    if (entry->removed || !entry->armed || !ReadyMatches(source, *entry)) {
      continue;
    }
    if (entry->exclusive) {
      if (!exclusive_owner) {
        exclusive_owner = entry;
      }
      continue;
    }
    ordinary.push_back(entry);
  }

  std::vector<EntryPtr> chosen = std::move(ordinary);
  if (exclusive_owner) {
    chosen.push_back(std::move(exclusive_owner));
  }

  std::vector<int> owner_epolls;
  owner_epolls.reserve(chosen.size());
  for (const EntryPtr& entry : chosen) {
    EpollState* ep = FindEpollLocked(impl, entry->ep_id);
    if (ep == nullptr || ep->closed) {
      continue;
    }
    ScheduleEntryLocked(impl, entry, *ep);
    owner_epolls.push_back(entry->ep_id);
    ep->cv.notify_all();
  }
  return owner_epolls;
}

void PropagateReadinessLocked(EpollNetwork::Impl& impl, int root_fd) {
  std::unordered_set<int> visited;
  std::vector<int> pending;
  pending.push_back(root_fd);
  visited.insert(root_fd);

  while (!pending.empty()) {
    const int source_fd = pending.back();
    pending.pop_back();

    SourceState& source = impl.sources[source_fd];
    if (IsEpollHandleLocked(impl, source_fd)) {
      source.ready |= EPOLLSM_EPOLLIN;
    }
    source.revision++;

    const std::vector<int> owners = DispatchSourceLocked(impl, source);
    for (int owner : owners) {
      if (visited.insert(owner).second) {
        pending.push_back(owner);
      }
    }
  }
}

}  // namespace

int EpollNetwork::ctl(int epfd, int op, int fd, const Event& event) {
  if (epfd < 0 || fd < 0) {
    return EPOLLSM_EBADF;
  }
  if (op != EPOLLSM_CTL_ADD && op != EPOLLSM_CTL_MOD &&
      op != EPOLLSM_CTL_DEL) {
    return EPOLLSM_EINVAL;
  }
  if ((event.events & ~kValidMask) != 0) {
    return EPOLLSM_EINVAL;
  }
  if ((event.events & EPOLLSM_EPOLLEXCLUSIVE) != 0 &&
      (event.events & EPOLLSM_EPOLLONESHOT) != 0) {
    return EPOLLSM_EINVAL;
  }

  std::lock_guard<std::mutex> lock(impl_->mutex);
  EpollState* ep = FindEpollLocked(*impl_, epfd);
  if (ep == nullptr || ep->closed) {
    return EPOLLSM_EBADF;
  }

  if (op == EPOLLSM_CTL_ADD) {
    if (ep->entries.find(fd) != ep->entries.end()) {
      return EPOLLSM_EEXIST;
    }

    const bool exclusive = (event.events & EPOLLSM_EPOLLEXCLUSIVE) != 0;
    if (exclusive && IsEpollHandleLocked(*impl_, fd)) {
      return EPOLLSM_EINVAL;
    }

    const int topology = CheckTopologyForAddLocked(*impl_, epfd, fd);
    if (topology != EPOLLSM_OK) {
      return topology;
    }

    auto entry = std::make_shared<Entry>();
    entry->ep_id = epfd;
    entry->fd = fd;
    entry->wanted = event.events;
    entry->data = event.data;
    entry->edge = (event.events & EPOLLSM_EPOLLET) != 0;
    entry->oneshot = (event.events & EPOLLSM_EPOLLONESHOT) != 0;
    entry->exclusive = exclusive;

    ep->entries.emplace(fd, entry);
    SourceState& source = impl_->sources[fd];
    source.interests.push_back(entry);
    ScheduleEntryLocked(*impl_, entry, *ep);
    ep->cv.notify_all();
    return EPOLLSM_OK;
  }

  const auto entry_it = ep->entries.find(fd);
  if (entry_it == ep->entries.end()) {
    return EPOLLSM_ENOENT;
  }
  const EntryPtr entry = entry_it->second;

  if (op == EPOLLSM_CTL_DEL) {
    entry->removed = true;
    ep->rdllist.remove(entry);
    ep->ovflist.remove(entry);
    entry->in_ready = false;
    entry->in_overflow = false;
    const auto source_it = impl_->sources.find(fd);
    if (source_it != impl_->sources.end()) {
      source_it->second.interests.remove(entry);
    }
    ep->entries.erase(entry_it);
    ep->cv.notify_all();
    return EPOLLSM_OK;
  }

  if (entry->exclusive || (event.events & EPOLLSM_EPOLLEXCLUSIVE) != 0) {
    return EPOLLSM_EINVAL;
  }

  entry->wanted = event.events;
  entry->data = event.data;
  entry->edge = (event.events & EPOLLSM_EPOLLET) != 0;
  entry->oneshot = (event.events & EPOLLSM_EPOLLONESHOT) != 0;
  entry->armed = true;
  entry->removed = false;
  ep->rdllist.remove(entry);
  ep->ovflist.remove(entry);
  entry->in_ready = false;
  entry->in_overflow = false;
  ScheduleEntryLocked(*impl_, entry, *ep);
  ep->cv.notify_all();
  return EPOLLSM_OK;
}

int EpollNetwork::notify(int fd, std::uint32_t events) {
  if (fd < 0) {
    return EPOLLSM_EBADF;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  SourceState& source = impl_->sources[fd];
  source.ready |= events & kEventBits;
  ++impl_->notify_count;
  PropagateReadinessLocked(*impl_, fd);
  return EPOLLSM_OK;
}

int EpollNetwork::set_ready(int fd, std::uint32_t mask) {
  if (fd < 0) {
    return EPOLLSM_EBADF;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  SourceState& source = impl_->sources[fd];
  const std::uint32_t previous = source.ready;
  source.ready = mask & kEventBits;
  ++source.revision;
  if ((source.ready & ~previous) != 0) {
    PropagateReadinessLocked(*impl_, fd);
  }
  return EPOLLSM_OK;
}

int EpollNetwork::clear_ready(int fd, std::uint32_t mask) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->sources.find(fd);
  if (it == impl_->sources.end()) {
    return EPOLLSM_ENOENT;
  }
  const std::uint32_t remaining = it->second.ready & ~(mask & kEventBits);
  it->second.ready = remaining;
  ++it->second.revision;
  return EPOLLSM_OK;
}

int EpollNetwork::wait(int epfd, Event* events, int capacity,
                       int timeout_ms) {
  if (events == nullptr || capacity <= 0) {
    return -EPOLLSM_EINVAL;
  }

  std::unique_lock<std::mutex> lock(impl_->mutex);
  EpollState* ep = FindEpollLocked(*impl_, epfd);
  if (ep == nullptr || ep->closed) {
    return -EPOLLSM_EBADF;
  }
  ++ep->wait_count;

  if (ep->rdllist.empty()) {
    const auto ready_predicate = [&]() {
      return ep->closed || !ep->rdllist.empty();
    };
    if (timeout_ms == 0) {
      if (!ready_predicate()) {
        return 0;
      }
    } else if (timeout_ms < 0) {
      ep->cv.wait(lock, ready_predicate);
    } else {
      ep->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                      ready_predicate);
    }
  }

  if (ep->closed) {
    return -EPOLLSM_EBADF;
  }
  if (ep->rdllist.empty()) {
    return 0;
  }

  std::list<EntryPtr> scanlist;
  scanlist.splice(scanlist.end(), ep->rdllist);
  for (const EntryPtr& entry : scanlist) {
    entry->in_ready = false;
    entry->in_scan = true;
  }
  ep->scanning = true;
  const std::function<void(int)> hook = impl_->scan_hook;
  lock.unlock();

  if (hook) {
    hook(epfd);
  }

  int produced = 0;
  auto cursor = scanlist.begin();
  while (cursor != scanlist.end() && produced < capacity) {
    const EntryPtr entry = *cursor;
    ++cursor;

    Event delivered{};
    bool has_event = false;
    {
      std::lock_guard<std::mutex> scan_lock(impl_->mutex);
      if (!entry->removed && !ep->closed) {
        const auto source_it = impl_->sources.find(entry->fd);
        if (source_it != impl_->sources.end() &&
            ReadyMatches(source_it->second, *entry)) {
          delivered.events = ReportedEvents(source_it->second, *entry);
          delivered.data = entry->data;
          has_event = true;
          ++ep->returned_events;

          if (entry->oneshot) {
            entry->armed = false;
          }
          if (!entry->edge && !entry->oneshot && entry->armed) {
            ScheduleEntryLocked(*impl_, entry, *ep);
          }
        }
      }
    }

    if (has_event) {
      events[produced] = delivered;
      ++produced;
    }
  }

  lock.lock();
  if (cursor != scanlist.end()) {
    ep->rdllist.splice(ep->rdllist.begin(), scanlist, cursor,
                       scanlist.end());
  }
  for (const EntryPtr& entry : scanlist) {
    entry->in_scan = false;
  }

  ep->overflow_merged += ep->ovflist.size();
  for (const EntryPtr& entry : ep->ovflist) {
    entry->in_overflow = false;
    entry->in_ready = true;
  }
  ep->rdllist.splice(ep->rdllist.end(), ep->ovflist);

  for (const EntryPtr& entry : ep->rdllist) {
    entry->in_ready = true;
    entry->in_scan = false;
    entry->in_overflow = false;
  }
  ep->scanning = false;
  if (!ep->rdllist.empty()) {
    ep->cv.notify_all();
  }
  lock.unlock();

  return produced;
}

Epoll::Epoll(EpollNetwork& network, std::uint32_t flags)
    : network_(network), fd_(network.create_epoll(flags)), closed_(false) {
  if (fd_ < 0) {
    throw std::runtime_error("epollsm: failed to create epoll instance");
  }
}

Epoll::~Epoll() {
  if (!closed_ && fd_ >= 0) {
    network_.close_epoll(fd_);
  }
}

int Epoll::add(int fd, Event event) {
  return network_.ctl(fd_, EPOLLSM_CTL_ADD, fd, event);
}

int Epoll::modify(int fd, Event event) {
  return network_.ctl(fd_, EPOLLSM_CTL_MOD, fd, event);
}

int Epoll::remove(int fd) {
  return network_.ctl(fd_, EPOLLSM_CTL_DEL, fd, Event{});
}

int Epoll::wait(Event* events, int capacity, int timeout_ms) {
  return network_.wait(fd_, events, capacity, timeout_ms);
}

int Epoll::notify(int fd, std::uint32_t events) {
  return network_.notify(fd, events);
}

Statistics Epoll::statistics() const {
  return network_.statistics(fd_);
}

}  // namespace epollsm
