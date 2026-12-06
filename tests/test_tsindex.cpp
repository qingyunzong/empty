#include "tsindex/index.hpp"
#include "tsindex/matcher.hpp"
#include "tsindex/posting_list.hpp"
#include "tsindex/regex.hpp"
#include "tsindex/set_ops.hpp"
#include "tsindex/varint.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <random>
#include <string>
#include <unordered_set>
#include <vector>

using namespace tsindex;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        ++g_checks;                                                                 \
        if (!(cond)) {                                                              \
            ++g_failures;                                                            \
            std::cerr << "  [FAIL] " << __FILE__ << ":" << __LINE__ << " CHECK(" #cond ")\n"; \
        }                                                                           \
    } while (0)

#define CHECK_EQ(a, b)                                                              \
    do {                                                                            \
        ++g_checks;                                                                 \
        const auto check_value_a = (a);                                             \
        const auto check_value_b = (b);                                             \
        if (!(check_value_a == check_value_b)) {                                    \
            ++g_failures;                                                            \
            std::cerr << "  [FAIL] " << __FILE__ << ":" << __LINE__ << " " #a       \
                      " == " #b " (" << check_value_a << " vs " << check_value_b   \
                      << ")\n";                                                      \
        }                                                                           \
    } while (0)

struct TestCase {
    const char* name;
    void (*fn)();
};

std::vector<TestCase>& TestCases() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(const char* name, void (*fn)()) {
        TestCases().push_back(TestCase{name, fn});
    }
};

#define TEST_CASE(name)                                                            \
    static void name();                                                            \
    static Registrar registrar_##name(#name, name);                                \
    static void name()

std::vector<Tsid> SortedRange(Tsid first, Tsid last, Tsid step = 1) {
    std::vector<Tsid> values;
    for (Tsid value = first; value <= last; value += step) {
        values.push_back(value);
        if (step == 0) {
            break;
        }
    }
    return values;
}

Selector MakeSelector(std::vector<Matcher> matchers) {
    return Selector(std::move(matchers));
}

template <typename ExpectedError, typename Fn>
bool ThrowsLike(Fn fn) {
    try {
        fn();
    } catch (const ExpectedError&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

std::size_t AssertSelectorMatchesBruteForce(TimeSeriesIndex& index, DayId day,
                                     const Selector& selector,
                                     const char* tag) {
    QueryResult result = index.Query(day, selector);
    std::vector<Tsid> brute = index.BruteForceQuery(day, selector);
    if (result.tsids != brute) {
        ++g_failures;
        std::cerr << "  [FAIL] consistency mismatch [" << tag << "] selector="
                  << selector.ToString() << " index=" << result.tsids.size()
                  << " brute=" << brute.size() << "\n";
        for (std::size_t i = 0;
             i < std::min(result.tsids.size(), brute.size()) && i < 5; ++i) {
            if (result.tsids[i] != brute[i]) {
                std::cerr << "    first diff at " << i << ": index="
                          << result.tsids[i] << " brute=" << brute[i] << "\n";
                break;
            }
        }
    } else {
        ++g_checks;
    }
    CHECK(std::is_sorted(result.tsids.begin(), result.tsids.end()));
    CHECK(std::adjacent_find(result.tsids.begin(), result.tsids.end()) ==
          result.tsids.end());
    return result.tsids.size();
}

}  // namespace

TEST_CASE(varint_codec_roundtrip) {
    std::vector<std::uint8_t> buffer;
    const std::vector<std::uint64_t> values = {
        0,
        1,
        127,
        128,
        129,
        16383,
        16384,
        16385,
        2097151,
        2097152,
        1234567890123ULL,
        (1ULL << 63),
        0x7FFFFFFFFFFFFFFFULL,
        0xFFFFFFFFFFFFFFFFULL};
    for (std::uint64_t value : values) {
        buffer.clear();
        varint::EncodeU64(buffer, value);
        const std::uint8_t* ptr = buffer.data();
        const std::uint8_t* end = ptr + buffer.size();
        const std::uint64_t decoded = varint::DecodeU64(ptr, end);
        CHECK_EQ(decoded, value);
        CHECK(ptr == end);
    }

    std::vector<Tsid> series;
    series.reserve(5000);
    for (std::uint32_t i = 0; i < 5000; ++i) {
        series.push_back(1000000ULL + static_cast<Tsid>(i) * 7ULL);
    }
    PostingList list(series);
    CHECK_EQ(list.size(), series.size());
    CHECK_EQ(list.block_count(), (series.size() + 127U) / 128U);
    CHECK(list.ToVector() == series);
}

TEST_CASE(iterator_advance_matches_lower_bound) {
    std::mt19937_64 rng(1234567ULL);
    std::vector<Tsid> values;
    values.reserve(20000);
    Tsid current = 1;
    for (int i = 0; i < 20000; ++i) {
        current += 1ULL + (rng() % 50ULL);
        values.push_back(current);
    }
    PostingList list(values);

    const Tsid targets[] = {0,
                           values.front(),
                           values.front() + 1,
                           values[5000],
                           values[12345],
                           values.back(),
                           values.back() + 1,
                           current + 1000};
    for (Tsid target : targets) {
        PostingIterator it = list.begin();
        const bool found = it.Advance(target);
        auto expected = std::lower_bound(values.begin(), values.end(), target);
        if (expected == values.end()) {
            CHECK(!found);
            CHECK(!it.Valid());
        } else {
            CHECK(found);
            CHECK(it.Valid());
            CHECK_EQ(it.Value(), *expected);
        }
    }

    PostingIterator it = list.begin();
    std::size_t index = 0;
    while (it.Valid()) {
        CHECK_EQ(it.Value(), values[index]);
        ++index;
        it.Next();
    }
    CHECK_EQ(index, values.size());
}

TEST_CASE(block_max_skip_counts) {
    const std::uint32_t count = 100000;
    std::vector<Tsid> values;
    values.reserve(count);
    for (std::uint32_t i = 1; i <= count; ++i) {
        values.push_back(static_cast<Tsid>(i));
    }
    PostingList list(std::move(values));
    CHECK_EQ(list.block_count(), 782U);

    PostingIterator near_end = list.begin();
    CHECK(near_end.Advance(99999));
    CHECK_EQ(near_end.Value(), 99999ULL);
    CHECK_EQ(near_end.Stats().blocks_decoded, 2ULL);
    CHECK_EQ(near_end.Stats().blocks_skipped, 780ULL);
    std::cerr << "  skip probe target=99999 decoded="
              << near_end.Stats().blocks_decoded << " skipped="
              << near_end.Stats().blocks_skipped << "\n";

    PostingIterator last = list.begin();
    CHECK(last.Advance(100000));
    CHECK_EQ(last.Value(), 100000ULL);
    CHECK_EQ(last.Stats().blocks_decoded, 2ULL);
    CHECK_EQ(last.Stats().blocks_skipped, 780ULL);

    PostingIterator middle = list.begin();
    CHECK(middle.Advance(50000));
    CHECK_EQ(middle.Value(), 50000ULL);
    CHECK_EQ(middle.Stats().blocks_decoded, 2ULL);
    CHECK_EQ(middle.Stats().blocks_skipped, 389ULL);
}

TEST_CASE(set_operations_match_std_algorithms) {
    std::mt19937_64 rng(777ULL);
    auto make_list = [&](std::size_t size, std::uint64_t span) {
        std::vector<Tsid> values;
        values.reserve(size);
        std::unordered_set<Tsid> unique;
        while (values.size() < size) {
            const Tsid value = 1ULL + (rng() % span);
            if (unique.insert(value).second) {
                values.push_back(value);
            }
        }
        std::sort(values.begin(), values.end());
        return PostingList(std::move(values));
    };

    for (int trial = 0; trial < 20; ++trial) {
        PostingList left = make_list(200U + rng() % 3000U, 20000ULL);
        PostingList right = make_list(200U + rng() % 3000U, 20000ULL);
        const std::vector<Tsid> a = left.ToVector();
        const std::vector<Tsid> b = right.ToVector();

        SetOpStats stats;
        std::vector<Tsid> intersection = IntersectPostingLists(left, right, &stats);
        std::vector<Tsid> expected;
        std::set_intersection(a.begin(), a.end(), b.begin(), b.end(),
                              std::back_inserter(expected));
        CHECK(intersection == expected);
        CHECK_EQ(stats.result_size, intersection.size());

        std::vector<Tsid> unioned = UnionPostingLists(left, right);
        expected.clear();
        std::set_union(a.begin(), a.end(), b.begin(), b.end(),
                       std::back_inserter(expected));
        CHECK(unioned == expected);

        std::vector<Tsid> difference = DifferencePostingLists(left, right);
        expected.clear();
        std::set_difference(a.begin(), a.end(), b.begin(), b.end(),
                            std::back_inserter(expected));
        CHECK(difference == expected);
    }

    std::vector<PostingList> lists_storage;
    std::vector<const PostingList*> pointers;
    for (int i = 0; i < 5; ++i) {
        lists_storage.push_back(make_list(500U + rng() % 2000U, 8000ULL));
    }
    std::vector<std::vector<Tsid>> vectors;
    for (const PostingList& list : lists_storage) {
        pointers.push_back(&list);
        vectors.push_back(list.ToVector());
    }
    std::vector<Tsid> expected = vectors.front();
    for (std::size_t i = 1; i < vectors.size(); ++i) {
        std::vector<Tsid> next;
        std::set_intersection(expected.begin(), expected.end(),
                              vectors[i].begin(), vectors[i].end(),
                              std::back_inserter(next));
        expected.swap(next);
    }
    SetOpStats multi_stats;
    std::vector<Tsid> multi = MultiIntersect(pointers, &multi_stats);
    CHECK(multi == expected);
    CHECK_EQ(multi_stats.result_size, multi.size());

    std::vector<Tsid> merged = MultiUnion(pointers);
    std::vector<Tsid> expected_union;
    for (const auto& vector : vectors) {
        std::vector<Tsid> next;
        std::set_union(expected_union.begin(), expected_union.end(),
                       vector.begin(), vector.end(),
                       std::back_inserter(next));
        expected_union.swap(next);
    }
    CHECK(merged == expected_union);
}

TEST_CASE(intersection_galloping_skips_uncompressed_blocks) {
    std::vector<Tsid> dense = SortedRange(1, 200000);
    PostingList big(std::move(dense));
    std::vector<Tsid> sparse_values = {1000, 49999, 50000, 100000, 150000, 199999};
    PostingList sparse(std::move(sparse_values));

    SetOpStats stats;
    std::vector<Tsid> intersection = IntersectPostingLists(big, sparse, &stats);
    CHECK_EQ(intersection.size(), 6U);
    CHECK((stats.blocks_skipped > 100));
    CHECK((stats.blocks_decoded < 20));
    std::cerr << "  galloping intersection: decoded="
              << stats.blocks_decoded << " skipped=" << stats.blocks_skipped
              << " advances=" << stats.advance_calls << "\n";
}

TEST_CASE(regex_engine_semantics) {
    CHECK(MiniRegex("cpu.*").Matches("cpu"));
    CHECK(MiniRegex("cpu.*").Matches("cpu-usage-01"));
    CHECK(!MiniRegex("cpu.*").Matches("xcpu"));
    CHECK(MiniRegex(R"(web-[0-9]+)").Matches("web-1"));
    CHECK(MiniRegex(R"(web-[0-9]+)").Matches("web-12345"));
    CHECK(!MiniRegex(R"(web-[0-9]+)").Matches("web-"));
    CHECK(!MiniRegex(R"(web-[0-9]+)").Matches("web-a"));
    CHECK(MiniRegex(R"([a-z]+_[0-9]{2})").Matches("host_01"));
    CHECK(!MiniRegex(R"([a-z]+_[0-9]{2})").Matches("host_1"));
    CHECK(MiniRegex("(web|db)-[0-9]+").Matches("web-3"));
    CHECK(MiniRegex("(web|db)-[0-9]+").Matches("db-99"));
    CHECK(!MiniRegex("(web|db)-[0-9]+").Matches("api-1"));
    CHECK(MiniRegex(".*").Matches(""));
    CHECK(MiniRegex(".*").Matches("anything with spaces"));
    CHECK(MiniRegex("a|").Matches("a"));
    CHECK(MiniRegex("a|").Matches(""));
    CHECK(MiniRegex(R"([^0-9]+)").Matches("abc-def"));
    CHECK(!MiniRegex(R"([^0-9]+)").Matches("123"));
    CHECK(MiniRegex(R"(\d+)").Matches("2026"));
    CHECK(!MiniRegex(R"(\d+)").Matches("2026a"));
    CHECK(MiniRegex(R"(host-[[:digit:]]{3})").Matches("host-042"));
    CHECK(MiniRegex(R"(a{2,4})").Matches("aaa"));
    CHECK(!MiniRegex(R"(a{2,4})").Matches("a"));
    CHECK(MiniRegex("^mem$").Matches("mem"));
    CHECK(!MiniRegex("^mem$").Matches("memory"));
    CHECK(ThrowsLike<RegexError>([] { MiniRegex("[a"); }));
    CHECK(ThrowsLike<RegexError>([] { MiniRegex("(unclosed"); }));
}

TEST_CASE(selector_parser_and_string_escapes) {
    Selector selector = Selector::Parse(
        R"({__name__="cpu", host=~"web-[0-9]+", env!="canary"})");
    CHECK_EQ(selector.matchers().size(), 3U);
    CHECK(selector.matchers()[0].op() == MatchOp::Equal);
    CHECK_EQ(selector.matchers()[0].name(), std::string("__name__"));
    CHECK_EQ(selector.matchers()[0].operand(), std::string("cpu"));
    CHECK(selector.matchers()[1].op() == MatchOp::RegexMatch);
    CHECK_EQ(selector.matchers()[1].operand(), std::string("web-[0-9]+"));
    CHECK(selector.matchers()[2].op() == MatchOp::NotEqual);
    CHECK_EQ(selector.matchers()[2].operand(), std::string("canary"));

    Selector empty = Selector::Parse(" { } ");
    CHECK(empty.matchers().empty());

    Selector raw = Selector::Parse(R"({x=`a"b\c`})");
    CHECK_EQ(raw.matchers()[0].operand(), std::string(R"(a"b\c)"));

    Selector escaped = Selector::Parse(R"({x="a\"b"})");
    CHECK_EQ(escaped.matchers()[0].operand(), std::string("a\"b"));

    CHECK(ThrowsLike<SelectorError>(
        [] { Selector::Parse("{bad name=\"x\"}"); }));
    CHECK(ThrowsLike<SelectorError>(
        [] { Selector::Parse("no-braces"); }));
}

TEST_CASE(label_identity_bidirectional_mapping_and_idempotency) {
    TimeSeriesIndex index;
    const DayId day1 = DayFromYmd(2026, 12, 1);
    const DayId day2 = DayFromYmd(2026, 12, 2);

    const LabelSet labels_a{{"__name__", "cpu"}, {"host", "a"}};
    const LabelSet labels_a_reordered{{"host", "a"}, {"__name__", "cpu"}};
    const LabelSet labels_b{{"__name__", "mem"}, {"host", "a"}};

    const Tsid tsid_a1 = index.AddSeries(day1, labels_a);
    const Tsid tsid_a2 = index.AddSeries(day1, labels_a_reordered);
    CHECK_EQ(tsid_a1, tsid_a2);
    CHECK_EQ(index.DaySeriesCount(day1), 1U);

    for (int i = 0; i < 10; ++i) {
        CHECK_EQ(index.AddSeries(day1, labels_a), tsid_a1);
    }
    CHECK_EQ(index.DaySeriesCount(day1), 1U);
    CHECK_EQ(index.GlobalSeriesCount(), 1U);

    const Tsid tsid_b1 = index.AddSeries(day1, labels_b);
    CHECK(tsid_b1 > tsid_a1);
    CHECK_EQ(index.DaySeriesCount(day1), 2U);

    // Same canonical label set on another day reuses the global TSID.
    const Tsid tsid_a_day2 = index.AddSeries(day2, labels_a);
    CHECK_EQ(tsid_a_day2, tsid_a1);
    CHECK_EQ(index.DaySeriesCount(day2), 1U);
    CHECK_EQ(index.GlobalSeriesCount(), 2U);

    CHECK(index.LabelsOf(tsid_a1) != nullptr);
    CHECK(*index.LabelsOf(tsid_a1) == labels_a);
    CHECK(index.LabelsOf(999999ULL) == nullptr);

    const std::vector<DayId> days = index.Days();
    CHECK_EQ(days.size(), 2U);
    CHECK(days[0] == day1);
    CHECK(days[1] == day2);

    // Day isolation: day2 only contains series A, never B.
    QueryResult day2_all = index.Query(day2, Selector{});
    CHECK_EQ(day2_all.tsids.size(), 1U);
    CHECK_EQ(day2_all.tsids[0], tsid_a1);
    QueryResult day1_host_a = index.Query(
        day1, MakeSelector({Matcher::Equal("host", "a")}));
    CHECK_EQ(day1_host_a.tsids.size(), 2U);
    QueryResult day2_host_a = index.Query(
        day2, MakeSelector({Matcher::Equal("host", "a")}));
    CHECK_EQ(day2_host_a.tsids.size(), 1U);
    CHECK_EQ(day2_host_a.tsids[0], tsid_a1);

    CHECK(index.Query(DayFromYmd(2026, 12, 3), Selector{}).tsids.empty());
}

TEST_CASE(missing_label_semantics_match_promql) {
    TimeSeriesIndex index;
    const DayId day = DayFromYmd(2026, 12, 7);
    const Tsid s1 = index.AddSeries(day,
        LabelSet{{"__name__", "cpu"}, {"host", "a"}});
    const Tsid s2 = index.AddSeries(day,
        LabelSet{{"__name__", "cpu"}, {"host", ""}});
    const Tsid s3 = index.AddSeries(day,
        LabelSet{{"__name__", "cpu"}});
    const Tsid s4 = index.AddSeries(day,
        LabelSet{{"__name__", "mem"}, {"host", "b"}});
    (void)s1; (void)s2; (void)s3; (void)s4;
    index.Seal();

    const Selector eq_empty = MakeSelector({Matcher::Equal("host", "")});
    AssertSelectorMatchesBruteForce(index, day, eq_empty, "host=''");
    QueryResult q_eq_empty = index.Query(day, eq_empty);
    CHECK_EQ(q_eq_empty.tsids.size(), 2U);
    CHECK(q_eq_empty.tsids[0] < q_eq_empty.tsids[1]);

    const Selector neq_empty = MakeSelector({Matcher::NotEqual("host", "")});
    AssertSelectorMatchesBruteForce(index, day, neq_empty, "host!=''");
    CHECK_EQ(index.Query(day, neq_empty).tsids.size(), 2U);

    const Selector neq_a = MakeSelector({Matcher::NotEqual("host", "a")});
    AssertSelectorMatchesBruteForce(index, day, neq_a, "host!='a'");
    CHECK_EQ(index.Query(day, neq_a).tsids.size(), 3U);

    const Selector re_all = MakeSelector({Matcher::RegexMatch("host", ".*")});
    AssertSelectorMatchesBruteForce(index, day, re_all, "host=~'.*'");
    CHECK_EQ(index.Query(day, re_all).tsids.size(), 4U);

    const Selector re_empty_alt =
        MakeSelector({Matcher::RegexMatch("host", "a|")});
    AssertSelectorMatchesBruteForce(index, day, re_empty_alt, "host=~'a|'");
    CHECK_EQ(index.Query(day, re_empty_alt).tsids.size(), 3U);

    const Selector nre_a = MakeSelector({Matcher::RegexNotMatch("host", "a")});
    AssertSelectorMatchesBruteForce(index, day, nre_a, "host!~'a'");
    CHECK_EQ(index.Query(day, nre_a).tsids.size(), 3U);

    // Missing label against a regex that does not match "".
    const Selector re_nonempty =
        MakeSelector({Matcher::RegexMatch("host", "[a-z]+")});
    AssertSelectorMatchesBruteForce(index, day, re_nonempty, "host=~'[a-z]+'");
    CHECK_EQ(index.Query(day, re_nonempty).tsids.size(), 2U);
}

TEST_CASE(tombstone_filtering) {
    TimeSeriesIndex index;
    const DayId day = DayFromYmd(2026, 1, 1);
    std::vector<Tsid> tsids;
    for (int i = 0; i < 20; ++i) {
        tsids.push_back(index.AddSeries(
            day, LabelSet{{"__name__", "cpu"}, {"host", "h" + std::to_string(i)}}));
    }
    const Tsid deleted = tsids[7];
    index.MarkTombstone(deleted);
    CHECK(index.IsTombstoned(deleted));
    CHECK_EQ(index.TombstoneCount(), 1U);

    QueryResult all = index.Query(day, Selector{});
    CHECK_EQ(all.tsids.size(), 19U);
    CHECK_EQ(all.tombstoned_filtered, 1U);
    CHECK(std::find(all.tsids.begin(), all.tsids.end(), deleted) ==
          all.tsids.end());

    QueryResult host7 = index.Query(
        day, MakeSelector({Matcher::Equal("host", "h7")}));
    CHECK(host7.tsids.empty());
    CHECK_EQ(host7.tombstoned_filtered, 1U);
}

TEST_CASE(large_scale_100k_writes_day_isolation_and_consistency) {
    TimeSeriesIndex index;
    const DayId day1 = DayFromYmd(2026, 12, 1);
    const DayId day2 = DayFromYmd(2026, 12, 2);
    const std::size_t n1 = 100000;

    const char* metrics[4] = {"cpu_usage", "mem_usage", "disk_io", "net_bytes"};
    const char* environments[3] = {"prod", "staging", "dev"};
    const char* zones[4] = {"cn-east", "cn-north", "us-west", "eu-central"};

    auto make_labels = [&](std::size_t i) {
        char host_buffer[32];
        char rack_buffer[32];
        std::snprintf(host_buffer, sizeof(host_buffer), "host-%06zu", i);
        std::snprintf(rack_buffer, sizeof(rack_buffer), "rack-%03zu", i % 200U);
        return LabelSet{Label{"__name__", metrics[i % 4U]},
                        Label{"env", environments[i % 3U]},
                        Label{"zone", zones[i % 4U]},
                        Label{"host", host_buffer},
                        Label{"rack", rack_buffer}};
    };

    auto write_start = std::chrono::steady_clock::now();
    std::vector<Tsid> day1_tsids;
    day1_tsids.reserve(n1);
    for (std::size_t i = 0; i < n1; ++i) {
        day1_tsids.push_back(index.AddSeries(day1, make_labels(i)));
    }
    for (std::size_t i = 0; i < 1000; ++i) {
        CHECK_EQ(index.AddSeries(day1, make_labels(i)), day1_tsids[i]);
    }
    CHECK_EQ(index.DaySeriesCount(day1), n1);
    CHECK_EQ(index.GlobalSeriesCount(), n1);

    for (std::size_t i = 0; i < 5000; ++i) {
        CHECK_EQ(index.AddSeries(day2, make_labels(i)), day1_tsids[i]);
    }
    for (std::size_t j = 0; j < 15000; ++j) {
        index.AddSeries(day2, make_labels(n1 + j));
    }
    CHECK_EQ(index.DaySeriesCount(day2), 20000U);
    CHECK_EQ(index.GlobalSeriesCount(), 115000U);
    auto write_end = std::chrono::steady_clock::now();

    index.Seal();
    auto seal_end = std::chrono::steady_clock::now();

    const IndexStats stats = index.GetStats();
    const double write_ms =
        std::chrono::duration<double, std::milli>(write_end - write_start).count();
    const double seal_ms =
        std::chrono::duration<double, std::milli>(seal_end - write_end).count();
    std::cerr << "  [100k] write+idempotent=" << write_ms << "ms seal="
              << seal_ms << "ms lists=" << stats.posting_lists
              << " blocks=" << stats.blocks << " raw=" << stats.raw_bytes
              << "B compressed=" << stats.compressed_bytes << "B ratio="
              << stats.compression_ratio() << "\n";
    CHECK(stats.compression_ratio() > 2.0);
    CHECK(stats.blocks > 100000U);

    const Selector selectors[] = {
        MakeSelector({Matcher::Equal("__name__", "cpu_usage")}),
        MakeSelector({Matcher::Equal("env", "prod")}),
        MakeSelector({Matcher::RegexMatch("__name__", "cpu.*|mem.*")}),
        MakeSelector({Matcher::RegexMatch("host", R"(host-0000[0-9]{2})")}),
        MakeSelector({Matcher::NotEqual("env", "dev")}),
        MakeSelector({Matcher::RegexNotMatch("host", R"(host-0[5-9][0-9]{4})")}),
        MakeSelector({Matcher::Equal("__name__", "cpu_usage"),
                      Matcher::Equal("env", "prod")}),
        MakeSelector({Matcher::RegexMatch("__name__", "cpu.*"),
                      Matcher::NotEqual("env", "dev"),
                      Matcher::RegexMatch("zone", "cn.*")}),
        MakeSelector({Matcher::Equal("rack", "")}),
        MakeSelector({Matcher::NotEqual("rack", "")}),
        MakeSelector({Matcher::RegexMatch("env", ".*")}),
        MakeSelector({Matcher::RegexNotMatch("__name__", "disk.*|net.*"),
                      Matcher::RegexMatch("env", "prod|staging")}),
        MakeSelector({Matcher::RegexMatch("host", R"(host-000[0-4][0-9]{2})")}),
        Selector::Parse(
            R"({__name__="mem_usage",zone=~"cn.*",env!="dev"})"),
    };

    // Exact cardinalities derived from the deterministic generation formula,
    // so the brute-force equivalence is exercised on non-vacuous result sets.
    const std::size_t expected_sizes[] = {
        25000,  // __name__="cpu_usage" (i % 4 == 0)
        33334,  // env="prod" (i % 3 == 0)
        50000,  // __name__=~"cpu.*|mem.*"
        100,    // host=~"host-0000[0-9]{2}" -> host-000000..host-000099
        66667,  // env!="dev"
        50000,  // host!~"host-0[5-9][0-9]{4}"
        8334,   // cpu_usage AND prod (i % 12 == 0)
        16667,  // cpu.* AND env!="dev" AND zone=~"cn.*"
        0,      // rack="" (every series has a non-empty rack)
        100000, // rack!=""
        100000, // env=~".*"
        33334,  // __name__!~"disk.*|net.*" AND env=~"prod|staging"
        500,    // host=~"host-000[0-4][0-9]{2}" -> host-000000..host-000499
        16667,  // mem_usage AND zone=~"cn.*" AND env!="dev"
    };
    const std::size_t selector_count =
        sizeof(selectors) / sizeof(selectors[0]);
    CHECK_EQ(selector_count, sizeof(expected_sizes) / sizeof(expected_sizes[0]));

    auto query_start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < selector_count; ++i) {
        const std::size_t actual = AssertSelectorMatchesBruteForce(
            index, day1, selectors[i],
            ("large-" + std::to_string(i)).c_str());
        CHECK_EQ(actual, expected_sizes[i]);
    }
    auto query_end = std::chrono::steady_clock::now();
    const double query_ms =
        std::chrono::duration<double, std::milli>(query_end - query_start).count();
    std::cerr << "  [100k] " << sizeof(selectors) / sizeof(selectors[0])
              << " index-vs-brute queries total=" << query_ms << "ms\n";

    CHECK_EQ(index.Query(day1, Selector{}).tsids.size(), n1);
    CHECK_EQ(index.Query(day2, Selector{}).tsids.size(), 20000U);

    const Selector d2_only_host =
        MakeSelector({Matcher::Equal("host", "host-100000")});
    QueryResult d2_only = index.Query(day2, d2_only_host);
    CHECK_EQ(d2_only.tsids.size(), 1U);
    CHECK_EQ(d2_only.tsids[0], 100001ULL);
    CHECK(index.Query(day1, d2_only_host).tsids.empty());

    const Selector reused_hosts =
        MakeSelector({Matcher::RegexMatch("host", R"(host-00000[0-4])")});
    QueryResult reused_d1 = index.Query(day1, reused_hosts);
    QueryResult reused_d2 = index.Query(day2, reused_hosts);
    CHECK_EQ(reused_d1.tsids.size(), 5U);
    CHECK_EQ(reused_d2.tsids.size(), 5U);
    for (std::size_t i = 0; i < 5; ++i) {
        CHECK_EQ(reused_d1.tsids[i], reused_d2.tsids[i]);
        CHECK_EQ(reused_d1.tsids[i], day1_tsids[i]);
    }

    // Tombstone campaign on top of a selective combo query.
    const Selector cpu_prod =
        MakeSelector({Matcher::Equal("__name__", "cpu_usage"),
                      Matcher::Equal("env", "prod")});
    QueryResult before_tomb = index.Query(day1, cpu_prod);
    CHECK(before_tomb.tsids.size() > 1000U);
    std::vector<Tsid> tombstoned;
    for (std::size_t i = 0; i < before_tomb.tsids.size(); i += 37U) {
        index.MarkTombstone(before_tomb.tsids[i]);
        tombstoned.push_back(before_tomb.tsids[i]);
    }
    QueryResult after_tomb = index.Query(day1, cpu_prod);
    CHECK_EQ(after_tomb.tombstoned_filtered, tombstoned.size());
    CHECK_EQ(after_tomb.tsids.size(), before_tomb.tsids.size() - tombstoned.size());
    std::vector<Tsid> brute_cpu_prod = index.BruteForceQuery(day1, cpu_prod);
    std::vector<Tsid> expected_after;
    for (Tsid tsid : brute_cpu_prod) {
        if (!index.IsTombstoned(tsid)) {
            expected_after.push_back(tsid);
        }
    }
    CHECK(after_tomb.tsids == expected_after);

    QueryResult all_after_tomb = index.Query(day1, Selector{});
    CHECK_EQ(all_after_tomb.tsids.size(), n1 - tombstoned.size());
}

TEST_CASE(randomized_selectors_match_brute_force_with_tombstones) {
    TimeSeriesIndex index;
    const DayId day = DayFromYmd(2026, 6, 15);
    std::mt19937 rng(987654U);
    const std::size_t n = 3000;
    const std::vector<std::string> names = {
        "__name__", "host", "env", "zone", "svc"};
    const std::vector<std::vector<std::string>> values = {
        {"cpu", "mem", "disk", "net"},
        {"h1", "h2", "h3", "h4", "h5"},
        {"prod", "dev", "staging"},
        {"z1", "z2"},
        {"api", "db", "cache", "gateway"}};

    std::vector<Tsid> all_tsids;
    all_tsids.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        std::vector<Label> labels;
        labels.reserve(names.size() + 1U);
        for (std::size_t k = 0; k < names.size(); ++k) {
            if (names[k] == "host" && (rng() % 10U == 0U)) {
                continue;  // occasionally missing host label
            }
            const std::vector<std::string>& pool = values[k];
            labels.push_back(Label{names[k], pool[rng() % pool.size()]});
        }
        if (rng() % 20U == 0U) {
            labels.push_back(Label{"empty_label", ""});
        }
        all_tsids.push_back(index.AddSeries(day, LabelSet(std::move(labels))));
    }
    index.Seal();

    for (std::size_t i = 0; i < 200; ++i) {
        index.MarkTombstone(all_tsids[rng() % all_tsids.size()]);
    }

    const std::vector<std::string> patterns = {
        ".*", "cpu.*", "h[135]", "prod|dev", "z[12]", "api|db", "^mem$",
        "h[0-9]", "[a-z]+", "(cpu|mem)", "nomatch-.*", ""};

    for (int trial = 0; trial < 300; ++trial) {
        std::vector<Matcher> matchers;
        const int matcher_count = 1 + static_cast<int>(rng() % 3U);
        for (int j = 0; j < matcher_count; ++j) {
            const std::size_t name_index = rng() % names.size();
            const int op = static_cast<int>(rng() % 4U);
            const std::string& name = names[name_index];
            switch (op) {
                case 0:
                    matchers.push_back(Matcher::Equal(
                        name, values[name_index][rng() % values[name_index].size()]));
                    break;
                case 1:
                    matchers.push_back(Matcher::NotEqual(
                        name, values[name_index][rng() % values[name_index].size()]));
                    break;
                case 2:
                    matchers.push_back(Matcher::RegexMatch(
                        name, patterns[rng() % patterns.size()]));
                    break;
                default:
                    matchers.push_back(Matcher::RegexNotMatch(
                        name, patterns[rng() % patterns.size()]));
                    break;
            }
        }
        Selector selector(std::move(matchers));
        QueryResult result = index.Query(day, selector);
        std::vector<Tsid> brute = index.BruteForceQuery(day, selector);
        std::vector<Tsid> expected;
        expected.reserve(brute.size());
        for (Tsid tsid : brute) {
            if (!index.IsTombstoned(tsid)) {
                expected.push_back(tsid);
            }
        }
        if (result.tsids != expected) {
            ++g_failures;
            std::cerr << "  [FAIL] randomized trial " << trial
                      << " selector=" << selector.ToString()
                      << " index=" << result.tsids.size()
                      << " expected=" << expected.size() << "\n";
        } else {
            ++g_checks;
        }
        CHECK_EQ(result.tombstoned_filtered, brute.size() - expected.size());
    }
}

TEST_CASE(delta_varint_compression_ratio) {
    std::vector<Tsid> dense = SortedRange(1, 200000);
    PostingList dense_list(std::move(dense));
    const double dense_ratio = dense_list.compression_ratio();
    std::cerr << "  compression dense-sequential: raw="
              << dense_list.raw_bytes() << " compressed="
              << dense_list.compressed_bytes() << " ratio=" << dense_ratio
              << "\n";
    CHECK(dense_ratio > 6.0);
    CHECK_EQ(dense_list.ToVector().size(), 200000U);

    std::vector<Tsid> stepped;
    stepped.reserve(100000);
    for (std::uint32_t i = 0; i < 100000; ++i) {
        stepped.push_back(1000000ULL + static_cast<Tsid>(i) * 3ULL);
    }
    PostingList stepped_list(std::move(stepped));
    std::cerr << "  compression step-3: ratio="
              << stepped_list.compression_ratio() << "\n";
    CHECK(stepped_list.compression_ratio() > 4.0);
    CHECK(stepped_list.ToVector() == SortedRange(1000000ULL,
                                                  1000000ULL + 99999ULL * 3ULL,
                                                  3));
}

int main() {
    int failed_cases = 0;
    for (const TestCase& test_case : TestCases()) {
        const int failures_before = g_failures;
        std::cout << "[ RUN  ] " << test_case.name << "\n";
        try {
            test_case.fn();
        } catch (const std::exception& error) {
            ++g_failures;
            std::cerr << "  [EXCEPTION] " << test_case.name << ": "
                      << error.what() << "\n";
        } catch (...) {
            ++g_failures;
            std::cerr << "  [UNKNOWN EXCEPTION] " << test_case.name << "\n";
        }
        if (g_failures == failures_before) {
            std::cout << "[  OK  ] " << test_case.name << "\n";
        } else {
            ++failed_cases;
            std::cout << "[ FAIL ] " << test_case.name << "\n";
        }
    }
    std::cout << "\nTotal checks=" << g_checks << " failures=" << g_failures
              << " failed_cases=" << failed_cases << "\n";
    return g_failures == 0 ? 0 : 1;
}
