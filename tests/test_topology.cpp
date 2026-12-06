#include <set>
#include <thread>

#include "blkmq/topology.hpp"
#include "test_framework.hpp"

using namespace blkmq;

TF_TEST(topology_many_to_one_mapping) {
  CpuTopology topo(/*nr_cpus=*/8U, /*nr_hw_queues=*/3U);
  TF_CHECK(topo.nr_cpus() == 8U && topo.nr_hw_queues() == 3U);
  std::set<unsigned> used;
  for (unsigned cpu = 0; cpu < 8U; ++cpu) used.insert(topo.hctx_for_cpu(cpu));
  TF_CHECK(used == std::set<unsigned>({0U, 1U, 2U}));
  // Every hardware queue must receive at least one CPU.
  for (unsigned h = 0; h < 3U; ++h) TF_CHECK(topo.cpus_on_hctx(h) > 0U);
  // cpu 3 and cpu 6 share hctx 0 (3 % 3 == 6 % 3 == 0).
  TF_CHECK(topo.hctx_for_cpu(3U) == topo.hctx_for_cpu(6U));
}

TF_TEST(topology_hotplug_remap) {
  CpuTopology topo(8U, 4U);
  const unsigned gen_before = topo.generation();
  topo.remap(2U);
  TF_CHECK(topo.nr_hw_queues() == 2U);
  TF_CHECK(topo.generation() == gen_before + 1U);
  for (unsigned cpu = 0; cpu < 8U; ++cpu) {
    TF_CHECK(topo.hctx_for_cpu(cpu) == cpu % 2U);
  }
  topo.set_nr_cpus(16U);
  TF_CHECK(topo.nr_cpus() == 16U);
  TF_CHECK(topo.hctx_for_cpu(15U) == 15U % 2U);
  // Grow back: existing mappings stay stable for retained CPU ids.
  topo.remap(8U);
  TF_CHECK(topo.hctx_for_cpu(7U) == 7U);
}

TF_TEST(topology_concurrent_lookups_during_remap) {
  CpuTopology topo(16U, 4U);
  std::atomic<bool> stop{false};
  std::atomic<unsigned long long> lookups{0};
  std::atomic<bool> reader_ready{false};
  std::atomic<bool> reader_lapped{false};
  std::thread remapper([&] {
    while (!reader_ready.load()) std::this_thread::yield();
    // Wait until the reader has completed at least one full validation pass
    // so remap() cannot race ahead and stop before any lookup occurs.
    while (!reader_lapped.load()) std::this_thread::yield();
    for (unsigned i = 0; i < 200U; ++i) {
      topo.remap(1U + (i % 8U));
    }
    stop.store(true);
  });
  std::thread reader([&] {
    reader_ready.store(true);
    bool lapped = false;
    while (!stop.load()) {
      // Snapshot the generation; validate mappings only when no remap races
      // the inner loop (otherwise retry the same generation).
      const unsigned gen = topo.generation();
      const unsigned queues = topo.nr_hw_queues();
      for (unsigned cpu = 0; cpu < 16U; ++cpu) {
        unsigned h = topo.hctx_for_cpu(cpu);
        if (topo.generation() != gen) break;
        TF_CHECK(h < queues);
        ++lookups;
      }
      if (!lapped) {
        lapped = true;
        reader_lapped.store(true);
      }
    }
  });
  remapper.join();
  reader.join();
  TF_CHECK(lookups.load() > 0U);
}
