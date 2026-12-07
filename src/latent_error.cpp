#include "frer/latent_error.hpp"

#include <cstdlib>

#include "frer/recovery.hpp"

namespace frer {

const char* toString(LatentEvent event) {
    switch (event) {
    case LatentEvent::Idle:
        return "idle";
    case LatentEvent::TestNormal:
        return "test-normal";
    case LatentEvent::TestViolation:
        return "test-violation";
    case LatentEvent::AlarmRaised:
        return "alarm-raised";
    case LatentEvent::BaselineRefreshed:
        return "baseline-refreshed";
    }
    return "unknown";
}

LatentErrorDetector::LatentErrorDetector(LatentErrorConfig config)
    : config_(config) {
    if (config_.paths < 2U) {
        config_.paths = 2U;
    }
    if (config_.requiredConsecutiveTests == 0U) {
        config_.requiredConsecutiveTests = 1U;
    }
}

void LatentErrorDetector::setConfig(const LatentErrorConfig& config) {
    config_ = config;
    if (config_.paths < 2U) {
        config_.paths = 2U;
    }
    if (config_.requiredConsecutiveTests == 0U) {
        config_.requiredConsecutiveTests = 1U;
    }
}

const LatentErrorConfig& LatentErrorDetector::config() const {
    return config_;
}

int64_t LatentErrorDetector::differenceMetric(uint64_t passed,
                                               uint64_t discarded) const {
    const int64_t expectedPerPass = static_cast<int64_t>(config_.paths - 1U);
    return static_cast<int64_t>(passed) * expectedPerPass -
           static_cast<int64_t>(discarded);
}

void LatentErrorDetector::updateCounters(uint64_t passed, uint64_t discarded) {
    status_.passed = passed;
    status_.discarded = discarded;
    status_.expectedDiscarded =
        static_cast<int64_t>(passed) * static_cast<int64_t>(config_.paths - 1U);
    status_.currentDifference = differenceMetric(passed, discarded);
}

void LatentErrorDetector::observe(const RecoveryCounters& counters) {
    updateCounters(counters.passed, counters.discardedPackets());
}

void LatentErrorDetector::refreshBaseline() {
    // Baseline sampling at frerSeqRcvyLatentResetPeriod: anchor
    // CurBaseDifference to the current balance.
    status_.CurBaseDifference = status_.currentDifference;
    ++status_.baselineRefreshCount;
}

void LatentErrorDetector::raiseAlarm() {
    status_.alarmActive = true;
    if (alarmCallback_) {
        alarmCallback_(status_);
    }
}

LatentEvent LatentErrorDetector::evaluateTest() {
    if (!config_.enabled) {
        return LatentEvent::Idle;
    }

    const int64_t deviation =
        std::llabs(status_.currentDifference - status_.CurBaseDifference);
    status_.deviation = deviation;
    ++status_.testCount;

    if (deviation > config_.differenceThreshold) {
        ++status_.consecutiveViolations;
        if (!status_.alarmActive &&
            status_.consecutiveViolations >= config_.requiredConsecutiveTests) {
            raiseAlarm();
            return LatentEvent::AlarmRaised;
        }
        return LatentEvent::TestViolation;
    }

    status_.consecutiveViolations = 0;
    return LatentEvent::TestNormal;
}

LatentEvent LatentErrorDetector::runLatentErrorTest() {
    return evaluateTest();
}

void LatentErrorDetector::resetLatentError() {
    // LatentErrorReset: clear the latched SIGNAL_LATENT_ERROR, drop the
    // violation debounce state, re-anchor the baseline to the present
    // counters and count the reset (frerCpsSeqRcvyLatentErrorResets).
    status_.alarmActive = false;
    status_.consecutiveViolations = 0;
    status_.deviation = 0;
    status_.CurBaseDifference = status_.currentDifference;
    ++status_.latentErrorResets;
}

bool LatentErrorDetector::alarmActive() const {
    return status_.alarmActive;
}

const LatentErrorStatus& LatentErrorDetector::status() const {
    return status_;
}

void LatentErrorDetector::setAlarmCallback(LatentAlarmCallback callback) {
    alarmCallback_ = std::move(callback);
}

LatentEvent LatentErrorDetector::tick() {
    ++clockTicks_;
    LatentEvent lastEvent = LatentEvent::Idle;

    if (config_.testPeriodTicks != 0) {
        ++testAccumulator_;
        if (testAccumulator_ >= config_.testPeriodTicks) {
            testAccumulator_ = 0;
            lastEvent = evaluateTest();
        }
    }

    if (config_.baselinePeriodTicks != 0) {
        ++baselineAccumulator_;
        if (baselineAccumulator_ >= config_.baselinePeriodTicks) {
            baselineAccumulator_ = 0;
            refreshBaseline();
            if (lastEvent == LatentEvent::Idle) {
                lastEvent = LatentEvent::BaselineRefreshed;
            }
        }
    }

    return lastEvent;
}

LatentEvent LatentErrorDetector::tick(uint64_t ticks) {
    LatentEvent lastEvent = LatentEvent::Idle;
    for (uint64_t i = 0; i < ticks; ++i) {
        lastEvent = tick();
    }
    return lastEvent;
}

} // namespace frer
