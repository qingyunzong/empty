#ifndef TREE_RCU_TREE_RCU_HPP
#define TREE_RCU_TREE_RCU_HPP

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <vector>

namespace tree_rcu {

// --------------------------------------------------------------------------
// Grace-period sequence encoding.
//
// The low two bits hold the state of the current grace period and the
// remaining bits hold a generation counter.  A complete grace period
// advances the counter by one, so four consecutive values are consumed
// (idle, wait-for-sequence, in-progress, waiting-for-force-QS).
// --------------------------------------------------------------------------
using gp_seq_t = std::uint64_t;
using cpu_t = int;
using cpu_mask_t = std::uint64_t;

constexpr gp_seq_t kSeqCtrShift = 2;
constexpr gp_seq_t kSeqStateMask = (gp_seq_t{1} << kSeqCtrShift) - gp_seq_t{1};

enum class gp_state_t : gp_seq_t {
    idle = 0,
    wait_gps = 1,
    done_gps = 2,
    wait_fqs = 3
};

constexpr gp_seq_t seq_counter(gp_seq_t seq) noexcept
{
    return seq >> kSeqCtrShift;
}

constexpr gp_state_t seq_state(gp_seq_t seq) noexcept
{
    return static_cast<gp_state_t>(seq & kSeqStateMask);
}

constexpr gp_seq_t seq_make(gp_seq_t counter, gp_state_t state) noexcept
{
    return (counter << kSeqCtrShift) | static_cast<gp_seq_t>(state);
}

constexpr bool seq_in_progress(gp_seq_t seq) noexcept
{
    const gp_state_t state = seq_state(seq);
    return state == gp_state_t::done_gps || state == gp_state_t::wait_fqs;
}

// --------------------------------------------------------------------------
// Intrusive RCU callback head.  A callback is invoked with a pointer to
// the head after the grace period that protects its object has elapsed.
// Embedding the head as the first member of a structure is the usual
// container_of() pattern.
// --------------------------------------------------------------------------
struct rcu_head {
    rcu_head* next = nullptr;
    void (*func)(rcu_head*) = nullptr;
};

using rcu_callback_t = void (*)(rcu_head*);

enum class cb_segment : std::size_t {
    done = 0,
    wait = 1,
    next_ready = 2,
    next = 3
};

constexpr std::size_t kNumCbSegments = 4;
inline constexpr std::size_t RCU_DONE_TAIL = 0;
inline constexpr std::size_t RCU_WAIT_TAIL = 1;
inline constexpr std::size_t RCU_NEXT_READY_TAIL = 2;
inline constexpr std::size_t RCU_NEXT_TAIL = 3;

// --------------------------------------------------------------------------
// Four-segment callback list.
//
//   DONE       callbacks whose grace period is complete and may run.
//   WAIT       callbacks bound to the grace period named by target(WAIT).
//   NEXT_READY callbacks bound to a later grace period target.
//   NEXT       newly enqueued callbacks, not yet bound to a grace period.
//
// Segments own list fragments.  advance() and accelerate() splice list
// fragments instead of copying callback objects, and extract_done() detaches
// the whole DONE segment in O(1).
// --------------------------------------------------------------------------
class rcu_segcblist {
public:
    rcu_segcblist() = default;
    rcu_segcblist(const rcu_segcblist&) = delete;
    rcu_segcblist& operator=(const rcu_segcblist&) = delete;
    rcu_segcblist(rcu_segcblist&&) = delete;
    rcu_segcblist& operator=(rcu_segcblist&&) = delete;
    ~rcu_segcblist() = default;

    // Append a callback to the unbound NEXT segment.  The caller must not
    // already have the same head on another list.
    void enqueue(rcu_head* head);

    // Bind all callbacks currently in NEXT to target.  If WAIT is empty they
    // become WAIT callbacks, otherwise they are placed in NEXT_READY.  The
    // segment target is never moved earlier than an existing target.
    // Returns the number of callbacks bound (zero for an empty NEXT).
    std::size_t accelerate(gp_seq_t target);

    // A grace period described by completed has elapsed.  Move every segment
    // whose target is strictly older than completed into DONE with splice
    // operations, then compact empty segments.  Returns the number of
    // callbacks newly made ready.
    std::size_t advance(gp_seq_t completed);

    // Detach the complete DONE segment and return its head.  The returned
    // chain is owned by the caller.  out_count receives the callback count.
    rcu_head* extract_done(std::size_t* out_count = nullptr);
    rcu_head* extract_done_cbs(std::size_t* out_count = nullptr)
    {
        return extract_done(out_count);
    }
    std::size_t invoke_done_cbs();

    std::size_t count() const;
    std::size_t segment_count(cb_segment segment) const;
    gp_seq_t segment_target(cb_segment segment) const;
    bool empty() const;
    bool done_empty() const;

private:
    void splice_locked(std::size_t from, std::size_t to);
    void normalize_locked();

    mutable std::mutex mutex_;
    rcu_head* head_[kNumCbSegments] = {nullptr, nullptr, nullptr, nullptr};
    rcu_head* tail_[kNumCbSegments] = {nullptr, nullptr, nullptr, nullptr};
    gp_seq_t target_[kNumCbSegments] = {0, 0, 0, 0};
    std::size_t count_[kNumCbSegments] = {0, 0, 0, 0};
};

inline void rcu_segcblist_enqueue(rcu_segcblist& list, rcu_head* head)
{
    list.enqueue(head);
}

inline std::size_t rcu_segcblist_accelerate(rcu_segcblist& list,
                                             gp_seq_t target)
{
    return list.accelerate(target);
}

inline std::size_t rcu_segcblist_advance(rcu_segcblist& list,
                                         gp_seq_t completed)
{
    return list.advance(completed);
}

inline rcu_head* rcu_segcblist_extract_done_cbs(
    rcu_segcblist& list, std::size_t* out_count = nullptr)
{
    return list.extract_done(out_count);
}

inline std::size_t rcu_segcblist_invoke_done_cbs(rcu_segcblist& list)
{
    return list.invoke_done_cbs();
}

// --------------------------------------------------------------------------
// Merge-tree node.  Leaf nodes represent a contiguous range of CPUs; a
// leaf's qsmask bit i belongs to local CPU i.  Interior nodes represent
// children; bit i belongs to child i.  A set bit means that subtree has
// not yet reported a quiescent state for the current grace period.
// --------------------------------------------------------------------------
class rcu_node {
public:
    rcu_node() = default;
    rcu_node(const rcu_node&) = delete;
    rcu_node& operator=(const rcu_node&) = delete;
    rcu_node(rcu_node&&) = delete;
    rcu_node& operator=(rcu_node&&) = delete;
    ~rcu_node() = default;

    int level() const noexcept { return level_; }
    cpu_t cpu_base() const noexcept { return cpu_base_; }
    int cpu_count() const noexcept { return cpu_count_; }
    std::size_t child_count() const noexcept { return children_.size(); }
    rcu_node* child(std::size_t index) const noexcept;
    rcu_node* parent() const noexcept { return parent_; }
    std::size_t index_in_parent() const noexcept { return index_in_parent_; }

    cpu_mask_t qsmask() const noexcept { return qsmask_.load(std::memory_order_acquire); }
    cpu_mask_t qsmask_init() const noexcept { return qsmask_init_.load(std::memory_order_acquire); }
    gp_seq_t gp_seq() const noexcept { return gp_seq_.load(std::memory_order_acquire); }

private:
    friend class rcu_tree;
    friend class Rcu;

    int level_ = 0;
    cpu_t cpu_base_ = 0;
    int cpu_count_ = 0;
    rcu_node* parent_ = nullptr;
    std::size_t index_in_parent_ = 0;
    std::vector<rcu_node*> children_;
    std::atomic<cpu_mask_t> qsmask_{0};
    std::atomic<cpu_mask_t> qsmask_init_{0};
    std::atomic<gp_seq_t> gp_seq_{0};
};

// --------------------------------------------------------------------------
// Structural merge tree.  Construction is single-threaded; afterwards the
// topology is immutable and may be read concurrently.
// --------------------------------------------------------------------------
class rcu_tree {
public:
    explicit rcu_tree(cpu_t cpus, int leaf_fanout = 4, int fanout = 4);
    rcu_tree(const rcu_tree&) = delete;
    rcu_tree& operator=(const rcu_tree&) = delete;
    ~rcu_tree();

    cpu_t cpus() const noexcept { return cpus_; }
    int height() const noexcept { return height_; }
    int leaf_fanout() const noexcept { return leaf_fanout_; }
    int fanout() const noexcept { return fanout_; }

    rcu_node* root() const noexcept { return root_; }
    rcu_node* leaf_for_cpu(cpu_t cpu) const;
    std::size_t local_cpu_index(cpu_t cpu) const;
    std::size_t node_count() const noexcept { return nodes_.size(); }
    rcu_node* node_at(std::size_t index) const noexcept;
    const std::vector<rcu_node*>& level_order() const noexcept { return level_order_; }

private:
    cpu_t cpus_ = 0;
    int leaf_fanout_ = 0;
    int fanout_ = 0;
    int height_ = 0;
    rcu_node* root_ = nullptr;
    std::vector<std::unique_ptr<rcu_node>> nodes_;
    std::vector<rcu_node*> leaves_;
    std::vector<rcu_node*> level_order_;
};

struct rcu_config {
    cpu_t cpus = 1;
    int leaf_fanout = 4;
    int fanout = 4;
    bool drain_on_synchronize = true;
};

struct rcu_stats {
    std::uint64_t gp_started = 0;
    std::uint64_t gp_completed = 0;
    std::uint64_t qs_reports = 0;
    std::uint64_t forced_qs = 0;
    std::uint64_t callbacks_registered = 0;
    std::uint64_t callbacks_invoked = 0;
    std::uint64_t callbacks_pending = 0;
    gp_seq_t current_gp_seq = 0;
};

struct rcu_cpu_stats {
    int read_nesting = 0;
    int sched_nesting = 0;
    bool online = false;
    bool dyntick_idle = false;
    int attached_threads = 0;
    std::uint64_t qs_reports = 0;
    std::uint64_t forced_qs = 0;
    std::uint64_t deferred_qs = 0;
    std::size_t pending_callbacks = 0;
};

// --------------------------------------------------------------------------
// The RCU instance.  One instance owns one merge tree and a set of
// per-CPU callback lists.
// --------------------------------------------------------------------------
class Rcu {
public:
    explicit Rcu(const rcu_config& config);
    explicit Rcu(cpu_t cpus, int leaf_fanout = 4, int fanout = 4);
    Rcu(const Rcu&) = delete;
    Rcu& operator=(const Rcu&) = delete;
    ~Rcu();

    // ---- reader API ------------------------------------------------------
    void rcu_read_lock();
    void rcu_read_unlock();
    void rcu_read_lock_sched();
    void rcu_read_unlock_sched();
    bool rcu_read_lock_held() const noexcept;
    bool rcu_read_lock_sched_held() const noexcept;

    // A context switch outside a read-side critical section is a
    // quiescent state.  One inside a read-side section is a deferred
    // quiescent state: it is counted but cannot be reported until the
    // nesting counters reach zero.
    bool rcu_note_context_switch(cpu_t cpu = -1);

    // ---- thread / CPU binding -------------------------------------------
    void attach_thread(cpu_t cpu = -1);
    void detach_thread();
    cpu_t current_cpu() const noexcept;
    cpu_t cpu_count() const noexcept { return tree_.cpus(); }

    // ---- callback registration and execution ----------------------------
    void call_rcu(rcu_head* head, rcu_callback_t callback);
    void call_rcu(cpu_t cpu, rcu_head* head, rcu_callback_t callback);

    std::size_t advance_callbacks(gp_seq_t completed);
    std::size_t advance_callbacks(cpu_t cpu, gp_seq_t completed);
    std::size_t accelerate_callbacks(gp_seq_t target);
    std::size_t accelerate_callbacks(cpu_t cpu, gp_seq_t target);

    rcu_head* extract_done_cbs(cpu_t cpu, std::size_t* out_count = nullptr);
    std::size_t extract_done_cbs(rcu_head** out_chain, std::size_t* out_count = nullptr);
    std::size_t invoke_callbacks(cpu_t cpu);
    std::size_t invoke_callbacks();

    // ---- grace-period engine --------------------------------------------
    gp_seq_t start_gp();
    bool report_qs(cpu_t cpu);
    bool report_qs();
    bool end_gp();
    std::size_t force_quiescent_state();

    // Start (or join) a grace period and block until it ends.  With
    // drain_on_synchronize enabled, ready callbacks are also executed
    // before this function returns.
    void synchronize_rcu();

    // Wait until every callback registered before this call has executed.
    // Callbacks registered concurrently are not part of the snapshot.
    void rcu_barrier();

    gp_seq_t gp_seq() const noexcept { return gp_seq_.load(std::memory_order_acquire); }
    gp_state_t gp_state() const noexcept { return seq_state(gp_seq()); }
    bool gp_in_progress() const noexcept { return seq_in_progress(gp_seq()); }

    // ---- CPU state -------------------------------------------------------
    void set_cpu_online(cpu_t cpu, bool online);
    bool cpu_online(cpu_t cpu) const;
    void set_dyntick_idle(cpu_t cpu, bool idle);
    bool dyntick_idle(cpu_t cpu) const;
    int read_lock_nesting(cpu_t cpu) const;
    int sched_lock_nesting(cpu_t cpu) const;

    rcu_stats stats() const;
    rcu_cpu_stats cpu_stats(cpu_t cpu) const;
    rcu_node* root_node() const noexcept { return tree_.root(); }
    const rcu_tree& tree() const noexcept { return tree_; }

private:
    struct rcu_data {
        rcu_node* leaf = nullptr;
        std::size_t leaf_bit = 0;
        std::atomic<std::uint32_t> read_nesting{0};
        std::atomic<std::uint32_t> sched_nesting{0};
        std::atomic<bool> online{true};
        std::atomic<bool> dyntick_idle{false};
        std::atomic<gp_seq_t> reported_gen{~gp_seq_t{0}};
        std::atomic<int> attached_threads{0};
        std::atomic<std::uint64_t> qs_reports{0};
        std::atomic<std::uint64_t> forced_qs{0};
        std::atomic<std::uint64_t> deferred_qs{0};
        rcu_segcblist callbacks;
    };

    void validate_cpu(cpu_t cpu) const;
    cpu_t ensure_cpu();
    void maybe_report_qs(cpu_t cpu);
    bool end_gp_locked();
    bool enter_force_state(gp_seq_t generation);
    void init_qsmask_locked();
    void notify_waiters();
    void invoke_chain(rcu_head* head, std::size_t count);
    std::size_t invoke_all_callbacks();

    rcu_tree tree_;
    std::unique_ptr<rcu_data[]> data_;
    std::atomic<std::uint32_t> auto_cpu_{0};

    std::mutex gp_mutex_;
    std::shared_mutex epoch_mutex_;
    std::atomic<gp_seq_t> gp_seq_{0};
    std::atomic<std::uint64_t> completed_generations_{0};
    std::atomic<std::uint64_t> gp_event_generation_{0};

    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;

    std::atomic<std::uint64_t> gp_started_{0};
    std::atomic<std::uint64_t> gp_completed_{0};
    std::atomic<std::uint64_t> qs_reports_{0};
    std::atomic<std::uint64_t> forced_qs_{0};
    std::atomic<std::uint64_t> callbacks_registered_{0};
    std::atomic<std::uint64_t> callbacks_invoked_{0};

    bool drain_on_synchronize_ = true;
};

// Convenience free functions for users that prefer an explicit instance.
inline void rcu_read_lock(Rcu& rcu) { rcu.rcu_read_lock(); }
inline void rcu_read_unlock(Rcu& rcu) { rcu.rcu_read_unlock(); }
inline void call_rcu(Rcu& rcu, rcu_head* head, rcu_callback_t callback)
{
    rcu.call_rcu(head, callback);
}
inline void synchronize_rcu(Rcu& rcu) { rcu.synchronize_rcu(); }
inline bool rcu_quiescent_state(Rcu& rcu, cpu_t cpu = -1)
{
    return cpu >= 0 ? rcu.report_qs(cpu) : rcu.report_qs();
}
inline std::size_t rcu_force_quiescent_state(Rcu& rcu)
{
    return rcu.force_quiescent_state();
}
inline void rcu_barrier(Rcu& rcu) { rcu.rcu_barrier(); }

using RcuHead = rcu_head;
using RcuCallback = rcu_callback_t;
using RcuSegCbList = rcu_segcblist;
using RcuNode = rcu_node;
using RcuTree = rcu_tree;
using RcuConfig = rcu_config;
using RcuStats = rcu_stats;
using RcuCpuStats = rcu_cpu_stats;
using GpSeq = gp_seq_t;
using GpState = gp_state_t;
using CbSegment = cb_segment;
using TreeRcu = Rcu;

} // namespace tree_rcu

#endif
