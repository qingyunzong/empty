#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string_view>

namespace lve {

class CrashHooks {
public:
  using Hook = std::function<void(std::string_view phase, std::uint64_t index)>;

  static CrashHooks& instance();

  void set_hook(Hook hook);
  void clear();
  void point(std::string_view phase);
  std::uint64_t count() const;

private:
  CrashHooks() = default;

  mutable std::mutex mutex_;
  Hook hook_;
  std::atomic<std::uint64_t> count_{0};
};

}  // namespace lve

#define LVE_CRASH_POINT(phase) ::lve::CrashHooks::instance().point(phase)
