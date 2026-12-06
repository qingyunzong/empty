#include "vmig/engine.hpp"

#include "vmig/workload.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace vmig {

namespace {

using SteadyClock = std::chrono::steady_clock;

} // namespace

MigrationEngine::MigrationEngine(MigrationConfig config)
    : config_(std::move(config)),
      source_(config_.page_count, config_.page_size),
      target_(config_.page_count, config_.page_size),
      dirty_bitmap_(config_.page_count),
      throttle_(config_.throttle_page_delays),
      controller_(config_.throttle_page_delays),
      limiter_(config_.initial_bandwidth_bytes_per_second),
      link_rate_(config_.ema_alpha),
      dirty_rate_(config_.ema_alpha),
      phase_(Phase::Idle),
      switch_requested_(false),
      cancel_requested_(false) {
    if (config_.page_count == 0U) {
        throw std::invalid_argument("MigrationConfig.page_count must be non-zero");
    }
    if (config_.page_size == 0U) {
        throw std::invalid_argument("MigrationConfig.page_size must be non-zero");
    }
}

MigrationEngine::~MigrationEngine() = default;

const char* phaseName(Phase phase) {
    switch (phase) {
    case Phase::Idle: return "Idle";
    case Phase::InitialCopy: return "InitialCopy";
    case Phase::PreCopyRound: return "PreCopyRound";
    case Phase::StopAndCopy: return "StopAndCopy";
    case Phase::PostCopy: return "PostCopy";
    case Phase::Completed: return "Completed";
    case Phase::Failed: return "Failed";
    case Phase::Cancelled: return "Cancelled";
    }
    return "Unknown";
}

void MigrationEngine::transmitFrame(const PageFrame& frame) {
    const std::size_t wire_bytes = frame.payloadBytes() + 16U;
    limiter_.waitForBytes(wire_bytes);
    target_.applyFrame(frame);

    counters_.pages_transmitted.fetch_add(1U, std::memory_order_relaxed);
    counters_.logical_bytes.fetch_add(frame.payloadBytes(), std::memory_order_relaxed);
    if (frame.zero_page) {
        counters_.zero_pages_compressed.fetch_add(1U, std::memory_order_relaxed);
    }
}

double MigrationEngine::currentBandwidth() const {
    if (link_rate_.hasSample() && link_rate_.rateBytesPerSecond() > 0.0) {
        return link_rate_.rateBytesPerSecond();
    }
    return config_.initial_bandwidth_bytes_per_second;
}

void MigrationEngine::recordThrottleLevel(int level) {
    throttle_history_.push_back(level);
    int previous_max = counters_.max_throttle_level.load(std::memory_order_relaxed);
    if (level > previous_max) {
        counters_.max_throttle_level.store(level, std::memory_order_relaxed);
    }
}

void MigrationEngine::mergeSchedulerStats(MigrationStats& stats) const {
    if (postcopy_scheduler_ == nullptr) {
        return;
    }
    const PostCopySchedulerStats scheduler_stats = postcopy_scheduler_->stats();
    stats.postcopy_high_requests = scheduler_stats.high_requests;
    stats.postcopy_duplicate_requests = scheduler_stats.duplicate_fault_requests;
    stats.postcopy_high_pages = scheduler_stats.high_pages_served;
    stats.postcopy_background_pages = scheduler_stats.background_pages_served;
    stats.postcopy_late_background_discarded = scheduler_stats.late_background_discarded;
    stats.postcopy_fault_timeouts = scheduler_stats.fault_timeouts;
}

MigrationResult MigrationEngine::buildResult(
    Phase phase,
    bool ok,
    std::string error,
    SteadyClock::time_point started,
    const VerificationReport* verification) const {
    MigrationResult result;
    result.ok = ok;
    result.phase = phase;
    result.error = std::move(error);
    result.verification = verification != nullptr ? *verification : VerificationReport{};

    MigrationStats& stats = result.stats;
    stats.final_phase = phase;
    stats.initial_pages_sent = counters_.initial_pages.load(std::memory_order_relaxed);
    stats.initial_zero_pages = counters_.initial_zero_pages.load(std::memory_order_relaxed);
    stats.precopy_rounds = counters_.rounds.load(std::memory_order_relaxed);
    stats.dirty_snapshots = counters_.dirty_snapshots.load(std::memory_order_relaxed);
    stats.dirty_pages_observed =
        counters_.dirty_pages_observed.load(std::memory_order_relaxed);
    stats.pages_transmitted = counters_.pages_transmitted.load(std::memory_order_relaxed);
    stats.zero_pages_compressed =
        counters_.zero_pages_compressed.load(std::memory_order_relaxed);
    stats.logical_bytes_transmitted =
        counters_.logical_bytes.load(std::memory_order_relaxed);
    stats.stop_copy_pages = counters_.stop_copy_pages.load(std::memory_order_relaxed);
    stats.switch_flush_pages =
        counters_.switch_flush_pages.load(std::memory_order_relaxed);
    stats.auto_converge_triggered = controller_.triggered();
    stats.throttle_step_events =
        counters_.throttle_step_events.load(std::memory_order_relaxed);
    stats.max_throttle_level =
        counters_.max_throttle_level.load(std::memory_order_relaxed);
    stats.throttle_level_history = throttle_history_;
    stats.measured_link_bytes_per_second = link_rate_.rateBytesPerSecond();
    stats.measured_dirty_bytes_per_second = dirty_rate_.rateBytesPerSecond();
    stats.estimated_final_downtime = last_estimated_downtime_;
    stats.elapsed = SteadyClock::now() - started;

    mergeSchedulerStats(stats);
    return result;
}

MigrationResult MigrationEngine::switchToPostCopy(
    ConcurrentGuestWriter* writer,
    SteadyClock::time_point started) {
    phase_.store(Phase::PostCopy, std::memory_order_release);

    // At the protocol transition the source vCPUs are quiesced. The optional
    // workload simulator participates through the same stop/join path.
    if (writer != nullptr) {
        writer->stop();
    }

    const std::vector<PageId> flush_pages = dirty_bitmap_.snapshotAndClear();
    for (PageId page : flush_pages) {
        PageFrame frame;
        source_.readFrame(page, frame);
        transmitFrame(frame);
        counters_.switch_flush_pages.fetch_add(1U, std::memory_order_relaxed);
    }

    return buildResult(Phase::PostCopy, true, "switched to Post-Copy", started);
}

MigrationResult MigrationEngine::finishStopAndCopy(
    std::vector<PageId> pending_pages,
    ConcurrentGuestWriter* writer,
    SteadyClock::time_point started) {
    phase_.store(Phase::StopAndCopy, std::memory_order_release);

    if (writer != nullptr) {
        writer->stop();
    }

    std::vector<PageId> final_dirty = dirty_bitmap_.snapshotAndClear();
    std::vector<PageId> final_pages;
    final_pages.reserve(pending_pages.size() + final_dirty.size());
    std::merge(pending_pages.begin(), pending_pages.end(),
               final_dirty.begin(), final_dirty.end(),
               std::back_inserter(final_pages));
    final_pages.erase(std::unique(final_pages.begin(), final_pages.end()),
                      final_pages.end());

    for (PageId page : final_pages) {
        PageFrame frame;
        source_.readFrame(page, frame);
        transmitFrame(frame);
        counters_.stop_copy_pages.fetch_add(1U, std::memory_order_relaxed);
    }

    const VerificationReport report = verifyAllPages(source_, target_.memory());
    const Phase final_phase = report.ok ? Phase::Completed : Phase::Failed;
    phase_.store(final_phase, std::memory_order_release);

    return buildResult(final_phase, report.ok,
                       report.ok ? std::string{}
                                 : "SHA-256 per-page verification failed",
                       started, &report);
}

MigrationResult MigrationEngine::runPreCopy(ConcurrentGuestWriter* writer) {
    switch_requested_.store(false, std::memory_order_release);
    cancel_requested_.store(false, std::memory_order_release);
    throttle_.setLevel(0);
    throttle_history_.clear();
    last_estimated_downtime_ = std::chrono::nanoseconds::zero();
    link_rate_.reset(config_.ema_alpha);
    dirty_rate_.reset(config_.ema_alpha);

    const SteadyClock::time_point started = SteadyClock::now();
    SteadyClock::time_point last_dirty_sample = started;

    phase_.store(Phase::InitialCopy, std::memory_order_release);

    std::size_t initial_wire_bytes = 0;
    const SteadyClock::time_point initial_start = SteadyClock::now();
    for (PageId page = 0; static_cast<std::size_t>(page) < config_.page_count; ++page) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
            phase_.store(Phase::Cancelled, std::memory_order_release);
            return buildResult(Phase::Cancelled, false, "migration cancelled", started);
        }

        const bool hook_reached =
            config_.switch_after_initial_pages != 0U &&
            counters_.initial_pages.load(std::memory_order_relaxed) >=
                config_.switch_after_initial_pages;
        if (switch_requested_.load(std::memory_order_acquire) || hook_reached) {
            return switchToPostCopy(writer, started);
        }

        PageFrame frame;
        source_.readFrame(page, frame);
        transmitFrame(frame);
        initial_wire_bytes += frame.payloadBytes() + 16U;
        counters_.initial_pages.fetch_add(1U, std::memory_order_relaxed);
        if (frame.zero_page) {
            counters_.initial_zero_pages.fetch_add(1U, std::memory_order_relaxed);
        }
    }

    link_rate_.addSample(initial_wire_bytes, SteadyClock::now() - initial_start);

    if (switch_requested_.load(std::memory_order_acquire) ||
        (config_.switch_after_initial_pages != 0U &&
         counters_.initial_pages.load(std::memory_order_relaxed) >=
             config_.switch_after_initial_pages)) {
        return switchToPostCopy(writer, started);
    }

    for (std::size_t round = 0; round < config_.max_precopy_rounds; ++round) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
            phase_.store(Phase::Cancelled, std::memory_order_release);
            return buildResult(Phase::Cancelled, false, "migration cancelled", started);
        }
        if (switch_requested_.load(std::memory_order_acquire)) {
            return switchToPostCopy(writer, started);
        }

        phase_.store(Phase::PreCopyRound, std::memory_order_release);
        const SteadyClock::time_point snapshot_time = SteadyClock::now();
        std::vector<PageId> dirty_pages = dirty_bitmap_.snapshotAndClear();
        counters_.dirty_snapshots.fetch_add(1U, std::memory_order_relaxed);
        counters_.rounds.fetch_add(1U, std::memory_order_relaxed);
        counters_.dirty_pages_observed.fetch_add(
            dirty_pages.size(), std::memory_order_relaxed);

        const SteadyClock::time_point now = SteadyClock::now();
        dirty_rate_.addSample(
            dirty_pages.size() * config_.page_size, now - last_dirty_sample);
        last_dirty_sample = now;
        (void)snapshot_time;

        const double bandwidth = currentBandwidth();
        const std::size_t dirty_bytes = dirty_pages.size() * config_.page_size;
        const auto estimated_downtime = DowntimeEstimator::estimate(
            dirty_bytes, bandwidth, config_.stop_copy_overhead);
        last_estimated_downtime_ = estimated_downtime;

        if (DowntimeEstimator::withinBudget(
                dirty_bytes, bandwidth, config_.stop_copy_overhead,
                config_.max_downtime)) {
            return finishStopAndCopy(std::move(dirty_pages), writer, started);
        }

        if (config_.auto_converge) {
            const ThrottleDecision decision = controller_.evaluate(
                dirty_rate_.rateBytesPerSecond(), bandwidth,
                estimated_downtime, config_.max_downtime);
            throttle_.setLevel(decision.level);
            recordThrottleLevel(decision.level);
            if (decision.stepped_up) {
                counters_.throttle_step_events.fetch_add(1U, std::memory_order_relaxed);
            }
        } else {
            throttle_.setLevel(0);
        }

        const SteadyClock::time_point round_start = SteadyClock::now();
        std::size_t round_wire_bytes = 0;
        bool switch_during_round = false;
        for (PageId page : dirty_pages) {
            if (cancel_requested_.load(std::memory_order_acquire)) {
                phase_.store(Phase::Cancelled, std::memory_order_release);
                return buildResult(Phase::Cancelled, false, "migration cancelled", started);
            }
            if (switch_requested_.load(std::memory_order_acquire)) {
                switch_during_round = true;
                break;
            }

            PageFrame frame;
            source_.readFrame(page, frame);
            transmitFrame(frame);
            round_wire_bytes += frame.payloadBytes() + 16U;
        }
        link_rate_.addSample(round_wire_bytes, SteadyClock::now() - round_start);

        if (switch_during_round ||
            switch_requested_.load(std::memory_order_acquire)) {
            return switchToPostCopy(writer, started);
        }
    }

    phase_.store(Phase::Failed, std::memory_order_release);
    return buildResult(Phase::Failed, false,
                       "Pre-Copy did not converge before max_precopy_rounds",
                       started);
}

PostCopyScheduler& MigrationEngine::startPostCopy(
    std::chrono::milliseconds fault_timeout) {
    if (!postcopy_scheduler_) {
        const auto timeout = fault_timeout.count() > 0
            ? fault_timeout
            : config_.fault_timeout;
        postcopy_scheduler_ =
            std::make_unique<PostCopyScheduler>(
                source_, target_, timeout, config_.postcopy_page_delay);
    }
    postcopy_started_ = SteadyClock::now();
    phase_.store(Phase::PostCopy, std::memory_order_release);
    postcopy_scheduler_->start();
    return *postcopy_scheduler_;
}

MigrationResult MigrationEngine::completePostCopy() {
    if (!postcopy_scheduler_) {
        phase_.store(Phase::Failed, std::memory_order_release);
        return buildResult(Phase::Failed, false,
                           "Post-Copy scheduler was not started",
                           SteadyClock::now());
    }

    const bool drained = postcopy_scheduler_->waitForCompletion(
        config_.postcopy_completion_timeout);
    postcopy_scheduler_->stop();

    const VerificationReport report = verifyAllPages(source_, target_.memory());
    const bool ok = drained && report.ok;
    const Phase final_phase = ok ? Phase::Completed : Phase::Failed;
    phase_.store(final_phase, std::memory_order_release);

    return buildResult(final_phase, ok,
                       !drained ? std::string{"Post-Copy drain timed out"}
                               : (report.ok ? std::string{}
                                           : "SHA-256 per-page verification failed"),
                       postcopy_started_, &report);
}

MigrationResult MigrationEngine::runPostCopy() {
    startPostCopy();
    return completePostCopy();
}

} // namespace vmig
