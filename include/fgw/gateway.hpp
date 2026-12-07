#pragma once

#include "fgw/scheduler.hpp"

#include <map>
#include <memory>
#include <string>
#include <utility>

namespace fgw {

// Thin multi-function registry for an embedded function gateway: each function
// owns an independent FunctionScheduler with its own state machines, queue and
// clock (driven jointly by the adapter/DES driver).
class Gateway {
public:
    explicit Gateway(Config default_config = Config{})
        : default_config_(std::move(default_config)) {}

    FunctionScheduler& function(const std::string& name) {
        return function(name, default_config_);
    }

    FunctionScheduler& function(const std::string& name, const Config& config) {
        auto found = functions_.find(name);
        if (found != functions_.end()) {
            return *found->second;
        }
        auto scheduler = std::make_unique<FunctionScheduler>(config);
        FunctionScheduler* raw = scheduler.get();
        functions_.emplace(name, std::move(scheduler));
        return *raw;
    }

    FunctionScheduler* find(const std::string& name) {
        auto found = functions_.find(name);
        return found == functions_.end() ? nullptr : found->second.get();
    }

    const FunctionScheduler* find(const std::string& name) const {
        auto found = functions_.find(name);
        return found == functions_.end() ? nullptr : found->second.get();
    }

    std::size_t size() const { return functions_.size(); }

    // Advance every function scheduler to the same virtual timestamp.
    void advanceTo(Time target_time) {
        for (auto& entry : functions_) {
            entry.second->advanceTo(target_time);
        }
    }

private:
    Config default_config_;
    std::map<std::string, std::unique_ptr<FunctionScheduler>> functions_;
};

} // namespace fgw
