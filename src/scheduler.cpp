#include "reduction_scheduler/scheduler.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace reduction_scheduler {

namespace {

std::uint64_t now_nanoseconds() noexcept {
    const auto value =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    return static_cast<std::uint64_t>(value);
}

std::size_t priority_index(Priority priority) noexcept {
    return static_cast<std::size_t>(priority);
}

std::uint64_t duration_nanoseconds(std::chrono::microseconds duration) noexcept {
    const auto value =
        std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
    return value > 0 ? static_cast<std::uint64_t>(value) : 0U;
}

} // namespace

struct Process {
    ActorId id = kInvalidActor;
    Priority priority = Priority::NORMAL;
    ActorOptions options;
    ActorFunction body;

    std::atomic<ProcessState> state{ProcessState::NEW};
    std::atomic<CoreId> last_core{kInvalidCore};
    std::atomic<std::uint32_t> steal_cooldown{0};
    std::atomic<bool> failed{false};

    std::atomic<std::uint64_t> reductions{0};
    std::atomic<std::uint64_t> slices{0};
    std::atomic<std::uint64_t> messages_received{0};
    std::atomic<std::uint64_t> messages_sent{0};

    std::atomic<std::uint64_t> wait_count{0};
    std::atomic<std::uint64_t> wait_total_nanoseconds{0};
    std::atomic<std::uint64_t> wait_max_nanoseconds{0};
    std::atomic<std::uint64_t> wait_started_nanoseconds{0};

    std::atomic<std::uint64_t> migrations{0};
    std::atomic<std::uint64_t> steals{0};

    std::mutex mailbox_mutex;
    std::deque<Message> mailbox;
};

namespace {

struct RunQueue {
    std::mutex mutex;
    std::deque<std::shared_ptr<Process>> items;
    std::atomic<std::size_t> size{0};
};

struct Core {
    Core(const CoreId core_id, const SchedulerConfig &config)
        : id(core_id), normal_quota_left(config.normal_weight),
          low_quota_left(config.low_weight) {}

    CoreId id = kInvalidCore;
    std::array<RunQueue, kPriorityCount> queues;
    std::atomic<std::size_t> running{0};

    std::atomic<std::uint64_t> slices{0};
    std::atomic<std::uint64_t> reductions{0};
    std::atomic<std::uint64_t> steal_attempts{0};
    std::atomic<std::uint64_t> steal_successes{0};
    std::atomic<std::uint64_t> migrations_in{0};
    std::atomic<std::uint64_t> migrations_out{0};
    std::atomic<std::uint64_t> busy_nanoseconds{0};

    std::uint64_t normal_quota_left = 0;
    std::uint64_t low_quota_left = 0;
    std::atomic<std::uint64_t> started_nanoseconds{0};
    std::atomic<std::uint64_t> ended_nanoseconds{0};
};

} // namespace

struct Scheduler::Impl {
    explicit Impl(SchedulerConfig input_config)
        : config(sanitize(std::move(input_config),
                          std::thread::hardware_concurrency())),
          started_nanoseconds(now_nanoseconds()) {
        worker_count = config.worker_count;
        for (std::size_t i = 0; i < worker_count; ++i) {
            cores.push_back(std::make_unique<Core>(i, config));
        }
        last_balance_nanoseconds.store(started_nanoseconds);
    }

    static SchedulerConfig sanitize(SchedulerConfig input,
                                   unsigned int hardware_threads) {
        if (input.worker_count == 0) {
            input.worker_count =
                hardware_threads == 0U
                    ? 1U
                    : static_cast<std::size_t>(hardware_threads);
        }
        input.reduction_budget =
            std::max<std::uint64_t>(input.reduction_budget, 1U);
        input.normal_weight = std::max<std::uint64_t>(input.normal_weight, 1U);
        input.low_weight = std::max<std::uint64_t>(input.low_weight, 1U);
        if (input.idle_wait < std::chrono::microseconds(1)) {
            input.idle_wait = std::chrono::microseconds(1);
        }
        if (input.migration_interval < std::chrono::microseconds(1)) {
            input.migration_interval = std::chrono::microseconds(1);
        }
        input.worker_count = std::max<std::size_t>(input.worker_count, 1U);
        return input;
    }

    void start() {
        bool expected = false;
        if (!running.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
            return;
        }
        stopping.store(false, std::memory_order_release);
        workers.clear();
        for (const auto &core : cores) {
            core->started_nanoseconds.store(0, std::memory_order_release);
            core->ended_nanoseconds.store(0, std::memory_order_release);
            core->normal_quota_left = config.normal_weight;
            core->low_quota_left = config.low_weight;
        }
        last_balance_nanoseconds.store(now_nanoseconds(),
                                       std::memory_order_release);
        try {
            workers.reserve(worker_count);
            for (std::size_t i = 0; i < worker_count; ++i) {
                workers.emplace_back([this, i]() { worker_loop(i); });
            }
        } catch (...) {
            stopping.store(true, std::memory_order_release);
            work_cv.notify_all();
            for (auto &worker : workers) {
                if (worker.joinable()) {
                    worker.join();
                }
            }
            workers.clear();
            running.store(false, std::memory_order_release);
            throw;
        }
    }

    void stop() {
        if (!running.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        stopping.store(true, std::memory_order_release);
        work_cv.notify_all();
        state_cv.notify_all();
        for (auto &worker : workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        workers.clear();
    }

    std::uint64_t load_of(CoreId core_id) const {
        const Core &core = *cores[core_id];
        std::uint64_t load = static_cast<std::uint64_t>(core.running.load(
            std::memory_order_relaxed));
        for (const RunQueue &queue : core.queues) {
            load += static_cast<std::uint64_t>(
                queue.size.load(std::memory_order_relaxed));
        }
        return load;
    }

    CoreId best_core() {
        const std::size_t count = cores.size();
        const std::size_t start =
            next_core.fetch_add(1, std::memory_order_relaxed) % count;
        CoreId best = start;
        std::uint64_t best_load = load_of(start);
        for (std::size_t offset = 1; offset < count; ++offset) {
            const std::size_t candidate = (start + offset) % count;
            const std::uint64_t candidate_load = load_of(candidate);
            if (candidate_load < best_load) {
                best = candidate;
                best_load = candidate_load;
            }
        }
        return best;
    }

    CoreId target_core_for_wake(const Process &process) {
        if (process.options.affinity.has_value() &&
            *process.options.affinity < worker_count) {
            return *process.options.affinity;
        }
        if (process.options.preferred_core.has_value() &&
            *process.options.preferred_core < worker_count) {
            return *process.options.preferred_core;
        }
        const CoreId last =
            process.last_core.load(std::memory_order_acquire);
        if (last < worker_count) {
            return last;
        }
        return best_core();
    }

    ActorId create_actor(ActorOptions options, ActorFunction actor,
                         CoreId target_core) {
        if (!actor) {
            return kInvalidActor;
        }
        if (options.affinity.has_value()) {
            if (*options.affinity >= worker_count) {
                return kInvalidActor;
            }
            target_core = *options.affinity;
        } else if (target_core >= worker_count) {
            return kInvalidActor;
        }

        const ActorId id = next_actor_id.fetch_add(1, std::memory_order_relaxed);
        auto process = std::make_shared<Process>();
        process->id = id;
        process->priority = options.priority;
        process->options = std::move(options);
        process->body = std::move(actor);

        {
            std::unique_lock<std::shared_mutex> lock(registry_mutex);
            processes.emplace(id, process);
        }
        spawned_count.fetch_add(1, std::memory_order_relaxed);
        live_count.fetch_add(1, std::memory_order_acq_rel);
        enqueue_new(process, target_core);
        return id;
    }

    void enqueue_new(const std::shared_ptr<Process> &process,
                     CoreId core_id) {
        RunQueue &queue =
            cores[core_id]->queues[priority_index(process->priority)];
        {
            std::lock_guard<std::mutex> lock(queue.mutex);
            process->state.store(ProcessState::RUNNABLE,
                                 std::memory_order_release);
            process->last_core.store(core_id, std::memory_order_release);
            queue.items.push_back(process);
            queue.size.fetch_add(1, std::memory_order_relaxed);
            runnable_count.fetch_add(1, std::memory_order_acq_rel);
            if (process->priority == Priority::MAX) {
                max_runnable.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        work_cv.notify_all();
        state_cv.notify_all();
    }

    bool take_queue_process(Core &core, Priority priority,
                            std::shared_ptr<Process> &process) {
        RunQueue &queue = core.queues[priority_index(priority)];
        if (queue.size.load(std::memory_order_relaxed) == 0) {
            return false;
        }
        std::unique_lock<std::mutex> lock(queue.mutex, std::try_to_lock);
        if (!lock.owns_lock() || queue.items.empty()) {
            return false;
        }
        process = std::move(queue.items.front());
        queue.items.pop_front();
        queue.size.fetch_sub(1, std::memory_order_relaxed);

        process->state.store(ProcessState::RUNNING,
                             std::memory_order_release);
        process->last_core.store(core.id, std::memory_order_release);
        running_count.fetch_add(1, std::memory_order_acq_rel);
        runnable_count.fetch_sub(1, std::memory_order_acq_rel);
        core.running.fetch_add(1, std::memory_order_acq_rel);
        if (priority == Priority::MAX) {
            max_runnable.fetch_sub(1, std::memory_order_acq_rel);
        }
        return true;
    }

    void advance_weight_quota(Core &core, Priority priority) noexcept {
        if (priority == Priority::NORMAL && core.normal_quota_left > 0) {
            --core.normal_quota_left;
        } else if (priority == Priority::LOW && core.low_quota_left > 0) {
            --core.low_quota_left;
        }
        if (core.normal_quota_left == 0 && core.low_quota_left == 0) {
            core.normal_quota_left = config.normal_weight;
            core.low_quota_left = config.low_weight;
        }
    }

    std::shared_ptr<Process> pop_local(Core &core) {
        std::shared_ptr<Process> process;
        if (take_queue_process(core, Priority::MAX, process)) {
            return process;
        }
        if (take_queue_process(core, Priority::HIGH, process)) {
            return process;
        }

        RunQueue &normal_queue =
            core.queues[priority_index(Priority::NORMAL)];
        RunQueue &low_queue = core.queues[priority_index(Priority::LOW)];
        const bool normal_ready =
            normal_queue.size.load(std::memory_order_relaxed) != 0;
        const bool low_ready =
            low_queue.size.load(std::memory_order_relaxed) != 0;

        if (core.normal_quota_left == 0 && core.low_quota_left == 0) {
            core.normal_quota_left = config.normal_weight;
            core.low_quota_left = config.low_weight;
        }

        if (normal_ready && low_ready) {
            if (core.normal_quota_left > 0 &&
                take_queue_process(core, Priority::NORMAL, process)) {
                advance_weight_quota(core, Priority::NORMAL);
                return process;
            }
            if (core.low_quota_left > 0 &&
                take_queue_process(core, Priority::LOW, process)) {
                advance_weight_quota(core, Priority::LOW);
                return process;
            }
        }

        if (normal_ready &&
            take_queue_process(core, Priority::NORMAL, process)) {
            advance_weight_quota(core, Priority::NORMAL);
            return process;
        }
        if (low_ready &&
            take_queue_process(core, Priority::LOW, process)) {
            advance_weight_quota(core, Priority::LOW);
            return process;
        }
        return {};
    }

    bool candidate_is_stealable(const Process &process,
                                CoreId target_core) const noexcept {
        if (process.state.load(std::memory_order_acquire) !=
            ProcessState::RUNNABLE) {
            return false;
        }
        if (process.options.non_migratable) {
            return false;
        }
        if (process.steal_cooldown.load(std::memory_order_acquire) != 0) {
            return false;
        }
        if (process.options.affinity.has_value() &&
            *process.options.affinity != target_core) {
            return false;
        }
        return true;
    }

    bool try_steal_from(CoreId victim_id, CoreId thief_id,
                        std::shared_ptr<Process> &stolen) {
        stolen.reset();
        Core &victim = *cores[victim_id];
        Core &thief = *cores[thief_id];
        thief.steal_attempts.fetch_add(1, std::memory_order_relaxed);
        steal_attempts_total.fetch_add(1, std::memory_order_relaxed);

        for (std::size_t priority_value = 0;
             priority_value < kPriorityCount; ++priority_value) {
            const Priority priority = static_cast<Priority>(priority_value);
            RunQueue &queue = victim.queues[priority_value];
            if (queue.size.load(std::memory_order_relaxed) == 0) {
                continue;
            }
            std::unique_lock<std::mutex> lock(queue.mutex, std::try_to_lock);
            if (!lock.owns_lock() || queue.items.empty()) {
                continue;
            }

            auto iterator = queue.items.end();
            while (iterator != queue.items.begin()) {
                --iterator;
                if (candidate_is_stealable(**iterator, thief_id)) {
                    stolen = *iterator;
                    queue.items.erase(iterator);
                    break;
                }
            }
            if (!stolen) {
                continue;
            }

            queue.size.fetch_sub(1, std::memory_order_relaxed);
            if (priority == Priority::MAX) {
                max_runnable.fetch_sub(1, std::memory_order_acq_rel);
            }
            stolen->state.store(ProcessState::RUNNING,
                                std::memory_order_release);
            stolen->last_core.store(thief_id, std::memory_order_release);
            stolen->steal_cooldown.store(config.steal_cooldown_slices,
                                         std::memory_order_release);
            stolen->steals.fetch_add(1, std::memory_order_relaxed);

            running_count.fetch_add(1, std::memory_order_acq_rel);
            runnable_count.fetch_sub(1, std::memory_order_acq_rel);
            thief.running.fetch_add(1, std::memory_order_acq_rel);
            thief.steal_successes.fetch_add(1, std::memory_order_relaxed);
            steal_successes_total.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    bool steal_once(CoreId thief_id, std::shared_ptr<Process> &stolen) {
        std::vector<std::pair<std::uint64_t, CoreId>> candidates;
        candidates.reserve(worker_count);
        for (std::size_t i = 0; i < worker_count; ++i) {
            if (i == thief_id) {
                continue;
            }
            const std::uint64_t load = load_of(i);
            if (load != 0) {
                candidates.emplace_back(load, i);
            }
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const auto &left, const auto &right) {
                      return left.first > right.first;
                  });
        for (const auto &candidate : candidates) {
            if (try_steal_from(candidate.second, thief_id, stolen)) {
                return true;
            }
        }
        return false;
    }

    void record_wait_completion(Process &process) {
        const std::uint64_t started =
            process.wait_started_nanoseconds.load(std::memory_order_acquire);
        if (started == 0) {
            return;
        }
        const std::uint64_t now = now_nanoseconds();
        const std::uint64_t elapsed = now > started ? now - started : 0;
        process.wait_started_nanoseconds.store(0, std::memory_order_release);
        process.wait_count.fetch_add(1, std::memory_order_relaxed);
        process.wait_total_nanoseconds.fetch_add(elapsed,
                                                 std::memory_order_relaxed);

        std::uint64_t observed =
            process.wait_max_nanoseconds.load(std::memory_order_acquire);
        while (elapsed > observed &&
               !process.wait_max_nanoseconds.compare_exchange_weak(
                   observed, elapsed, std::memory_order_acq_rel,
                   std::memory_order_acquire)) {
        }
    }

    bool receive(Process &process, Message &message) {
        std::lock_guard<std::mutex> lock(process.mailbox_mutex);
        if (process.mailbox.empty()) {
            return false;
        }
        message = std::move(process.mailbox.front());
        process.mailbox.pop_front();
        process.messages_received.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool has_messages(Process &process) {
        std::lock_guard<std::mutex> lock(process.mailbox_mutex);
        return !process.mailbox.empty();
    }

    bool send(ActorId target, Message message) {
        std::shared_ptr<Process> process;
        {
            std::shared_lock<std::shared_mutex> lock(registry_mutex);
            const auto iterator = processes.find(target);
            if (iterator == processes.end()) {
                return false;
            }
            process = iterator->second;
        }
        if (!process) {
            return false;
        }

        bool accepted = false;
        bool woke = false;
        {
            std::lock_guard<std::mutex> lock(process->mailbox_mutex);
            const ProcessState state =
                process->state.load(std::memory_order_acquire);
            if (state != ProcessState::EXITED) {
                process->mailbox.push_back(std::move(message));
                accepted = true;
                messages_sent_total.fetch_add(1, std::memory_order_relaxed);

                if (state == ProcessState::WAITING) {
                    const CoreId core_id = target_core_for_wake(*process);
                    RunQueue &queue =
                        cores[core_id]
                            ->queues[priority_index(process->priority)];
                    {
                        std::lock_guard<std::mutex> queue_lock(queue.mutex);
                        process->state.store(ProcessState::RUNNABLE,
                                             std::memory_order_release);
                        process->last_core.store(core_id,
                                                 std::memory_order_release);
                        queue.items.push_back(process);
                        queue.size.fetch_add(1, std::memory_order_relaxed);
                        runnable_count.fetch_add(1,
                                                 std::memory_order_acq_rel);
                        if (process->priority == Priority::MAX) {
                            max_runnable.fetch_add(
                                1, std::memory_order_acq_rel);
                        }
                        record_wait_completion(*process);
                        waiting_count.fetch_sub(1,
                                               std::memory_order_acq_rel);
                    }
                    woke = true;
                }
            }
        }
        if (woke) {
            work_cv.notify_all();
            state_cv.notify_all();
        }
        return accepted;
    }

    bool settle_wait(Process &process, Core &core) {
        {
            std::lock_guard<std::mutex> lock(process.mailbox_mutex);
            if (!process.mailbox.empty()) {
                return false;
            }
            process.wait_started_nanoseconds.store(now_nanoseconds(),
                                                   std::memory_order_release);
            process.state.store(ProcessState::WAITING,
                                std::memory_order_release);
            waiting_count.fetch_add(1, std::memory_order_acq_rel);
            running_count.fetch_sub(1, std::memory_order_acq_rel);
            core.running.fetch_sub(1, std::memory_order_acq_rel);
            const std::uint32_t cooldown =
                process.steal_cooldown.load(std::memory_order_acquire);
            if (cooldown > 0) {
                process.steal_cooldown.store(cooldown - 1U,
                                             std::memory_order_release);
            }
        }
        state_cv.notify_all();
        return true;
    }

    void requeue(const std::shared_ptr<Process> &process, Core &core) {
        CoreId target_core = core.id;
        if (process->options.affinity.has_value() &&
            *process->options.affinity < worker_count) {
            target_core = *process->options.affinity;
        }
        RunQueue &queue =
            cores[target_core]->queues[priority_index(process->priority)];
        {
            std::lock_guard<std::mutex> lock(queue.mutex);
            process->state.store(ProcessState::RUNNABLE,
                                 std::memory_order_release);
            process->last_core.store(target_core, std::memory_order_release);
            queue.items.push_back(process);
            queue.size.fetch_add(1, std::memory_order_relaxed);
            runnable_count.fetch_add(1, std::memory_order_acq_rel);
            if (process->priority == Priority::MAX) {
                max_runnable.fetch_add(1, std::memory_order_acq_rel);
            }
            running_count.fetch_sub(1, std::memory_order_acq_rel);
            core.running.fetch_sub(1, std::memory_order_acq_rel);
            const std::uint32_t cooldown =
                process->steal_cooldown.load(std::memory_order_acquire);
            if (cooldown > 0) {
                process->steal_cooldown.store(cooldown - 1U,
                                              std::memory_order_release);
            }
        }
        work_cv.notify_all();
        state_cv.notify_all();
    }

    void finish_process(Process &process, Core &core, bool failed) {
        process.state.store(ProcessState::EXITED, std::memory_order_release);
        process.body = ActorFunction{};
        {
            std::lock_guard<std::mutex> lock(process.mailbox_mutex);
            process.mailbox.clear();
        }
        if (failed) {
            process.failed.store(true, std::memory_order_release);
            failed_count.fetch_add(1, std::memory_order_relaxed);
        }
        running_count.fetch_sub(1, std::memory_order_acq_rel);
        core.running.fetch_sub(1, std::memory_order_acq_rel);
        live_count.fetch_sub(1, std::memory_order_acq_rel);
        exited_count.fetch_add(1, std::memory_order_relaxed);
        state_cv.notify_all();
    }

    void run_slice(const std::shared_ptr<Process> &process, Core &core) {
        const std::uint64_t budget =
            process->options.reduction_budget == 0
                ? config.reduction_budget
                : process->options.reduction_budget;
        ActorContext context(*owner, process, core.id, budget);
        bool failed = false;

        core.slices.fetch_add(1, std::memory_order_relaxed);
        process->slices.fetch_add(1, std::memory_order_relaxed);
        const std::uint64_t started = now_nanoseconds();
        try {
            if (process->body) {
                process->body(context);
            } else {
                context.finish();
            }
        } catch (...) {
            failed = true;
            context.finish();
        }
        const std::uint64_t finished = now_nanoseconds();
        if (finished > started) {
            core.busy_nanoseconds.fetch_add(finished - started,
                                            std::memory_order_relaxed);
        }

        const std::uint64_t used = context.reductions_used();
        process->reductions.fetch_add(used, std::memory_order_relaxed);
        core.reductions.fetch_add(used, std::memory_order_relaxed);
        reductions_total.fetch_add(used, std::memory_order_relaxed);
        slices_total.fetch_add(1, std::memory_order_relaxed);

        if (context.finish_requested() || failed) {
            finish_process(*process, core, failed);
        } else if (context.suspend_requested()) {
            if (!settle_wait(*process, core)) {
                requeue(process, core);
            }
        } else {
            requeue(process, core);
        }
    }

    void worker_loop(CoreId core_id) {
        Core &core = *cores[core_id];
        core.started_nanoseconds.store(now_nanoseconds(),
                                      std::memory_order_release);

        while (!stopping.load(std::memory_order_acquire)) {
            std::shared_ptr<Process> process = pop_local(core);
            if (process) {
                run_slice(process, core);
                maybe_periodic_balance();
                continue;
            }

            if (config.enable_work_stealing &&
                steal_once(core_id, process)) {
                run_slice(process, core);
                maybe_periodic_balance();
                continue;
            }

            maybe_periodic_balance();
            if (stopping.load(std::memory_order_acquire)) {
                break;
            }

            std::unique_lock<std::mutex> lock(work_mutex);
            work_cv.wait_for(lock, config.idle_wait, [this]() {
                return stopping.load(std::memory_order_acquire) ||
                       runnable_count.load(std::memory_order_acquire) != 0;
            });
        }

        core.ended_nanoseconds.store(now_nanoseconds(),
                                    std::memory_order_release);
    }

    bool migrate_one(CoreId source_id, CoreId target_id) {
        Core &source = *cores[source_id];
        Core &target = *cores[target_id];

        for (std::size_t priority_value = 0;
             priority_value < kPriorityCount; ++priority_value) {
            const Priority priority = static_cast<Priority>(priority_value);
            RunQueue &queue = source.queues[priority_value];
            if (queue.size.load(std::memory_order_relaxed) == 0) {
                continue;
            }
            std::unique_lock<std::mutex> source_lock(queue.mutex,
                                                     std::try_to_lock);
            if (!source_lock.owns_lock() || queue.items.empty()) {
                continue;
            }

            std::shared_ptr<Process> moved;
            auto iterator = queue.items.end();
            while (iterator != queue.items.begin()) {
                --iterator;
                if (!candidate_is_stealable(**iterator, target_id)) {
                    continue;
                }
                moved = *iterator;
                queue.items.erase(iterator);
                break;
            }
            if (!moved) {
                continue;
            }
            queue.size.fetch_sub(1, std::memory_order_relaxed);
            if (priority == Priority::MAX) {
                max_runnable.fetch_sub(1, std::memory_order_acq_rel);
            }
            source_lock.unlock();

            RunQueue &target_queue = target.queues[priority_value];
            {
                std::lock_guard<std::mutex> target_lock(target_queue.mutex);
                moved->last_core.store(target_id, std::memory_order_release);
                moved->steal_cooldown.store(config.steal_cooldown_slices,
                                            std::memory_order_release);
                target_queue.items.push_back(moved);
                target_queue.size.fetch_add(1, std::memory_order_relaxed);
                if (priority == Priority::MAX) {
                    max_runnable.fetch_add(1, std::memory_order_acq_rel);
                }
            }

            moved->migrations.fetch_add(1, std::memory_order_relaxed);
            source.migrations_out.fetch_add(1, std::memory_order_relaxed);
            target.migrations_in.fetch_add(1, std::memory_order_relaxed);
            migrations_total.fetch_add(1, std::memory_order_relaxed);
            work_cv.notify_all();
            return true;
        }
        return false;
    }

    bool balance_impl(bool force = false) {
        if ((!force && !config.enable_migration_balancing) ||
            worker_count < 2) {
            return false;
        }
        std::unique_lock<std::mutex> balance_lock(balance_mutex,
                                                  std::try_to_lock);
        if (!balance_lock.owns_lock()) {
            return false;
        }

        CoreId source = 0;
        CoreId target = 0;
        std::uint64_t maximum = load_of(0);
        std::uint64_t minimum = maximum;
        for (std::size_t i = 1; i < worker_count; ++i) {
            const std::uint64_t load = load_of(i);
            if (load > maximum) {
                maximum = load;
                source = i;
            }
            if (load < minimum) {
                minimum = load;
                target = i;
            }
        }
        if (source == target ||
            maximum <= minimum ||
            maximum - minimum <=
                static_cast<std::uint64_t>(config.migration_threshold)) {
            return false;
        }
        return migrate_one(source, target);
    }

    void maybe_periodic_balance() {
        if (!config.enable_migration_balancing || worker_count < 2) {
            return;
        }
        const std::uint64_t interval =
            duration_nanoseconds(config.migration_interval);
        const std::uint64_t now = now_nanoseconds();
        std::uint64_t previous =
            last_balance_nanoseconds.load(std::memory_order_acquire);
        if (now < previous || now - previous < interval) {
            return;
        }
        if (!last_balance_nanoseconds.compare_exchange_strong(
                previous, now, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return;
        }
        (void)balance_impl();
    }

    SchedulerStats snapshot() const {
        SchedulerStats result;
        result.spawned = spawned_count.load(std::memory_order_acquire);
        result.exited = exited_count.load(std::memory_order_acquire);
        result.failed = failed_count.load(std::memory_order_acquire);
        result.live = live_count.load(std::memory_order_acquire);
        result.runnable = runnable_count.load(std::memory_order_acquire);
        result.running = running_count.load(std::memory_order_acquire);
        result.waiting = waiting_count.load(std::memory_order_acquire);
        result.slices = slices_total.load(std::memory_order_acquire);
        result.reductions = reductions_total.load(std::memory_order_acquire);
        result.messages_sent = messages_sent_total.load(std::memory_order_acquire);
        result.steal_attempts =
            steal_attempts_total.load(std::memory_order_acquire);
        result.steal_successes =
            steal_successes_total.load(std::memory_order_acquire);
        result.migrations = migrations_total.load(std::memory_order_acquire);

        const std::uint64_t now = now_nanoseconds();
        result.elapsed_nanoseconds =
            now > started_nanoseconds ? now - started_nanoseconds : 0;
        result.cores.reserve(worker_count);

        for (const auto &core_ptr : cores) {
            const Core &core = *core_ptr;
            CoreStats stats;
            stats.id = core.id;
            for (const RunQueue &queue : core.queues) {
                stats.runnable += static_cast<std::uint64_t>(
                    queue.size.load(std::memory_order_relaxed));
            }
            stats.running = static_cast<std::uint64_t>(
                core.running.load(std::memory_order_relaxed));
            stats.slices = core.slices.load(std::memory_order_acquire);
            stats.reductions =
                core.reductions.load(std::memory_order_acquire);
            stats.steal_attempts =
                core.steal_attempts.load(std::memory_order_acquire);
            stats.steal_successes =
                core.steal_successes.load(std::memory_order_acquire);
            stats.migrations_in =
                core.migrations_in.load(std::memory_order_acquire);
            stats.migrations_out =
                core.migrations_out.load(std::memory_order_acquire);
            stats.busy_nanoseconds =
                core.busy_nanoseconds.load(std::memory_order_acquire);

            const std::uint64_t ended =
                core.ended_nanoseconds.load(std::memory_order_acquire);
            const std::uint64_t started =
                core.started_nanoseconds.load(std::memory_order_acquire);
            const std::uint64_t end = ended == 0 ? now : ended;
            const std::uint64_t elapsed =
                end > started
                    ? end - started
                    : 0;
            if (elapsed != 0) {
                stats.utilization = static_cast<double>(stats.busy_nanoseconds) /
                                    static_cast<double>(elapsed);
            }
            result.cores.push_back(stats);
        }
        return result;
    }

    std::optional<ProcessStats> process_snapshot(ActorId id) const {
        std::shared_ptr<Process> process;
        {
            std::shared_lock<std::shared_mutex> lock(registry_mutex);
            const auto iterator = processes.find(id);
            if (iterator == processes.end()) {
                return std::nullopt;
            }
            process = iterator->second;
        }

        ProcessStats result;
        result.id = process->id;
        result.priority = process->priority;
        result.state = process->state.load(std::memory_order_acquire);
        result.last_core =
            process->last_core.load(std::memory_order_acquire);
        result.reductions =
            process->reductions.load(std::memory_order_acquire);
        result.slices = process->slices.load(std::memory_order_acquire);
        result.messages_received =
            process->messages_received.load(std::memory_order_acquire);
        result.messages_sent =
            process->messages_sent.load(std::memory_order_acquire);
        result.wait_count =
            process->wait_count.load(std::memory_order_acquire);
        result.wait_total_nanoseconds =
            process->wait_total_nanoseconds.load(std::memory_order_acquire);
        result.wait_max_nanoseconds =
            process->wait_max_nanoseconds.load(std::memory_order_acquire);
        result.migrations =
            process->migrations.load(std::memory_order_acquire);
        result.steals = process->steals.load(std::memory_order_acquire);
        result.failed = process->failed.load(std::memory_order_acquire);

        if (result.state == ProcessState::WAITING) {
            const std::uint64_t started =
                process->wait_started_nanoseconds.load(
                    std::memory_order_acquire);
            if (started != 0) {
                const std::uint64_t current = now_nanoseconds();
                if (current > started) {
                    result.wait_current_nanoseconds = current - started;
                }
            }
        }
        return result;
    }

    SchedulerConfig config;
    std::size_t worker_count = 1;
    std::vector<std::unique_ptr<Core>> cores;
    Scheduler *owner = nullptr;
    std::uint64_t started_nanoseconds = 0;

    std::atomic<ActorId> next_actor_id{1};
    std::atomic<std::size_t> next_core{0};

    mutable std::shared_mutex registry_mutex;
    std::unordered_map<ActorId, std::shared_ptr<Process>> processes;

    std::vector<std::thread> workers;
    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};

    std::mutex work_mutex;
    std::condition_variable work_cv;
    std::mutex state_mutex;
    std::condition_variable state_cv;
    std::mutex balance_mutex;

    std::atomic<std::uint64_t> runnable_count{0};
    std::atomic<std::uint64_t> running_count{0};
    std::atomic<std::uint64_t> waiting_count{0};
    std::atomic<std::uint64_t> live_count{0};
    std::atomic<std::uint64_t> spawned_count{0};
    std::atomic<std::uint64_t> exited_count{0};
    std::atomic<std::uint64_t> failed_count{0};
    std::atomic<std::uint64_t> slices_total{0};
    std::atomic<std::uint64_t> reductions_total{0};
    std::atomic<std::uint64_t> messages_sent_total{0};
    std::atomic<std::uint64_t> steal_attempts_total{0};
    std::atomic<std::uint64_t> steal_successes_total{0};
    std::atomic<std::uint64_t> migrations_total{0};
    std::atomic<std::uint64_t> max_runnable{0};
    std::atomic<std::uint64_t> last_balance_nanoseconds{0};
};

ActorContext::ActorContext(Scheduler &scheduler,
                           std::shared_ptr<Process> process, CoreId core,
                           std::uint64_t budget)
    : scheduler_(&scheduler), process_(std::move(process)), core_(core),
      budget_(budget), used_(0), exhausted_(false), max_preempted_(false),
      suspend_requested_(false), finish_requested_(false) {}

Scheduler &ActorContext::scheduler() const noexcept { return *scheduler_; }

ActorId ActorContext::id() const noexcept { return process_->id; }

Priority ActorContext::priority() const noexcept { return process_->priority; }

CoreId ActorContext::core() const noexcept { return core_; }

std::uint64_t ActorContext::reduction_budget() const noexcept {
    return budget_;
}

std::uint64_t ActorContext::reductions_used() const noexcept { return used_; }

std::uint64_t ActorContext::reductions_remaining() const noexcept {
    return used_ >= budget_ ? 0 : budget_ - used_;
}

bool ActorContext::consume(std::uint64_t amount) noexcept {
    if (exhausted_ || max_preempted_) {
        return false;
    }
    if (priority() != Priority::MAX &&
        scheduler_->impl_->max_runnable.load(std::memory_order_acquire) != 0) {
        max_preempted_ = true;
        return false;
    }
    const std::uint64_t remaining = reductions_remaining();
    const std::uint64_t charged = std::min(amount, remaining);
    used_ += charged;
    if (used_ >= budget_) {
        exhausted_ = true;
        return false;
    }
    return true;
}

bool ActorContext::should_yield() const noexcept {
    return exhausted_ || max_preempted_ ||
           (priority() != Priority::MAX &&
            scheduler_->impl_->max_runnable.load(
                std::memory_order_acquire) != 0);
}

bool ActorContext::preempted_by_max() const noexcept { return max_preempted_; }

bool ActorContext::suspend_requested() const noexcept {
    return suspend_requested_;
}

bool ActorContext::finish_requested() const noexcept {
    return finish_requested_;
}

bool ActorContext::try_receive(Message &message) {
    if (exhausted_ || max_preempted_) {
        return false;
    }
    if (priority() != Priority::MAX &&
        scheduler_->impl_->max_runnable.load(std::memory_order_acquire) != 0) {
        max_preempted_ = true;
        return false;
    }
    if (reductions_remaining() != 0) {
        ++used_;
        if (used_ >= budget_) {
            exhausted_ = true;
        }
    }
    return scheduler_->impl_->receive(*process_, message);
}

bool ActorContext::has_messages() const {
    return scheduler_->impl_->has_messages(*process_);
}

void ActorContext::suspend() noexcept { suspend_requested_ = true; }

void ActorContext::finish() noexcept { finish_requested_ = true; }

bool ActorContext::send(ActorId target, Message message) {
    (void)consume(1);
    const bool accepted = scheduler_->send(target, std::move(message));
    if (accepted) {
        process_->messages_sent.fetch_add(1, std::memory_order_relaxed);
    }
    return accepted;
}

Scheduler::Scheduler(SchedulerConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {
    impl_->owner = this;
    impl_->start();
}

Scheduler::~Scheduler() { stop(); }

void Scheduler::start() { impl_->start(); }

void Scheduler::stop() { impl_->stop(); }

bool Scheduler::is_running() const noexcept {
    return impl_->running.load(std::memory_order_acquire);
}

ActorId Scheduler::spawn(ActorOptions options, ActorFunction actor) {
    if (options.preferred_core.has_value() &&
        *options.preferred_core >= impl_->worker_count) {
        options.preferred_core.reset();
    }
    CoreId target = kInvalidCore;
    if (options.affinity.has_value()) {
        if (*options.affinity >= impl_->worker_count) {
            return kInvalidActor;
        }
        target = *options.affinity;
    } else if (options.preferred_core.has_value()) {
        target = *options.preferred_core;
    } else {
        target = impl_->best_core();
    }
    return impl_->create_actor(std::move(options), std::move(actor), target);
}

ActorId Scheduler::spawn(ActorFunction actor) {
    return spawn(ActorOptions{}, std::move(actor));
}

ActorId Scheduler::spawn_on(CoreId core, ActorOptions options,
                            ActorFunction actor) {
    if (core >= impl_->worker_count && !options.affinity.has_value()) {
        return kInvalidActor;
    }
    return impl_->create_actor(std::move(options), std::move(actor), core);
}

ActorId Scheduler::spawn_on(CoreId core, ActorFunction actor) {
    return spawn_on(core, ActorOptions{}, std::move(actor));
}

bool Scheduler::send(ActorId target, Message message) {
    return impl_->send(target, std::move(message));
}

std::size_t Scheduler::worker_count() const noexcept {
    return impl_->worker_count;
}

std::size_t Scheduler::live_actors() const noexcept {
    return static_cast<std::size_t>(
        impl_->live_count.load(std::memory_order_acquire));
}

std::size_t Scheduler::runnable_actors() const noexcept {
    return static_cast<std::size_t>(
        impl_->runnable_count.load(std::memory_order_acquire));
}

std::size_t Scheduler::running_actors() const noexcept {
    return static_cast<std::size_t>(
        impl_->running_count.load(std::memory_order_acquire));
}

std::size_t Scheduler::waiting_actors() const noexcept {
    return static_cast<std::size_t>(
        impl_->waiting_count.load(std::memory_order_acquire));
}

bool Scheduler::has_actor(ActorId id) const {
    std::shared_lock<std::shared_mutex> lock(impl_->registry_mutex);
    return impl_->processes.find(id) != impl_->processes.end();
}

std::optional<ProcessStats> Scheduler::process_stats(ActorId id) const {
    return impl_->process_snapshot(id);
}

SchedulerStats Scheduler::stats() const { return impl_->snapshot(); }

bool Scheduler::wait_for_idle() {
    std::unique_lock<std::mutex> lock(impl_->state_mutex);
    impl_->state_cv.wait(lock, [this]() {
        return impl_->stopping.load(std::memory_order_acquire) ||
               (impl_->runnable_count.load(std::memory_order_acquire) == 0 &&
                impl_->running_count.load(std::memory_order_acquire) == 0);
    });
    return impl_->runnable_count.load(std::memory_order_acquire) == 0 &&
           impl_->running_count.load(std::memory_order_acquire) == 0;
}

bool Scheduler::wait_for_idle(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(impl_->state_mutex);
    const bool ready = impl_->state_cv.wait_for(lock, timeout, [this]() {
        return impl_->stopping.load(std::memory_order_acquire) ||
               (impl_->runnable_count.load(std::memory_order_acquire) == 0 &&
                impl_->running_count.load(std::memory_order_acquire) == 0);
    });
    return ready &&
           impl_->runnable_count.load(std::memory_order_acquire) == 0 &&
           impl_->running_count.load(std::memory_order_acquire) == 0;
}

bool Scheduler::wait_for_completion() {
    std::unique_lock<std::mutex> lock(impl_->state_mutex);
    impl_->state_cv.wait(lock, [this]() {
        return impl_->stopping.load(std::memory_order_acquire) ||
               impl_->live_count.load(std::memory_order_acquire) == 0;
    });
    return impl_->live_count.load(std::memory_order_acquire) == 0;
}

bool Scheduler::wait_for_completion(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(impl_->state_mutex);
    const bool ready = impl_->state_cv.wait_for(lock, timeout, [this]() {
        return impl_->stopping.load(std::memory_order_acquire) ||
               impl_->live_count.load(std::memory_order_acquire) == 0;
    });
    return ready &&
           impl_->live_count.load(std::memory_order_acquire) == 0;
}

bool Scheduler::balance_once() { return impl_->balance_impl(true); }

std::string to_string(Priority priority) {
    switch (priority) {
    case Priority::MAX:
        return "MAX";
    case Priority::HIGH:
        return "HIGH";
    case Priority::NORMAL:
        return "NORMAL";
    case Priority::LOW:
        return "LOW";
    }
    return "UNKNOWN";
}

std::string to_string(ProcessState state) {
    switch (state) {
    case ProcessState::NEW:
        return "NEW";
    case ProcessState::RUNNABLE:
        return "RUNNABLE";
    case ProcessState::RUNNING:
        return "RUNNING";
    case ProcessState::WAITING:
        return "WAITING";
    case ProcessState::EXITED:
        return "EXITED";
    }
    return "UNKNOWN";
}

} // namespace reduction_scheduler
