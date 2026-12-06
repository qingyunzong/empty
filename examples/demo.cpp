#include "tsindex/tsindex.hpp"

#include <chrono>
#include <cstdio>
#include <iostream>
#include <string>

using namespace tsindex;

int main() {
    TimeSeriesIndex index;
    const DayId day = DayFromYmd(2026, 12, 7);

    const char* metrics[] = {"cpu_usage", "mem_usage", "disk_io"};
    const char* envs[] = {"prod", "staging", "dev"};

    constexpr std::size_t kSeries = 20000;
    auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < kSeries; ++i) {
        char host[32];
        std::snprintf(host, sizeof(host), "web-%05zu", i % 2000U);
        index.AddSeries(day, LabelSet{
            Label{"__name__", metrics[i % 3U]},
            Label{"env", envs[i % 3U]},
            Label{"host", host},
        });
    }
    index.Seal();
    auto elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();

    const IndexStats stats = index.GetStats();
    std::cout << "Wrote " << index.GlobalSeriesCount()
              << " series for day " << day << " in " << elapsed << " ms\n";
    std::cout << "Posting lists: " << stats.posting_lists
              << ", blocks: " << stats.blocks
              << ", compression ratio: " << stats.compression_ratio() << "\n";

    const Selector selector = Selector::Parse(
        R"({__name__=~"cpu.*|mem.*", env!="dev", host=~"web-00[0-9]{3}"})");
    const QueryResult result = index.Query(day, selector);
    std::cout << "Query " << selector.ToString() << "\n";
    std::cout << "  matched TSIDs: " << result.tsids.size()
              << " (candidates " << result.candidate_count
              << ", tombstoned " << result.tombstoned_filtered << ")\n";
    std::cout << "  intersection: rounds=" << result.intersect_stats.rounds
              << " blocks_decoded=" << result.intersect_stats.blocks_decoded
              << " blocks_skipped=" << result.intersect_stats.blocks_skipped
              << "\n";

    if (!result.tsids.empty()) {
        const LabelSet* labels = index.LabelsOf(result.tsids.front());
        std::cout << "  first TSID " << result.tsids.front()
                  << " labels=" << (labels != nullptr ? labels->DebugString()
                                                       : std::string{"?"})
                  << "\n";
    }
    return 0;
}
