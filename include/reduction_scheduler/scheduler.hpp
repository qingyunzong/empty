#ifndef REDUCTION_SCHEDULER_SCHEDULER_HPP
#define REDUCTION_SCHEDULER_SCHEDULER_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace reduction_scheduler {

using ActorId = std::uint64_t;
using CoreId = std::size_t;
using Message = std::shared_ptr<void>;

constexpr ActorId kInvalidActor = 0;
constexpr CoreId kInvalidCore = std::numeric_limits<CoreId>::max();

enum class Priority : std::uint8_t {
    MAX = 0,
    HIGH = 1,
    NORMAL = 2,
    LOW = 3,
};

constexpr std::size_t kPriorityCount = 4;

enum class ProcessState : std::uint8_t {
    NEW = 0,
    RUNNABLE = 1,
    RUNNING = 2,
    WAITING = 3,
    EXITED = 4,
};

struct ActorOptions {
    Priority priority = Priority::NORMAL;

    // A non-migratable actor is never stolen or moved by migration balancing.
    bool non_migratable = false;

    // A hard affinity. The actor is only queued on this core.
    std::optional<CoreId> affinity;

    // A soft placement hint. It is used for initial placement and wake-up
    // placement, but does not prevent stealing.
    std::optional<CoreId> preferred_core;

    // Zero means "use SchedulerConfig::reduction_budget".
    std::uint64_t reduction_budget = 0;
};

struct SchedulerConfig {
    // Zero selects std::thread::hardware_concurrency() (or 1 if unavailable).
    std::size_t worker_count = 0;
    std::uint64_t reduction_budget = 4000;

    // NORMAL:LOW service ratio. The default 8:1 is enforced while both
    // priority classes are runnable.
    std::uint64_t normal_weight = 8;
    std::uint64_t low_weight = 1;

    // Migration balancing only moves an actor when the global runnable load
    // spread is greater than this threshold.
    std::size_t migration_threshold = 2;
    std::chrono::microseconds migration_interval{5000};

    // A migrated/stolen actor must execute this many local slices before it
    // becomes stealable again.
    std::uint32_t steal_cooldown_slices = 4;

    std::chrono::microseconds idle_wait{100};

    bool enable_work_stealing = true;
    bool enable_migration_balancing = true;
};

struct ProcessStats {
    ActorId id = kInvalidActor;
    Priority priority = Priority::NORMAL;
    ProcessState state = ProcessState::NEW;
    CoreId last_core = kInvalidCore;

    std::uint64_t reductions = 0;
    std::uint64_t slices = 0;
    std::uint64_t messages_received = 0;
    std::uint64_t messages_sent = 0;

    std::uint64_t wait_count = 0;
    std::uint64_t wait_total_nanoseconds = 0;
    std::uint64_t wait_max_nanoseconds = 0;
    std::uint64_t wait_current_nanoseconds = 0;

    std::uint64_t migrations = 0;
    std::uint64_t steals = 0;
    bool failed = false;
};

struct CoreStats {
    CoreId id = kInvalidCore;
    std::uint64_t runnable = 0;
    std::uint64_t running = 0;
    std::uint64_t slices = 0;
    std::uint64_t reductions = 0;
    std::uint64_t steal_attempts = 0;
    std::uint64_t steal_successes = 0;
    std::uint64_t migrations_in = 0;
    std::uint64_t migrations_out = 0;
    std::uint64_t busy_nanoseconds = 0;
    double utilization = 0.0;
};

struct SchedulerStats {
    std::uint64_t spawned = 0;
    std::uint64_t exited = 0;
    std::uint64_t failed = 0;
    std::uint64_t live = 0;
    std::uint64_t runnable = 0;
    std::uint64_t running = 0;
    std::uint64_t waiting = 0;
    std::uint64_t slices = 0;
    std::uint64_t reductions = 0;
    std::uint64_t messages_sent = 0;
    std::uint64_t steal_attempts = 0;
    std::uint64_t steal_successes = 0;
    std::uint64_t migrations = 0;
    std::uint64_t elapsed_nanoseconds = 0;
    std::vector<CoreStats> cores;
};

struct Process;
class Scheduler;

class ActorContext {
public:
    Scheduler &scheduler() const noexcept;
    ActorId id() const noexcept;
    Priority priority() const noexcept;
    CoreId core() const noexcept;

    std::uint64_t reduction_budget() const noexcept;
    std::uint64_t reductions_used() const noexcept;
    std::uint64_t reductions_remaining() const noexcept;

    // Charges reductions and returns false once the current slice's budget
    // has been exhausted or a higher-priority preemption is pending.
    // A reducible actor loop should use:
    //     while (ctx.consume()) { ...one unit of work... }
    bool consume(std::uint64_t amount = 1) noexcept;
    bool should_yield() const noexcept;
    bool preempted_by_max() const noexcept;
    bool suspend_requested() const noexcept;
    bool finish_requested() const noexcept;

    // A non-blocking mailbox receive. It charges one reduction. Calling it
    // with an empty mailbox does not implicitly suspend the actor; use
    // suspend() if the actor cannot make progress without a message.
    bool try_receive(Message &message);
    bool has_messages() const;

    // Requests suspension after the current actor function returns. The
    // scheduler performs the RUNNING -> WAITING transition atomically with
    // the empty-mailbox check, so a concurrent sender cannot lose a wake-up.
    void suspend() noexcept;

    // Requests normal actor termination after the current actor function
    // returns.
    void finish() noexcept;

    bool send(ActorId target, Message message);

private:
    ActorContext(Scheduler &scheduler, std::shared_ptr<Process> process,
                 CoreId core, std::uint64_t budget);

    Scheduler *scheduler_;
    std::shared_ptr<Process> process_;
    CoreId core_;
    std::uint64_t budget_;
    std::uint64_t used_;
    bool exhausted_;
    bool max_preempted_;
    bool suspend_requested_;
    bool finish_requested_;

    friend class Scheduler;
};

using ActorFunction = std::function<void(ActorContext &)>;

class Scheduler {
public:
    explicit Scheduler(SchedulerConfig config = SchedulerConfig{});
    ~Scheduler();

    Scheduler(const Scheduler &) = delete;
    Scheduler &operator=(const Scheduler &) = delete;
    Scheduler(Scheduler &&) = delete;
    Scheduler &operator=(Scheduler &&) = delete;

    void start();
    void stop();
    bool is_running() const noexcept;

    ActorId spawn(ActorOptions options, ActorFunction actor);
    ActorId spawn(ActorFunction actor);

    // Places a new actor on an explicitly selected core. The core must be
    // valid. A conflicting hard affinity overrides the explicit core.
    ActorId spawn_on(CoreId core, ActorOptions options, ActorFunction actor);
    ActorId spawn_on(CoreId core, ActorFunction actor);

    bool send(ActorId target, Message message);

    std::size_t worker_count() const noexcept;
    std::size_t live_actors() const noexcept;
    std::size_t runnable_actors() const noexcept;
    std::size_t running_actors() const noexcept;
    std::size_t waiting_actors() const noexcept;

    bool has_actor(ActorId id) const;
    std::optional<ProcessStats> process_stats(ActorId id) const;
    SchedulerStats stats() const;

    // Waits until there are no RUNNABLE or RUNNING actors. WAITING actors
    // do not prevent idleness.
    bool wait_for_idle();
    bool wait_for_idle(std::chrono::milliseconds timeout);

    // Waits until every spawned actor has exited.
    bool wait_for_completion();
    bool wait_for_completion(std::chrono::milliseconds timeout);

    // Forces one global load-balancing pass. Returns true if an actor was
    // migrated.
    bool balance_once();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    friend class ActorContext;
};

std::string to_string(Priority priority);
std::string to_string(ProcessState state);

} // namespace reduction_scheduler

#endif
