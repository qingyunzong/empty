#pragma once

#include <cstdint>
#include <functional>

namespace frer {

struct RecoveryCounters;

/// Configuration of the Latent Error Detection function (7.4.4) and its
/// managed objects (10.4.1.12). Time is expressed in deterministic ticks
/// (the platform maps ticks to milliseconds, e.g. one tick == 1 ms or the
/// scheduler granularity); packet counters are cumulative totals read from
/// the associated sequence recovery instance.
struct LatentErrorConfig {
    /// Enable the LatentErrorTest procedure.
    bool enabled = true;

    /// frerSeqRcvyLatentErrorPaths: number n of member paths expected to
    /// ingress the compound-stream recovery instance (typical range 2..4).
    /// In healthy operation n-1 replicas are discarded for every one
    /// frame passed.
    uint32_t paths = 2;

    /// frerSeqRcvyLatentErrorPeriod: cadence of LatentErrorTest, in ticks.
    uint64_t testPeriodTicks = 10;

    /// frerSeqRcvyLatentResetPeriod: cadence of the baseline (reset)
    /// sampling that re-anchors CurBaseDifference, in ticks.
    uint64_t baselinePeriodTicks = 100;

    /// frerSeqRcvyLatentErrorDifference: allowed absolute slack (in packet
    /// units) between the current balance metric and the baseline before a
    /// violation is counted. The test fires when deviation is strictly
    /// greater than this value.
    int64_t differenceThreshold = 100;

    /// Persistence/debounce: number of consecutive violating test
    /// evaluations required before SIGNAL_LATENT_ERROR is latched. Setting
    /// this so the span covers one LatentResetPeriod implements the
    /// "exceeds threshold and persists for the reset period" requirement.
    uint32_t requiredConsecutiveTests = 1;
};

/// Snapshot of the detector state and the values used by the test.
struct LatentErrorStatus {
    /// Latched redundancy-failure alarm (SIGNAL_LATENT_ERROR). It stays
    /// active until @ref LatentErrorDetector::resetLatentError is called.
    bool alarmActive = false;

    uint64_t passed = 0;
    uint64_t discarded = 0;

    /// passed * (paths - 1).
    int64_t expectedDiscarded = 0;

    /// Current balance metric CurDifference = passed*(n-1) - discarded.
    int64_t currentDifference = 0;

    /// Baseline balance CurBaseDifference sampled at the last baseline
    /// (LatentResetPeriod) event / explicit refresh.
    int64_t CurBaseDifference = 0;

    /// |currentDifference - CurBaseDifference|.
    int64_t deviation = 0;

    uint32_t consecutiveViolations = 0;
    uint64_t testCount = 0;
    uint64_t baselineRefreshCount = 0;
    /// frerCpsSeqRcvyLatentErrorResets.
    uint64_t latentErrorResets = 0;
};

/// Event returned by tick/evaluate calls for deterministic event loops.
enum class LatentEvent : uint8_t {
    Idle = 0,
    TestNormal,
    TestViolation,
    AlarmRaised,
    BaselineRefreshed,
};

const char* toString(LatentEvent event);

/// Callback invoked once on the rising edge of the latched alarm.
using LatentAlarmCallback = std::function<void(const LatentErrorStatus&)>;

/// IEEE 802.1CB-2017 Latent Error Detection function (7.4.4).
///
/// Model (matching the standard managed objects and the reference
/// implementation of the 7.4.4 procedures):
/// @code
///   M(P,D) = P * (LatentErrorPaths - 1) - D
///   baseline job (every LatentResetPeriod): CurBaseDifference = M(P,D)
///   test job     (every LatentErrorPeriod):
///       deviation = |M(P,D) - CurBaseDifference|
///       if (deviation > LatentErrorDifference) count violation;
///       after requiredConsecutiveTests consecutive violations:
///           raise SIGNAL_LATENT_ERROR (latched)
///       else clear the consecutive-violation count
///   LatentErrorReset: clear the alarm, re-anchor the baseline,
///                     increment frerCpsSeqRcvyLatentErrorResets
/// @endcode
///
/// For a healthy dual-path (n=2) stream every passed frame has one
/// duplicate discarded, so M = P - D stays near its baseline. A silent
/// cut of one member path stops the duplicate flow: D stops growing while
/// P keeps growing, M drifts and the alarm is raised after the configured
/// persistence.
class LatentErrorDetector {
public:
    explicit LatentErrorDetector(LatentErrorConfig config = {});

    void setConfig(const LatentErrorConfig& config);
    const LatentErrorConfig& config() const;

    /// Push the latest cumulative recovery counters (the forwarding plane
    /// samples frerCpsSeqRcvyPassedPackets / DiscardedPackets).
    void updateCounters(uint64_t passed, uint64_t discarded);

    /// Convenience overload wiring a @ref RecoveryCounters snapshot.
    void observe(const RecoveryCounters& counters);

    /// Advance the deterministic clock by one tick, running any scheduled
    /// test/baseline jobs whose period has elapsed.
    LatentEvent tick();

    /// Advance by @p ticks ticks (jobs fire in tick order).
    LatentEvent tick(uint64_t ticks);

    /// Run the LatentErrorTest procedure (7.4.4.4) immediately.
    LatentEvent runLatentErrorTest();

    /// Run the baseline sampling job: re-anchor CurBaseDifference to the
    /// current balance metric (the periodic LatentResetPeriod function).
    void refreshBaseline();

    /// Run the LatentErrorReset procedure (7.4.4.5): clear the latched
    /// alarm and violation counter, re-anchor the baseline and count the
    /// reset.
    void resetLatentError();

    bool alarmActive() const;
    const LatentErrorStatus& status() const;

    /// Register the alarm rising-edge callback (may be empty).
    void setAlarmCallback(LatentAlarmCallback callback);

    /// Compute M(P,D) = P*(paths-1) - D.
    int64_t differenceMetric(uint64_t passed, uint64_t discarded) const;

private:
    LatentEvent evaluateTest();
    void raiseAlarm();

    LatentErrorConfig config_;
    LatentErrorStatus status_;
    uint64_t clockTicks_ = 0;
    uint64_t testAccumulator_ = 0;
    uint64_t baselineAccumulator_ = 0;
    LatentAlarmCallback alarmCallback_;
};

} // namespace frer
