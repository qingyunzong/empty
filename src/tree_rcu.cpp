#include "tree_rcu/tree_rcu.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace tree_rcu {

namespace {

thread_local Rcu* tls_owner = nullptr;
thread_local cpu_t tls_cpu = -1;
thread_local int tls_read_depth = 0;
thread_local int tls_sched_depth = 0;

cpu_mask_t cpu_bit(std::size_t index) noexcept
{
    return cpu_mask_t{1} << static_cast<unsigned>(index);
}

} // namespace

// ==========================================================================
// rcu_segcblist
// ==========================================================================

void rcu_segcblist::enqueue(rcu_head* head)
{
    if (head == nullptr) {
        throw std::invalid_argument("rcu_segcblist::enqueue: null callback");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    head->next = nullptr;
    const std::size_t segment = static_cast<std::size_t>(cb_segment::next);
    if (tail_[segment] == nullptr) {
        head_[segment] = head;
    } else {
        tail_[segment]->next = head;
    }
    tail_[segment] = head;
    ++count_[segment];
}

void rcu_segcblist::splice_locked(std::size_t from, std::size_t to)
{
    if (count_[from] == 0) {
        return;
    }
    if (tail_[to] == nullptr) {
        head_[to] = head_[from];
    } else {
        tail_[to]->next = head_[from];
    }
    tail_[to] = tail_[from];
    count_[to] += count_[from];
    head_[from] = nullptr;
    tail_[from] = nullptr;
    count_[from] = 0;
    target_[from] = 0;
}

void rcu_segcblist::normalize_locked()
{
    const std::size_t wait = static_cast<std::size_t>(cb_segment::wait);
    const std::size_t next_ready = static_cast<std::size_t>(cb_segment::next_ready);
    if (count_[wait] == 0 && count_[next_ready] != 0) {
        const gp_seq_t target = target_[next_ready];
        splice_locked(next_ready, wait);
        target_[wait] = target;
    }
}

std::size_t rcu_segcblist::accelerate(gp_seq_t target)
{
    if (target == 0) {
        throw std::invalid_argument("rcu_segcblist::accelerate: zero target");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t wait = static_cast<std::size_t>(cb_segment::wait);
    const std::size_t next_ready = static_cast<std::size_t>(cb_segment::next_ready);
    const std::size_t next = static_cast<std::size_t>(cb_segment::next);

    if (count_[next] == 0) {
        return 0;
    }
    const std::size_t bound = count_[next];
    normalize_locked();

    if (count_[wait] == 0) {
        target_[wait] = target;
        splice_locked(next, wait);
    } else if (count_[next_ready] == 0) {
        // Chronological use normally has target >= target[WAIT].  If not,
        // delaying these callbacks until the existing WAIT target is safe;
        // moving them earlier would not be.
        target_[next_ready] = target >= target_[wait] ? target : target_[wait];
        splice_locked(next, next_ready);
    } else {
        // Never move a callback to an earlier target.  If a (normally
        // impossible) out-of-order target arrives, delay the older batch.
        if (target > target_[next_ready]) {
            target_[next_ready] = target;
        }
        splice_locked(next, next_ready);
    }
    return bound;
}

std::size_t rcu_segcblist::advance(gp_seq_t completed)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t done = static_cast<std::size_t>(cb_segment::done);
    const std::size_t wait = static_cast<std::size_t>(cb_segment::wait);
    const std::size_t next_ready = static_cast<std::size_t>(cb_segment::next_ready);

    std::size_t moved = 0;

    const bool wait_due = count_[wait] != 0 && target_[wait] != 0 &&
                          target_[wait] < completed;
    if (wait_due) {
        moved += count_[wait];
        splice_locked(wait, done);
    }

    const bool next_ready_due = count_[next_ready] != 0 &&
                                target_[next_ready] != 0 &&
                                target_[next_ready] < completed;
    // Preserve callback order.  NEXT_READY can only precede WAIT if a
    // caller supplied out-of-order targets; in that case wait for WAIT.
    if (next_ready_due && count_[wait] == 0) {
        moved += count_[next_ready];
        splice_locked(next_ready, done);
    }

    normalize_locked();
    return moved;
}

rcu_head* rcu_segcblist::extract_done(std::size_t* out_count)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t done = static_cast<std::size_t>(cb_segment::done);
    rcu_head* head = head_[done];
    const std::size_t count = count_[done];
    head_[done] = nullptr;
    tail_[done] = nullptr;
    count_[done] = 0;
    target_[done] = 0;
    if (out_count != nullptr) {
        *out_count = count;
    }
    return head;
}

std::size_t rcu_segcblist::invoke_done_cbs()
{
    std::size_t count = 0;
    rcu_head* head = extract_done(&count);
    while (head != nullptr) {
        rcu_head* next = head->next;
        if (head->func != nullptr) {
            head->func(head);
        }
        head = next;
    }
    return count;
}

std::size_t rcu_segcblist::count() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return count_[0] + count_[1] + count_[2] + count_[3];
}

std::size_t rcu_segcblist::segment_count(cb_segment segment) const
{
    const std::size_t index = static_cast<std::size_t>(segment);
    if (index >= kNumCbSegments) {
        throw std::out_of_range("rcu_segcblist::segment_count");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return count_[index];
}

gp_seq_t rcu_segcblist::segment_target(cb_segment segment) const
{
    const std::size_t index = static_cast<std::size_t>(segment);
    if (index >= kNumCbSegments) {
        throw std::out_of_range("rcu_segcblist::segment_target");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return target_[index];
}

bool rcu_segcblist::empty() const
{
    return count() == 0;
}

bool rcu_segcblist::done_empty() const
{
    return segment_count(cb_segment::done) == 0;
}

// ==========================================================================
// rcu_node / rcu_tree
// ==========================================================================

rcu_node* rcu_node::child(std::size_t index) const noexcept
{
    if (index >= children_.size()) {
        return nullptr;
    }
    return children_[index];
}

rcu_tree::rcu_tree(cpu_t cpus, int leaf_fanout, int fanout)
    : cpus_(cpus), leaf_fanout_(leaf_fanout), fanout_(fanout)
{
    if (cpus <= 0) {
        throw std::invalid_argument("rcu_tree: CPU count must be positive");
    }
    if (leaf_fanout <= 0 || leaf_fanout > 64) {
        throw std::invalid_argument("rcu_tree: leaf fanout must be in [1, 64]");
    }
    if (fanout < 2 || fanout > 64) {
        throw std::invalid_argument("rcu_tree: fanout must be in [2, 64]");
    }

    const std::size_t cpu_total = static_cast<std::size_t>(cpus_);
    const std::size_t leaf_total =
        (cpu_total + static_cast<std::size_t>(leaf_fanout_) - 1) /
        static_cast<std::size_t>(leaf_fanout_);

    for (std::size_t leaf_index = 0; leaf_index < leaf_total; ++leaf_index) {
        const cpu_t base = static_cast<cpu_t>(
            leaf_index * static_cast<std::size_t>(leaf_fanout_));
        const int remaining = cpus_ - base;
        const int count = std::min(remaining, leaf_fanout_);
        nodes_.push_back(std::make_unique<rcu_node>());
        rcu_node* node = nodes_.back().get();
        node->level_ = 0;
        node->cpu_base_ = base;
        node->cpu_count_ = count;
        leaves_.push_back(node);
    }

    std::vector<rcu_node*> current = leaves_;
    int next_level = 1;
    while (current.size() > 1) {
        std::vector<rcu_node*> parents;
        const std::size_t step = static_cast<std::size_t>(fanout_);
        for (std::size_t first = 0; first < current.size(); first += step) {
            const std::size_t last = std::min(current.size(), first + step);
            nodes_.push_back(std::make_unique<rcu_node>());
            rcu_node* parent = nodes_.back().get();
            parent->level_ = next_level;
            parent->cpu_base_ = current[first]->cpu_base_;
            int total_cpus = 0;
            for (std::size_t index = first; index < last; ++index) {
                rcu_node* child = current[index];
                child->parent_ = parent;
                child->index_in_parent_ = index - first;
                parent->children_.push_back(child);
                total_cpus += child->cpu_count_;
            }
            parent->cpu_count_ = total_cpus;
            parents.push_back(parent);
        }
        current = parents;
        ++next_level;
    }

    root_ = current.front();
    height_ = next_level;

    level_order_.reserve(nodes_.size());
    for (const std::unique_ptr<rcu_node>& node : nodes_) {
        level_order_.push_back(node.get());
    }
}

rcu_tree::~rcu_tree() = default;

rcu_node* rcu_tree::leaf_for_cpu(cpu_t cpu) const
{
    if (cpu < 0 || cpu >= cpus_) {
        throw std::out_of_range("rcu_tree::leaf_for_cpu");
    }
    const std::size_t leaf_index =
        static_cast<std::size_t>(cpu) / static_cast<std::size_t>(leaf_fanout_);
    return leaves_[leaf_index];
}

std::size_t rcu_tree::local_cpu_index(cpu_t cpu) const
{
    const rcu_node* leaf = leaf_for_cpu(cpu);
    return static_cast<std::size_t>(cpu - leaf->cpu_base_);
}

rcu_node* rcu_tree::node_at(std::size_t index) const noexcept
{
    if (index >= nodes_.size()) {
        return nullptr;
    }
    return nodes_[index].get();
}

// ==========================================================================
// Rcu - construction and thread binding
// ==========================================================================

Rcu::Rcu(const rcu_config& config)
    : tree_(config.cpus, config.leaf_fanout, config.fanout),
      data_(std::make_unique<rcu_data[]>(
          static_cast<std::size_t>(config.cpus))),
      drain_on_synchronize_(config.drain_on_synchronize)
{
    for (cpu_t cpu = 0; cpu < tree_.cpus(); ++cpu) {
        data_[cpu].leaf = tree_.leaf_for_cpu(cpu);
        data_[cpu].leaf_bit = tree_.local_cpu_index(cpu);
        data_[cpu].online.store(true, std::memory_order_release);
    }
}

Rcu::Rcu(cpu_t cpus, int leaf_fanout, int fanout)
    : Rcu(rcu_config{cpus, leaf_fanout, fanout, true})
{
}

Rcu::~Rcu()
{
    if (tls_owner == this) {
        if (tls_read_depth == 0 && tls_sched_depth == 0 &&
            tls_cpu >= 0 && tls_cpu < tree_.cpus()) {
            data_[tls_cpu].attached_threads.fetch_sub(1);
        }
        tls_owner = nullptr;
        tls_cpu = -1;
        tls_read_depth = 0;
        tls_sched_depth = 0;
    }
}

void Rcu::validate_cpu(cpu_t cpu) const
{
    if (cpu < 0 || cpu >= tree_.cpus()) {
        throw std::out_of_range("CPU index out of range");
    }
}

void Rcu::attach_thread(cpu_t cpu)
{
    if (tls_read_depth > 0 || tls_sched_depth > 0) {
        throw std::logic_error("attach_thread called inside a read-side section");
    }

    if (cpu < 0) {
        const cpu_t total = tree_.cpus();
        cpu_t selected = -1;
        const std::uint32_t start =
            auto_cpu_.fetch_add(1, std::memory_order_relaxed);
        for (cpu_t offset = 0; offset < total; ++offset) {
            const cpu_t candidate = static_cast<cpu_t>(
                (start + static_cast<std::uint32_t>(offset)) %
                static_cast<std::uint32_t>(total));
            if (data_[candidate].online.load(std::memory_order_acquire)) {
                selected = candidate;
                break;
            }
        }
        cpu = selected >= 0 ? selected : 0;
    }
    validate_cpu(cpu);

    if (tls_owner == this) {
        if (tls_cpu == cpu) {
            return;
        }
        if (tls_cpu >= 0 && tls_cpu < tree_.cpus()) {
            data_[tls_cpu].attached_threads.fetch_sub(1);
        }
    }
    data_[cpu].attached_threads.fetch_add(1);
    tls_owner = this;
    tls_cpu = cpu;
    tls_read_depth = 0;
    tls_sched_depth = 0;
}

void Rcu::detach_thread()
{
    if (tls_owner != this) {
        return;
    }
    if (tls_read_depth > 0 || tls_sched_depth > 0) {
        throw std::logic_error("detach_thread called inside a read-side section");
    }
    if (tls_cpu >= 0 && tls_cpu < tree_.cpus()) {
        data_[tls_cpu].attached_threads.fetch_sub(1);
    }
    tls_owner = nullptr;
    tls_cpu = -1;
}

cpu_t Rcu::current_cpu() const noexcept
{
    if (tls_owner == this && tls_cpu >= 0 && tls_cpu < tree_.cpus()) {
        return tls_cpu;
    }
    return -1;
}

cpu_t Rcu::ensure_cpu()
{
    if (tls_owner == this && tls_cpu >= 0 && tls_cpu < tree_.cpus()) {
        return tls_cpu;
    }
    attach_thread(-1);
    return tls_cpu;
}

// ==========================================================================
// Reader API
// ==========================================================================

void Rcu::rcu_read_lock()
{
    const cpu_t cpu = ensure_cpu();
    data_[cpu].read_nesting.fetch_add(1, std::memory_order_seq_cst);
    ++tls_read_depth;
}

void Rcu::rcu_read_unlock()
{
    if (tls_owner != this || tls_cpu < 0 || tls_read_depth <= 0) {
        throw std::logic_error("rcu_read_unlock without matching lock");
    }
    const cpu_t cpu = tls_cpu;
    const std::uint32_t previous =
        data_[cpu].read_nesting.fetch_sub(1, std::memory_order_seq_cst);
    if (previous == 0) {
        data_[cpu].read_nesting.fetch_add(1, std::memory_order_seq_cst);
        throw std::logic_error("rcu_read_unlock nesting underflow");
    }
    --tls_read_depth;

    if (tls_read_depth == 0 &&
        data_[cpu].sched_nesting.load(std::memory_order_acquire) == 0) {
        maybe_report_qs(cpu);
    }
}

void Rcu::rcu_read_lock_sched()
{
    const cpu_t cpu = ensure_cpu();
    data_[cpu].sched_nesting.fetch_add(1, std::memory_order_seq_cst);
    ++tls_sched_depth;
}

void Rcu::rcu_read_unlock_sched()
{
    if (tls_owner != this || tls_cpu < 0 || tls_sched_depth <= 0) {
        throw std::logic_error("rcu_read_unlock_sched without matching lock");
    }
    const cpu_t cpu = tls_cpu;
    const std::uint32_t previous =
        data_[cpu].sched_nesting.fetch_sub(1, std::memory_order_seq_cst);
    if (previous == 0) {
        data_[cpu].sched_nesting.fetch_add(1, std::memory_order_seq_cst);
        throw std::logic_error("rcu_read_unlock_sched nesting underflow");
    }
    --tls_sched_depth;

    if (tls_sched_depth == 0 &&
        data_[cpu].read_nesting.load(std::memory_order_acquire) == 0) {
        maybe_report_qs(cpu);
    }
}

bool Rcu::rcu_read_lock_held() const noexcept
{
    return tls_owner == this && tls_read_depth > 0;
}

bool Rcu::rcu_read_lock_sched_held() const noexcept
{
    return tls_owner == this && tls_sched_depth > 0;
}

void Rcu::maybe_report_qs(cpu_t cpu)
{
    if (data_[cpu].read_nesting.load(std::memory_order_acquire) != 0 ||
        data_[cpu].sched_nesting.load(std::memory_order_acquire) != 0) {
        return;
    }
    report_qs(cpu);
}

bool Rcu::rcu_note_context_switch(cpu_t cpu)
{
    if (cpu < 0) {
        cpu = ensure_cpu();
    }
    validate_cpu(cpu);
    if (data_[cpu].read_nesting.load(std::memory_order_acquire) == 0 &&
        data_[cpu].sched_nesting.load(std::memory_order_acquire) == 0) {
        report_qs(cpu);
        return true;
    }
    data_[cpu].deferred_qs.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// ==========================================================================
// Callback registration and execution
// ==========================================================================

void Rcu::call_rcu(cpu_t cpu, rcu_head* head, rcu_callback_t callback)
{
    validate_cpu(cpu);
    if (head == nullptr) {
        throw std::invalid_argument("call_rcu: null callback head");
    }
    if (callback == nullptr) {
        throw std::invalid_argument("call_rcu: null callback function");
    }
    head->next = nullptr;
    head->func = callback;
    data_[cpu].callbacks.enqueue(head);
    callbacks_registered_.fetch_add(1, std::memory_order_relaxed);
}

void Rcu::call_rcu(rcu_head* head, rcu_callback_t callback)
{
    call_rcu(ensure_cpu(), head, callback);
}

std::size_t Rcu::advance_callbacks(cpu_t cpu, gp_seq_t completed)
{
    validate_cpu(cpu);
    return data_[cpu].callbacks.advance(completed);
}

std::size_t Rcu::advance_callbacks(gp_seq_t completed)
{
    std::size_t total = 0;
    for (cpu_t cpu = 0; cpu < tree_.cpus(); ++cpu) {
        total += data_[cpu].callbacks.advance(completed);
    }
    return total;
}

std::size_t Rcu::accelerate_callbacks(cpu_t cpu, gp_seq_t target)
{
    validate_cpu(cpu);
    return data_[cpu].callbacks.accelerate(target);
}

std::size_t Rcu::accelerate_callbacks(gp_seq_t target)
{
    std::size_t total = 0;
    for (cpu_t cpu = 0; cpu < tree_.cpus(); ++cpu) {
        total += data_[cpu].callbacks.accelerate(target);
    }
    return total;
}

rcu_head* Rcu::extract_done_cbs(cpu_t cpu, std::size_t* out_count)
{
    validate_cpu(cpu);
    return data_[cpu].callbacks.extract_done(out_count);
}

std::size_t Rcu::extract_done_cbs(rcu_head** out_chain, std::size_t* out_count)
{
    if (out_chain == nullptr) {
        throw std::invalid_argument("extract_done_cbs: null output chain");
    }
    rcu_head* chain_head = nullptr;
    rcu_head* chain_tail = nullptr;
    std::size_t total = 0;
    for (cpu_t cpu = 0; cpu < tree_.cpus(); ++cpu) {
        std::size_t count = 0;
        rcu_head* part = data_[cpu].callbacks.extract_done(&count);
        if (part == nullptr) {
            continue;
        }
        if (chain_head == nullptr) {
            chain_head = part;
        } else {
            chain_tail->next = part;
        }
        chain_tail = part;
        while (chain_tail->next != nullptr) {
            chain_tail = chain_tail->next;
        }
        total += count;
    }
    *out_chain = chain_head;
    if (out_count != nullptr) {
        *out_count = total;
    }
    return total;
}

void Rcu::invoke_chain(rcu_head* head, std::size_t count)
{
    (void)count;
    while (head != nullptr) {
        rcu_head* next = head->next;
        if (head->func != nullptr) {
            head->func(head);
        }
        callbacks_invoked_.fetch_add(1, std::memory_order_relaxed);
        head = next;
    }
}

std::size_t Rcu::invoke_callbacks(cpu_t cpu)
{
    validate_cpu(cpu);
    std::size_t count = 0;
    rcu_head* head = data_[cpu].callbacks.extract_done(&count);
    invoke_chain(head, count);
    return count;
}

std::size_t Rcu::invoke_all_callbacks()
{
    std::size_t total = 0;
    for (cpu_t cpu = 0; cpu < tree_.cpus(); ++cpu) {
        total += invoke_callbacks(cpu);
    }
    return total;
}

std::size_t Rcu::invoke_callbacks()
{
    return invoke_all_callbacks();
}

// ==========================================================================
// Grace-period engine
// ==========================================================================

void Rcu::init_qsmask_locked()
{
    for (rcu_node* node : tree_.level_order()) {
        cpu_mask_t mask = 0;
        if (node->level_ == 0) {
            for (int local = 0; local < node->cpu_count_; ++local) {
                const cpu_t cpu = node->cpu_base_ + local;
                // Normally offline CPUs are excluded.  If a reader is
                // nevertheless active on one (the caller raced with an
                // offline transition), keep its bit so the grace period
                // cannot end under that reader.
                if (data_[cpu].online.load(std::memory_order_acquire) ||
                    data_[cpu].read_nesting.load(std::memory_order_acquire) !=
                        0 ||
                    data_[cpu].sched_nesting.load(std::memory_order_acquire) !=
                        0) {
                    mask |= cpu_bit(static_cast<std::size_t>(local));
                }
            }
        } else {
            const std::size_t children = node->children_.size();
            for (std::size_t index = 0; index < children; ++index) {
                if (node->children_[index]->qsmask_init_.load(
                        std::memory_order_acquire) != 0) {
                    mask |= cpu_bit(index);
                }
            }
        }
        node->qsmask_init_.store(mask, std::memory_order_release);
        node->qsmask_.store(mask, std::memory_order_release);
    }
}

gp_seq_t Rcu::start_gp()
{
    std::lock_guard<std::mutex> gp_lock(gp_mutex_);

    gp_seq_t current = gp_seq_.load(std::memory_order_acquire);
    if (seq_in_progress(current)) {
        return current;
    }
    if (seq_state(current) != gp_state_t::idle) {
        // Recovery from a torn-down state; preserve the generation.
        current = seq_make(seq_counter(current), gp_state_t::idle);
        gp_seq_.store(current, std::memory_order_release);
    }

    const gp_seq_t generation = seq_counter(current);
    const gp_seq_t active = seq_make(generation, gp_state_t::done_gps);

    {
        std::unique_lock<std::shared_mutex> epoch(epoch_mutex_);
        gp_seq_.store(seq_make(generation, gp_state_t::wait_gps),
                      std::memory_order_release);
        init_qsmask_locked();
        for (rcu_node* node : tree_.level_order()) {
            node->gp_seq_.store(active, std::memory_order_release);
        }
        // Bind callbacks that existed before the grace period became
        // visible.  Callbacks racing with this step land in NEXT and are
        // deferred to the next grace period, which is conservative.
        for (cpu_t cpu = 0; cpu < tree_.cpus(); ++cpu) {
            data_[cpu].callbacks.accelerate(active);
        }
        gp_seq_.store(active, std::memory_order_release);
    }

    // Publish a full ordering point for writers: stores made before the
    // grace period started are visible to readers that begin afterwards.
    // A seq_cst read-modify-write is used instead of atomic_thread_fence
    // because GCC's ThreadSanitizer does not instrument fences.
    gp_event_generation_.fetch_add(0, std::memory_order_seq_cst);
    gp_started_.fetch_add(1, std::memory_order_relaxed);
    return active;
}

bool Rcu::report_qs(cpu_t cpu)
{
    validate_cpu(cpu);
    rcu_data& data = data_[cpu];

    gp_seq_t sequence = gp_seq_.load(std::memory_order_acquire);
    if (!seq_in_progress(sequence)) {
        return false;
    }
    const gp_seq_t generation = seq_counter(sequence);
    if (data.reported_gen.load(std::memory_order_acquire) == generation) {
        return false;
    }

    bool root_zero = false;
    {
        std::shared_lock<std::shared_mutex> epoch(epoch_mutex_);
        sequence = gp_seq_.load(std::memory_order_acquire);
        if (!seq_in_progress(sequence) ||
            seq_counter(sequence) != generation) {
            return false;
        }
        if (data.reported_gen.load(std::memory_order_acquire) == generation) {
            return false;
        }
        // The epoch lock prevents a new grace period from starting while
        // this check and the qsmask update are in progress.  Therefore a
        // reader that starts afterwards necessarily starts after the
        // current grace period became visible and need not be waited for.
        if (data.read_nesting.load(std::memory_order_acquire) != 0 ||
            data.sched_nesting.load(std::memory_order_acquire) != 0) {
            return false;
        }

        rcu_node* node = data.leaf;
        const cpu_mask_t bit = cpu_bit(data.leaf_bit);
        const cpu_mask_t old =
            node->qsmask_.fetch_and(~bit, std::memory_order_acq_rel);
        data.reported_gen.store(generation, std::memory_order_release);

        if ((old & bit) == 0) {
            return false;
        }

        data.qs_reports.fetch_add(1, std::memory_order_relaxed);
        qs_reports_.fetch_add(1, std::memory_order_relaxed);

        if ((old & ~bit) == 0) {
            while (node->parent_ != nullptr) {
                rcu_node* parent = node->parent_;
                const cpu_mask_t parent_bit =
                    cpu_bit(node->index_in_parent_);
                const cpu_mask_t parent_old =
                    parent->qsmask_.fetch_and(~parent_bit,
                                               std::memory_order_acq_rel);
                if ((parent_old & parent_bit) == 0) {
                    break;
                }
                if ((parent_old & ~parent_bit) != 0) {
                    break;
                }
                node = parent;
            }
        }

        if (tree_.root()->qsmask_.load(std::memory_order_acquire) == 0) {
            gp_event_generation_.store(generation + 1,
                                       std::memory_order_release);
            root_zero = true;
        }
    }

    if (root_zero) {
        notify_waiters();
    }
    return true;
}

bool Rcu::report_qs()
{
    return report_qs(ensure_cpu());
}

void Rcu::notify_waiters()
{
    std::lock_guard<std::mutex> lock(wait_mutex_);
    wait_cv_.notify_all();
}

bool Rcu::enter_force_state(gp_seq_t generation)
{
    std::lock_guard<std::mutex> gp_lock(gp_mutex_);
    const gp_seq_t sequence = gp_seq_.load(std::memory_order_acquire);
    if (!seq_in_progress(sequence) ||
        seq_counter(sequence) != generation ||
        seq_state(sequence) != gp_state_t::done_gps) {
        return false;
    }
    gp_seq_.store(seq_make(generation, gp_state_t::wait_fqs),
                  std::memory_order_release);
    return true;
}

std::size_t Rcu::force_quiescent_state()
{
    gp_seq_t sequence = gp_seq_.load(std::memory_order_acquire);
    if (seq_in_progress(sequence)) {
        enter_force_state(seq_counter(sequence));
        sequence = gp_seq_.load(std::memory_order_acquire);
    }
    if (!seq_in_progress(sequence)) {
        return 0;
    }

    std::size_t forced = 0;
    for (cpu_t cpu = 0; cpu < tree_.cpus(); ++cpu) {
        // A CPU outside both read-side nesting domains is in a quiescent
        // state.  Offline and dyntick-idle CPUs in particular cannot run a
        // reader, so a remote report is safe.  An active reader always has
        // a nonzero nesting count and is left alone.
        if (data_[cpu].read_nesting.load(std::memory_order_acquire) != 0 ||
            data_[cpu].sched_nesting.load(std::memory_order_acquire) != 0) {
            continue;
        }
        if (report_qs(cpu)) {
            data_[cpu].forced_qs.fetch_add(1, std::memory_order_relaxed);
            ++forced;
        }
    }
    if (forced != 0) {
        forced_qs_.fetch_add(static_cast<std::uint64_t>(forced),
                             std::memory_order_relaxed);
    }
    return forced;
}

bool Rcu::end_gp()
{
    std::lock_guard<std::mutex> gp_lock(gp_mutex_);
    return end_gp_locked();
}

bool Rcu::end_gp_locked()
{
    const gp_seq_t sequence = gp_seq_.load(std::memory_order_acquire);
    if (!seq_in_progress(sequence)) {
        return false;
    }
    if (tree_.root()->qsmask_.load(std::memory_order_acquire) != 0) {
        return false;
    }

    const gp_seq_t generation = seq_counter(sequence);
    const gp_seq_t completed = seq_make(generation + 1, gp_state_t::idle);
    {
        std::unique_lock<std::shared_mutex> epoch(epoch_mutex_);
        gp_seq_.store(completed, std::memory_order_release);
        for (rcu_node* node : tree_.level_order()) {
            node->gp_seq_.store(completed, std::memory_order_release);
        }
    }

    // The completion point is published before callbacks are advanced;
    // no new callback can be bound to this generation because a new grace
    // period cannot start while gp_mutex_ is held.
    for (cpu_t cpu = 0; cpu < tree_.cpus(); ++cpu) {
        data_[cpu].callbacks.advance(completed);
    }

    completed_generations_.store(generation + 1, std::memory_order_release);
    gp_event_generation_.store(generation + 1, std::memory_order_release);
    gp_completed_.fetch_add(1, std::memory_order_relaxed);
    notify_waiters();
    return true;
}

void Rcu::synchronize_rcu()
{
    if (tls_owner == this &&
        (tls_read_depth > 0 || tls_sched_depth > 0)) {
        throw std::logic_error("synchronize_rcu inside a read-side section");
    }

    const gp_seq_t active = start_gp();
    const gp_seq_t generation = seq_counter(active);

    for (;;) {
        if (completed_generations_.load(std::memory_order_acquire) >
            generation) {
            break;
        }

        const gp_seq_t current = gp_seq_.load(std::memory_order_acquire);
        if (!seq_in_progress(current) ||
            seq_counter(current) != generation) {
            if (completed_generations_.load(std::memory_order_acquire) >
                generation) {
                break;
            }
            // Another thread may be changing state; re-evaluate.
            continue;
        }

        if (tree_.root()->qsmask_.load(std::memory_order_acquire) == 0) {
            if (end_gp()) {
                continue;
            }
        }

        force_quiescent_state();

        std::unique_lock<std::mutex> wait_lock(wait_mutex_);
        if (completed_generations_.load(std::memory_order_acquire) <=
                generation &&
            gp_event_generation_.load(std::memory_order_acquire) <=
                generation) {
            wait_cv_.wait_for(wait_lock, std::chrono::microseconds(200));
        }
    }

    if (drain_on_synchronize_) {
        invoke_all_callbacks();
    }
}

void Rcu::rcu_barrier()
{
    const std::uint64_t target =
        callbacks_registered_.load(std::memory_order_acquire);
    while (callbacks_invoked_.load(std::memory_order_acquire) < target) {
        synchronize_rcu();
        // synchronize_rcu() normally drains, but the barrier must also work
        // when drain_on_synchronize is disabled.
        invoke_all_callbacks();
    }
}

// ==========================================================================
// CPU state and statistics
// ==========================================================================

void Rcu::set_cpu_online(cpu_t cpu, bool online)
{
    validate_cpu(cpu);
    if (!online &&
        (data_[cpu].read_nesting.load(std::memory_order_acquire) != 0 ||
         data_[cpu].sched_nesting.load(std::memory_order_acquire) != 0)) {
        throw std::logic_error(
            "cannot take a CPU offline while it has active readers");
    }
    {
        // Serialize the online flag with qsmask initialization so that a
        // CPU cannot be removed from the mask after it stopped running.
        std::unique_lock<std::shared_mutex> epoch(epoch_mutex_);
        data_[cpu].online.store(online, std::memory_order_release);
    }
    if (!online && gp_in_progress() &&
        data_[cpu].read_nesting.load(std::memory_order_acquire) == 0 &&
        data_[cpu].sched_nesting.load(std::memory_order_acquire) == 0) {
        report_qs(cpu);
    }
}

bool Rcu::cpu_online(cpu_t cpu) const
{
    validate_cpu(cpu);
    return data_[cpu].online.load(std::memory_order_acquire);
}

void Rcu::set_dyntick_idle(cpu_t cpu, bool idle)
{
    validate_cpu(cpu);
    data_[cpu].dyntick_idle.store(idle, std::memory_order_release);
    if (idle && gp_in_progress() &&
        data_[cpu].read_nesting.load(std::memory_order_acquire) == 0 &&
        data_[cpu].sched_nesting.load(std::memory_order_acquire) == 0) {
        report_qs(cpu);
    }
}

bool Rcu::dyntick_idle(cpu_t cpu) const
{
    validate_cpu(cpu);
    return data_[cpu].dyntick_idle.load(std::memory_order_acquire);
}

int Rcu::read_lock_nesting(cpu_t cpu) const
{
    validate_cpu(cpu);
    return static_cast<int>(data_[cpu].read_nesting.load(
        std::memory_order_acquire));
}

int Rcu::sched_lock_nesting(cpu_t cpu) const
{
    validate_cpu(cpu);
    return static_cast<int>(data_[cpu].sched_nesting.load(
        std::memory_order_acquire));
}

rcu_stats Rcu::stats() const
{
    rcu_stats result;
    result.gp_started = gp_started_.load(std::memory_order_relaxed);
    result.gp_completed = gp_completed_.load(std::memory_order_relaxed);
    result.qs_reports = qs_reports_.load(std::memory_order_relaxed);
    result.forced_qs = forced_qs_.load(std::memory_order_relaxed);
    result.callbacks_registered =
        callbacks_registered_.load(std::memory_order_relaxed);
    result.callbacks_invoked =
        callbacks_invoked_.load(std::memory_order_relaxed);
    const std::uint64_t registered = result.callbacks_registered;
    const std::uint64_t invoked = result.callbacks_invoked;
    result.callbacks_pending = registered >= invoked ? registered - invoked : 0;
    result.current_gp_seq = gp_seq();
    return result;
}

rcu_cpu_stats Rcu::cpu_stats(cpu_t cpu) const
{
    validate_cpu(cpu);
    rcu_cpu_stats result;
    result.read_nesting = static_cast<int>(
        data_[cpu].read_nesting.load(std::memory_order_acquire));
    result.sched_nesting = static_cast<int>(
        data_[cpu].sched_nesting.load(std::memory_order_acquire));
    result.online = data_[cpu].online.load(std::memory_order_acquire);
    result.dyntick_idle =
        data_[cpu].dyntick_idle.load(std::memory_order_acquire);
    result.attached_threads =
        data_[cpu].attached_threads.load(std::memory_order_acquire);
    result.qs_reports = data_[cpu].qs_reports.load(std::memory_order_relaxed);
    result.forced_qs = data_[cpu].forced_qs.load(std::memory_order_relaxed);
    result.deferred_qs =
        data_[cpu].deferred_qs.load(std::memory_order_relaxed);
    result.pending_callbacks = data_[cpu].callbacks.count();
    return result;
}

} // namespace tree_rcu
