#include "tree_rcu/tree_rcu.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rcu = tree_rcu;

namespace {

int g_failures = 0;

void check(bool condition, const char* expression, const char* file, int line)
{
    if (!condition) {
        std::cerr << "FAIL: " << expression << " at " << file << ':'
                  << line << '\n';
        ++g_failures;
    }
}

#define CHECK(expression) \
    check((expression), #expression, __FILE__, __LINE__)

struct PlainHead : rcu::rcu_head {
    int id = 0;
    std::atomic<int>* counter = nullptr;
};

void plain_callback(rcu::rcu_head* head)
{
    PlainHead* plain = static_cast<PlainHead*>(head);
    if (plain->counter != nullptr) {
        plain->counter->fetch_add(1, std::memory_order_relaxed);
    }
}

std::mutex g_order_mutex;
std::vector<int> g_order;

void order_callback(rcu::rcu_head* head)
{
    PlainHead* plain = static_cast<PlainHead*>(head);
    std::lock_guard<std::mutex> lock(g_order_mutex);
    g_order.push_back(plain->id);
}

void test_segcblist_segments()
{
    rcu::rcu_segcblist list;
    PlainHead a{};
    PlainHead b{};
    PlainHead c{};
    a.id = 1;
    b.id = 2;
    c.id = 3;

    list.enqueue(&a);
    list.enqueue(&b);
    list.enqueue(&c);
    CHECK(list.segment_count(rcu::cb_segment::next) == 3);
    CHECK(list.segment_count(rcu::cb_segment::wait) == 0);
    CHECK(list.segment_target(rcu::cb_segment::next) == 0);

    const rcu::gp_seq_t first_gp = rcu::seq_make(0, rcu::gp_state_t::done_gps);
    const std::size_t bound = list.accelerate(first_gp);
    CHECK(bound == 3);
    CHECK(list.segment_count(rcu::cb_segment::wait) == 3);
    CHECK(list.segment_count(rcu::cb_segment::next) == 0);
    CHECK(list.segment_target(rcu::cb_segment::wait) == first_gp);

    const std::size_t moved =
        list.advance(rcu::seq_make(1, rcu::gp_state_t::idle));
    CHECK(moved == 3);
    CHECK(list.segment_count(rcu::cb_segment::done) == 3);
    CHECK(list.segment_count(rcu::cb_segment::wait) == 0);
    CHECK(list.segment_target(rcu::cb_segment::wait) == 0);

    rcu::rcu_head* chain = list.extract_done();
    std::size_t extracted = 0;
    while (chain != nullptr) {
        rcu::rcu_head* next = chain->next;
        ++extracted;
        chain = next;
    }
    CHECK(extracted == 3);
    CHECK(list.empty());
}

void test_segcblist_two_bound_segments()
{
    rcu::rcu_segcblist list;
    PlainHead a{};
    PlainHead b{};
    PlainHead c{};
    a.id = 1;
    b.id = 2;
    c.id = 3;

    list.enqueue(&a);
    CHECK(list.accelerate(rcu::seq_make(0, rcu::gp_state_t::done_gps)) == 1);
    list.enqueue(&b);
    list.enqueue(&c);
    CHECK(list.accelerate(rcu::seq_make(1, rcu::gp_state_t::done_gps)) == 2);

    CHECK(list.segment_count(rcu::cb_segment::wait) == 1);
    CHECK(list.segment_count(rcu::cb_segment::next_ready) == 2);
    CHECK(list.segment_target(rcu::cb_segment::wait) ==
          rcu::seq_make(0, rcu::gp_state_t::done_gps));
    CHECK(list.segment_target(rcu::cb_segment::next_ready) ==
          rcu::seq_make(1, rcu::gp_state_t::done_gps));

    // Completing the first GP makes only "a" ready.
    CHECK(list.advance(rcu::seq_make(1, rcu::gp_state_t::idle)) == 1);
    CHECK(list.segment_count(rcu::cb_segment::done) == 1);
    CHECK(list.segment_count(rcu::cb_segment::wait) == 2);
    CHECK(list.segment_target(rcu::cb_segment::wait) ==
          rcu::seq_make(1, rcu::gp_state_t::done_gps));

    std::size_t count = 0;
    rcu::rcu_head* chain = list.extract_done(&count);
    CHECK(count == 1);
    CHECK(chain == &a);
    CHECK(a.next == nullptr);

    // Completing the second GP makes "b" then "c" ready.
    CHECK(list.advance(rcu::seq_make(2, rcu::gp_state_t::idle)) == 2);
    chain = list.extract_done(&count);
    CHECK(count == 2);
    CHECK(chain == &b);
    CHECK(b.next == &c);
    CHECK(c.next == nullptr);
}

void test_tree_shape_and_cascade()
{
    rcu::rcu_tree tree(16, 4, 4);
    CHECK(tree.cpus() == 16);
    CHECK(tree.height() == 2);
    CHECK(tree.node_count() == 5);
    CHECK(tree.root()->child_count() == 4);
    CHECK(tree.leaf_for_cpu(0)->cpu_base() == 0);
    CHECK(tree.leaf_for_cpu(5)->cpu_base() == 4);
    CHECK(tree.local_cpu_index(5) == 1);

    rcu::Rcu rcu_obj(16, 4, 4);
    rcu_obj.attach_thread(0);
    const rcu::gp_seq_t active = rcu_obj.start_gp();
    CHECK(rcu_obj.gp_state() == rcu::gp_state_t::done_gps);
    CHECK(rcu::seq_counter(active) == 0);
    CHECK(rcu_obj.root_node()->qsmask() == 0xFu);

    for (int cpu = 0; cpu < 4; ++cpu) {
        CHECK(rcu_obj.report_qs(cpu));
    }
    CHECK(rcu_obj.root_node()->qsmask() == 0xEu);
    CHECK(rcu_obj.end_gp() == false);

    for (int cpu = 4; cpu < 8; ++cpu) {
        CHECK(rcu_obj.report_qs(cpu));
    }
    CHECK(rcu_obj.root_node()->qsmask() == 0xCu);

    for (int cpu = 8; cpu < 12; ++cpu) {
        CHECK(rcu_obj.report_qs(cpu));
    }
    CHECK(rcu_obj.root_node()->qsmask() == 0x8u);

    for (int cpu = 12; cpu < 16; ++cpu) {
        CHECK(rcu_obj.report_qs(cpu));
    }
    CHECK(rcu_obj.root_node()->qsmask() == 0u);
    CHECK(rcu_obj.end_gp());
    CHECK(rcu_obj.gp_state() == rcu::gp_state_t::idle);
    CHECK(rcu_obj.gp_seq() == rcu::seq_make(1, rcu::gp_state_t::idle));
}

void test_deep_tree()
{
    rcu::rcu_tree tree(64, 4, 4);
    CHECK(tree.height() == 3);
    CHECK(tree.node_count() == 21);
    CHECK(tree.root()->level() == 2);
    CHECK(tree.root()->child_count() == 4);
    rcu::rcu_node* middle = tree.root()->child(0);
    CHECK(middle != nullptr);
    CHECK(middle->level() == 1);
    CHECK(middle->child_count() == 4);
    CHECK(middle->child(0)->level() == 0);
    CHECK(middle->child(0)->cpu_base() == 0);
    CHECK(middle->child(3)->cpu_base() == 12);
    CHECK(tree.leaf_for_cpu(63)->cpu_base() == 60);
    CHECK(tree.local_cpu_index(63) == 3);
}

void test_callback_order_and_statistics()
{
    rcu::Rcu rcu_obj(8, 4, 4);
    rcu_obj.attach_thread(0);

    {
        std::lock_guard<std::mutex> lock(g_order_mutex);
        g_order.clear();
    }

    std::array<PlainHead, 64> heads{};
    for (int index = 0; index < 64; ++index) {
        heads[static_cast<std::size_t>(index)].id = index;
        rcu_obj.call_rcu(&heads[static_cast<std::size_t>(index)],
                         order_callback);
    }
    CHECK(rcu_obj.stats().callbacks_registered == 64);
    CHECK(rcu_obj.stats().callbacks_pending == 64);

    rcu_obj.synchronize_rcu();

    const rcu::rcu_stats stats = rcu_obj.stats();
    CHECK(stats.callbacks_invoked == 64);
    CHECK(stats.callbacks_pending == 0);
    CHECK(stats.gp_completed >= 1);

    std::lock_guard<std::mutex> lock(g_order_mutex);
    CHECK(g_order.size() == 64);
    for (int index = 0; index < 64; ++index) {
        CHECK(g_order[static_cast<std::size_t>(index)] == index);
    }
}

void test_offline_cpu_does_not_block()
{
    rcu::Rcu rcu_obj(8, 4, 4);
    rcu_obj.attach_thread(0);
    rcu_obj.set_cpu_online(7, false);

    CHECK(rcu_obj.start_gp() != 0);
    CHECK(rcu_obj.root_node()->qsmask() == 0x3u);
    for (int cpu = 0; cpu < 7; ++cpu) {
        CHECK(rcu_obj.report_qs(cpu));
    }
    CHECK(rcu_obj.root_node()->qsmask() == 0u);
    CHECK(rcu_obj.end_gp());

    // Offline transition in the middle of a grace period reports remotely.
    rcu_obj.set_cpu_online(7, true);
    CHECK(rcu_obj.start_gp() != 0);
    CHECK(rcu_obj.root_node()->qsmask() == 0x3u);
    rcu_obj.set_cpu_online(7, false);
    for (int cpu = 0; cpu < 7; ++cpu) {
        rcu_obj.report_qs(cpu);
    }
    CHECK(rcu_obj.root_node()->qsmask() == 0u);
    CHECK(rcu_obj.end_gp());
}

void test_dyntick_idle_force_qs()
{
    rcu::Rcu rcu_obj(8, 4, 4);
    rcu_obj.attach_thread(0);
    rcu_obj.set_dyntick_idle(7, true);

    CHECK(rcu_obj.start_gp() != 0);
    CHECK(rcu_obj.root_node()->qsmask() == 0x3u);
    for (int cpu = 0; cpu < 7; ++cpu) {
        CHECK(rcu_obj.report_qs(cpu));
    }
    CHECK(rcu_obj.root_node()->qsmask() == 0x2u);
    CHECK(rcu_obj.end_gp() == false);

    const std::size_t forced = rcu_obj.force_quiescent_state();
    CHECK(forced >= 1);
    CHECK(rcu_obj.root_node()->qsmask() == 0u);
    CHECK(rcu_obj.end_gp());
    CHECK(rcu_obj.stats().forced_qs >= 1);
    CHECK(rcu_obj.cpu_stats(7).forced_qs >= 1);
}

void test_nested_read_locks()
{
    rcu::Rcu rcu_obj(1, 1, 4);
    rcu_obj.attach_thread(0);
    CHECK(rcu_obj.start_gp() != 0);

    rcu_obj.rcu_read_lock();
    rcu_obj.rcu_read_lock();
    CHECK(rcu_obj.rcu_read_lock_held());
    CHECK(rcu_obj.read_lock_nesting(0) == 2);

    rcu_obj.rcu_read_unlock();
    CHECK(rcu_obj.read_lock_nesting(0) == 1);
    CHECK(rcu_obj.end_gp() == false);
    rcu_obj.rcu_read_unlock();
    CHECK(rcu_obj.read_lock_nesting(0) == 0);
    CHECK(rcu_obj.root_node()->qsmask() == 0u);
    CHECK(rcu_obj.end_gp());

    // Scheduler nesting is a second, independent read-side domain.
    CHECK(rcu_obj.start_gp() != 0);
    rcu_obj.rcu_read_lock_sched();
    rcu_obj.rcu_read_lock_sched();
    CHECK(rcu_obj.rcu_read_lock_sched_held());
    CHECK(rcu_obj.sched_lock_nesting(0) == 2);
    rcu_obj.rcu_read_unlock_sched();
    CHECK(rcu_obj.end_gp() == false);
    rcu_obj.rcu_read_unlock_sched();
    CHECK(rcu_obj.sched_lock_nesting(0) == 0);
    CHECK(rcu_obj.end_gp());

    // A context switch outside a read-side section is a quiescent state.
    CHECK(rcu_obj.start_gp() != 0);
    CHECK(rcu_obj.rcu_note_context_switch() == true);
    CHECK(rcu_obj.root_node()->qsmask() == 0u);
    CHECK(rcu_obj.end_gp());

    // A context switch inside a read-side section is deferred.
    CHECK(rcu_obj.start_gp() != 0);
    rcu_obj.rcu_read_lock();
    CHECK(rcu_obj.rcu_note_context_switch() == false);
    CHECK(rcu_obj.cpu_stats(0).deferred_qs == 1);
    CHECK(rcu_obj.end_gp() == false);
    rcu_obj.rcu_read_unlock();
    CHECK(rcu_obj.end_gp());
}

void test_call_rcu_during_gp_defers_to_next()
{
    rcu::Rcu rcu_obj(1, 1, 2);
    rcu_obj.attach_thread(0);
    std::atomic<int> invoked{0};
    PlainHead head{};
    head.counter = &invoked;

    CHECK(rcu_obj.start_gp() != 0);
    // Registered while a grace period is active: it must not become
    // eligible when that grace period ends.
    rcu_obj.call_rcu(&head, plain_callback);
    CHECK(rcu_obj.report_qs(0));
    CHECK(rcu_obj.end_gp());
    CHECK(rcu_obj.stats().callbacks_pending == 1);
    CHECK(rcu_obj.extract_done_cbs(0) == nullptr);

    // The next grace period accelerates the deferred callback.
    CHECK(rcu_obj.start_gp() != 0);
    CHECK(rcu_obj.report_qs(0));
    CHECK(rcu_obj.end_gp());
    const std::size_t executed = rcu_obj.invoke_callbacks(0);
    CHECK(executed == 1);
    CHECK(invoked.load() == 1);
    CHECK(rcu_obj.stats().callbacks_pending == 0);
}

void test_force_respects_active_reader()
{
    rcu::Rcu rcu_obj(2, 2, 2);
    rcu_obj.attach_thread(0);
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};

    std::thread reader([&rcu_obj, &entered, &release]() {
        rcu_obj.attach_thread(1);
        rcu_obj.rcu_read_lock();
        entered.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        rcu_obj.rcu_read_unlock();
    });

    CHECK(rcu_obj.start_gp() != 0);
    CHECK(rcu_obj.report_qs(0));
    while (!entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    CHECK(rcu_obj.root_node()->qsmask() == 0x2u);
    rcu_obj.force_quiescent_state();
    CHECK(rcu_obj.root_node()->qsmask() == 0x2u);
    CHECK(rcu_obj.end_gp() == false);

    release.store(true, std::memory_order_release);
    reader.join();
    CHECK(rcu_obj.cpu_stats(1).qs_reports >= 1);
    CHECK(rcu_obj.root_node()->qsmask() == 0u);
    CHECK(rcu_obj.end_gp());
}

void test_barrier_flushes_deferred_callbacks()
{
    rcu::Rcu rcu_obj(1, 1, 2);
    rcu_obj.attach_thread(0);
    std::atomic<int> invoked{0};
    PlainHead head{};
    head.counter = &invoked;

    CHECK(rcu_obj.start_gp() != 0);
    rcu_obj.call_rcu(&head, plain_callback);
    // The callback was registered after the current GP started.  A barrier
    // must not return until a later GP accelerates and executes it.
    rcu_obj.rcu_barrier();
    CHECK(invoked.load() == 1);
    CHECK(rcu_obj.stats().callbacks_pending == 0);
    CHECK(rcu_obj.stats().gp_completed >= 2);
}

void test_manual_drain_without_auto_invoke()
{
    rcu::rcu_config config;
    config.cpus = 1;
    config.leaf_fanout = 1;
    config.fanout = 2;
    config.drain_on_synchronize = false;
    rcu::Rcu rcu_obj(config);
    rcu_obj.attach_thread(0);

    std::atomic<int> invoked{0};
    PlainHead head{};
    head.counter = &invoked;
    rcu_obj.call_rcu(&head, plain_callback);
    rcu_obj.synchronize_rcu();

    CHECK(invoked.load() == 0);
    CHECK(rcu_obj.stats().callbacks_pending == 1);
    std::size_t count = 0;
    rcu::rcu_head* chain = rcu_obj.extract_done_cbs(0, &count);
    CHECK(count == 1);
    CHECK(chain == &head);
    chain->func(chain);
    CHECK(invoked.load() == 1);
}

void test_synchronize_waits_for_reader()
{
    rcu::Rcu rcu_obj(2, 2, 2);
    std::atomic<bool> entered{false};
    std::atomic<bool> section_ended{false};

    std::thread reader([&rcu_obj, &entered, &section_ended]() {
        rcu_obj.attach_thread(1);
        rcu_obj.rcu_read_lock();
        entered.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        section_ended.store(true, std::memory_order_release);
        rcu_obj.rcu_read_unlock();
    });

    rcu_obj.attach_thread(0);
    while (!entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    rcu_obj.synchronize_rcu();
    CHECK(section_ended.load(std::memory_order_acquire));
    reader.join();
    CHECK(rcu_obj.stats().gp_completed >= 1);
}

std::atomic<std::uint64_t> g_stress_created{0};
std::atomic<std::uint64_t> g_stress_completed{0};
std::atomic<std::uint64_t> g_stress_freed{0};
std::atomic<std::uint64_t> g_stress_violations{0};
std::atomic<std::uint64_t> g_stress_sink{0};

struct StressObject : rcu::rcu_head {
    static constexpr std::size_t kWords = 24;

    explicit StressObject(std::uint64_t generation) : tag(generation)
    {
        for (std::size_t index = 0; index < kWords; ++index) {
            words[index] = generation * 0x9E3779B97F4A7C15ull +
                           static_cast<std::uint64_t>(index);
        }
        g_stress_created.fetch_add(1, std::memory_order_relaxed);
    }

    std::atomic<int> active_readers{0};
    std::atomic<bool> freed{false};
    std::uint64_t tag;
    std::array<std::uint64_t, kWords> words{};
};

void stress_free_callback(rcu::rcu_head* head)
{
    StressObject* object = static_cast<StressObject*>(head);
    object->freed.store(true, std::memory_order_release);
    const int active = object->active_readers.load(std::memory_order_acquire);
    if (active != 0) {
        g_stress_violations.fetch_add(1, std::memory_order_relaxed);
        // Deliberately leak a violating object so the test itself does not
        // turn a detection failure into a use-after-free.
    } else {
        delete object;
        g_stress_freed.fetch_add(1, std::memory_order_relaxed);
    }
    g_stress_completed.fetch_add(1, std::memory_order_relaxed);
}

void stress_test()
{
    constexpr int reader_threads = 8;
    constexpr int writer_threads = 2;
    constexpr int cpus = 16;
    constexpr std::uint64_t reader_iterations = 1000000;
    constexpr int writer_iterations = 10000;

    g_stress_created.store(0, std::memory_order_relaxed);
    g_stress_completed.store(0, std::memory_order_relaxed);
    g_stress_freed.store(0, std::memory_order_relaxed);
    g_stress_violations.store(0, std::memory_order_relaxed);
    g_stress_sink.store(0, std::memory_order_relaxed);

    rcu::Rcu rcu_obj(cpus, 4, 4);
    std::atomic<StressObject*> head{nullptr};
    head.store(new StressObject(0), std::memory_order_release);

    std::atomic<bool> start{false};
    std::vector<std::thread> readers;
    readers.reserve(static_cast<std::size_t>(reader_threads));
    for (int index = 0; index < reader_threads; ++index) {
        readers.emplace_back([&rcu_obj, &head, &start, index]() {
            rcu_obj.attach_thread(index);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::uint64_t local_sum = 0;
            for (std::uint64_t iteration = 0; iteration < reader_iterations;
                 ++iteration) {
                rcu_obj.rcu_read_lock();
                StressObject* object =
                    head.load(std::memory_order_acquire);
                if (object != nullptr) {
                    object->active_readers.fetch_add(
                        1, std::memory_order_acq_rel);
                    if (object->freed.load(std::memory_order_acquire)) {
                        g_stress_violations.fetch_add(
                            1, std::memory_order_relaxed);
                    } else {
                        local_sum ^= object->tag;
                        for (std::size_t word = 0;
                             word < StressObject::kWords; ++word) {
                            local_sum ^= object->words[word];
                        }
                        if ((iteration & 255u) == 0) {
                            // Occasionally extend a read-side section so
                            // grace periods must actually wait for readers.
                            std::this_thread::yield();
                        }
                    }
                    object->active_readers.fetch_sub(
                        1, std::memory_order_release);
                }
                rcu_obj.rcu_read_unlock();
                if ((iteration & 1023u) == 0) {
                    std::this_thread::yield();
                }
            }
            g_stress_sink.fetch_xor(local_sum, std::memory_order_relaxed);
        });
    }

    std::vector<std::thread> writers;
    writers.reserve(static_cast<std::size_t>(writer_threads));
    for (int index = 0; index < writer_threads; ++index) {
        writers.emplace_back([&rcu_obj, &head, &start, index]() {
            rcu_obj.attach_thread(8 + index);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::uint64_t tag = 1;
            for (int iteration = 0; iteration < writer_iterations;
                 ++iteration) {
                StressObject* fresh = new StressObject(tag);
                ++tag;
                StressObject* old =
                    head.exchange(fresh, std::memory_order_acq_rel);
                if (old != nullptr) {
                    rcu_obj.call_rcu(old, stress_free_callback);
                }
                if ((iteration & 15) == 0) {
                    rcu_obj.synchronize_rcu();
                }
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (std::thread& reader : readers) {
        reader.join();
    }
    for (std::thread& writer : writers) {
        writer.join();
    }

    rcu_obj.attach_thread(10);
    StressObject* last = head.exchange(nullptr, std::memory_order_acq_rel);
    if (last != nullptr) {
        rcu_obj.call_rcu(last, stress_free_callback);
    }
    rcu_obj.rcu_barrier();

    const rcu::rcu_stats stats = rcu_obj.stats();
    const std::uint64_t created =
        g_stress_created.load(std::memory_order_relaxed);
    const std::uint64_t completed =
        g_stress_completed.load(std::memory_order_relaxed);
    const std::uint64_t freed =
        g_stress_freed.load(std::memory_order_relaxed);
    const std::uint64_t violations =
        g_stress_violations.load(std::memory_order_relaxed);

    CHECK(created == completed);
    CHECK(created == freed);
    CHECK(created > 0);
    CHECK(violations == 0);
    CHECK(stats.callbacks_registered == created);
    CHECK(stats.callbacks_invoked == created);
    CHECK(stats.callbacks_pending == 0);
    CHECK(stats.gp_started >= 1);
    CHECK(stats.gp_completed >= 1);
}

void test_concurrent_synchronize_and_callbacks()
{
    rcu::Rcu rcu_obj(8, 4, 4);
    std::atomic<int> invocations{0};
    std::array<PlainHead, 32> heads{};
    std::atomic<std::size_t> next_head{0};

    std::vector<std::thread> threads;
    for (int index = 0; index < 4; ++index) {
        threads.emplace_back([&rcu_obj, &invocations, &heads, &next_head,
                              index]() {
            rcu_obj.attach_thread(index);
            for (int iteration = 0; iteration < 8; ++iteration) {
                const std::size_t slot =
                    next_head.fetch_add(1, std::memory_order_relaxed);
                PlainHead& head = heads[slot % heads.size()];
                head.id = index;
                head.counter = &invocations;
                rcu_obj.call_rcu(&head, plain_callback);
                rcu_obj.synchronize_rcu();
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    rcu_obj.synchronize_rcu();
    rcu_obj.invoke_callbacks();
    CHECK(invocations.load() == 32);
    CHECK(rcu_obj.stats().callbacks_pending == 0);
}

void run_test(const char* name, void (*function)())
{
    g_order.clear();
    const int failures_before = g_failures;
    try {
        function();
    } catch (const std::exception& exception) {
        std::cerr << "FAIL: " << name << " threw: " << exception.what()
                  << '\n';
        ++g_failures;
        return;
    }
    if (g_failures == failures_before) {
        std::cout << "PASS: " << name << '\n';
    } else {
        std::cout << "FAILED: " << name << '\n';
    }
}

} // namespace

int main()
{
    struct TestCase {
        const char* name;
        void (*function)();
    };
    const TestCase tests[] = {
        {"segcblist_segments", test_segcblist_segments},
        {"segcblist_two_bound_segments", test_segcblist_two_bound_segments},
        {"tree_shape_and_cascade", test_tree_shape_and_cascade},
        {"deep_tree", test_deep_tree},
        {"callback_order_and_statistics", test_callback_order_and_statistics},
        {"offline_cpu_does_not_block", test_offline_cpu_does_not_block},
        {"dyntick_idle_force_qs", test_dyntick_idle_force_qs},
        {"nested_read_locks", test_nested_read_locks},
        {"call_rcu_during_gp_defers_to_next",
         test_call_rcu_during_gp_defers_to_next},
        {"force_respects_active_reader", test_force_respects_active_reader},
        {"barrier_flushes_deferred_callbacks",
         test_barrier_flushes_deferred_callbacks},
        {"manual_drain_without_auto_invoke",
         test_manual_drain_without_auto_invoke},
        {"synchronize_waits_for_reader", test_synchronize_waits_for_reader},
        {"concurrent_synchronize_and_callbacks",
         test_concurrent_synchronize_and_callbacks},
        {"stress", stress_test},
    };

    for (const TestCase& test : tests) {
        run_test(test.name, test.function);
    }

    if (g_failures == 0) {
        std::cout << "ALL TESTS PASSED\n";
        return EXIT_SUCCESS;
    }
    std::cerr << g_failures << " check(s) failed\n";
    return EXIT_FAILURE;
}
