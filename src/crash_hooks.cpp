#include "lve/crash_hooks.hpp"

namespace lve {

CrashHooks& CrashHooks::instance() {
  static CrashHooks hooks;
  return hooks;
}

void CrashHooks::set_hook(Hook hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  hook_ = std::move(hook);
}

void CrashHooks::clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  hook_ = {};
  count_.store(0, std::memory_order_relaxed);
}

void CrashHooks::point(std::string_view phase) {
  const std::uint64_t index = count_.fetch_add(1, std::memory_order_relaxed);
  Hook hook;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    hook = hook_;
  }
  if (hook) {
    hook(phase, index);
  }
}

std::uint64_t CrashHooks::count() const {
  return count_.load(std::memory_order_relaxed);
}

}  // namespace lve
