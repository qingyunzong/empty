#include <set>
#include <string>

#include "amqplite/amqplite.hpp"
#include "test_framework.hpp"

using namespace amqplite;

namespace {

void setup_queues(Router& r, std::initializer_list<const char*> names) {
    for (const char* name : names) r.declare_queue(name);
}

void expect_queues(const std::set<std::string>& got,
                   std::initializer_list<const char*> expected) {
    std::set<std::string> want;
    for (const char* e : expected) want.insert(e);
    CHECK(got == want);
}

}  // namespace

TEST_CASE(routing_direct) {
    Router r;
    setup_queues(r, {"qa", "qb", "qc"});
    ExchangeSpec ex{"e", ExchangeType::kDirect, "", false};
    CHECK(!r.declare_exchange(ex));
    CHECK(!r.bind_queue("e", "qa", "red"));
    CHECK(!r.bind_queue("e", "qb", "red"));
    CHECK(!r.bind_queue("e", "qc", "blue"));

    expect_queues(r.route(RoutableMessage{"e", "red", nullptr}),
                  {"qa", "qb"});
    expect_queues(r.route(RoutableMessage{"e", "blue", nullptr}), {"qc"});
    expect_queues(r.route(RoutableMessage{"e", "green", nullptr}), {});
}

TEST_CASE(routing_fanout) {
    Router r;
    setup_queues(r, {"qa", "qb"});
    CHECK(!r.declare_exchange(
        ExchangeSpec{"f", ExchangeType::kFanout, "", false}));
    CHECK(!r.bind_queue("f", "qa", "ignored"));
    CHECK(!r.bind_queue("f", "qb", "ignored"));
    expect_queues(r.route(RoutableMessage{"f", "anything", nullptr}),
                  {"qa", "qb"});
}

TEST_CASE(routing_headers_all_and_any) {
    Router r;
    setup_queues(r, {"qall", "qany"});
    CHECK(!r.declare_exchange(
        ExchangeSpec{"h", ExchangeType::kHeaders, "", false}));

    auto all_args = make_table();
    all_args->set("x-match", std::string("all"));
    all_args->set("format", std::string("pdf"));
    all_args->set("type", std::string("report"));
    CHECK(!r.bind_queue("h", "qall", "", all_args));

    auto any_args = make_table();
    any_args->set("x-match", std::string("any"));
    any_args->set("format", std::string("pdf"));
    any_args->set("type", std::string("log"));
    CHECK(!r.bind_queue("h", "qany", "", any_args));

    auto headers = make_table();
    headers->set("format", std::string("pdf"));
    headers->set("type", std::string("report"));
    expect_queues(r.route(RoutableMessage{"h", "", headers}),
                  {"qall", "qany"});

    auto partial = make_table();
    partial->set("format", std::string("pdf"));
    expect_queues(r.route(RoutableMessage{"h", "", partial}), {"qany"});

    auto none = make_table();
    none->set("format", std::string("docx"));
    expect_queues(r.route(RoutableMessage{"h", "", none}), {});
}

TEST_CASE(routing_topic_star_and_hash) {
    Router r;
    setup_queues(r, {"q1", "q2", "q3", "q4"});
    CHECK(!r.declare_exchange(
        ExchangeSpec{"t", ExchangeType::kTopic, "", false}));
    CHECK(!r.bind_queue("t", "q1", "stock.usd.nyse"));
    CHECK(!r.bind_queue("t", "q2", "stock.*.*"));
    CHECK(!r.bind_queue("t", "q3", "stock.#"));
    CHECK(!r.bind_queue("t", "q4", "#.nyse"));

    expect_queues(r.route(RoutableMessage{"t", "stock.usd.nyse", nullptr}),
                  {"q1", "q2", "q3", "q4"});
    expect_queues(r.route(RoutableMessage{"t", "stock.eur.london", nullptr}),
                  {"q2", "q3"});
    expect_queues(r.route(RoutableMessage{"t", "stock", nullptr}), {"q3"});
    expect_queues(r.route(RoutableMessage{"t", "fund.usd.nyse", nullptr}),
                  {"q4"});
    expect_queues(r.route(RoutableMessage{"t", "nyse", nullptr}), {"q4"});
}

TEST_CASE(routing_topic_repeated_hash_no_explosion) {
    Router r;
    setup_queues(r, {"qh"});
    CHECK(!r.declare_exchange(
        ExchangeSpec{"t", ExchangeType::kTopic, "", false}));
    // Adjacent/overlapping hash segments would cause exponential
    // backtracking in a naive matcher.
    CHECK(!r.bind_queue("t", "qh", "#.#.a.#.#"));

    std::string key;
    for (int i = 0; i < 40; ++i) {
        if (!key.empty()) key.push_back('.');
        key += (i == 35) ? "a" : "x";
    }
    expect_queues(r.route(RoutableMessage{"t", key, nullptr}), {"qh"});

    std::string no_match;
    for (int i = 0; i < 40; ++i) {
        if (!no_match.empty()) no_match.push_back('.');
        no_match += "x";
    }
    expect_queues(r.route(RoutableMessage{"t", no_match, nullptr}), {});
}

TEST_CASE(routing_alternate_exchange) {
    Router r;
    setup_queues(r, {"qmain", "qfallback"});
    CHECK(!r.declare_exchange(
        ExchangeSpec{"alt", ExchangeType::kFanout, "", false}));
    CHECK(!r.declare_exchange(
        ExchangeSpec{"main", ExchangeType::kDirect, "alt", false}));
    CHECK(!r.bind_queue("main", "qmain", "hit"));
    CHECK(!r.bind_queue("alt", "qfallback", "x"));

    expect_queues(r.route(RoutableMessage{"main", "hit", nullptr}),
                  {"qmain"});
    expect_queues(r.route(RoutableMessage{"main", "miss", nullptr}),
                  {"qfallback"});
}

TEST_CASE(routing_e2e_dedup_and_cycle_block) {
    Router r;
    setup_queues(r, {"q1", "q2"});
    CHECK(!r.declare_exchange(
        ExchangeSpec{"e1", ExchangeType::kTopic, "", false}));
    CHECK(!r.declare_exchange(
        ExchangeSpec{"e2", ExchangeType::kTopic, "", false}));
    CHECK(!r.declare_exchange(
        ExchangeSpec{"e3", ExchangeType::kTopic, "", false}));

    // Two E2E paths converge on e3; both ultimately reach q1, which must
    // appear only once.
    CHECK(!r.bind_exchange("e1", "e2", "a.b"));
    CHECK(!r.bind_exchange("e1", "e3", "a.b"));
    CHECK(!r.bind_exchange("e2", "e3", "a.b"));
    CHECK(!r.bind_queue("e3", "q1", "a.b"));
    CHECK(!r.bind_queue("e3", "q2", "other"));

    expect_queues(r.route(RoutableMessage{"e1", "a.b", nullptr}), {"q1"});

    // Closing a cycle must be rejected at bind time.
    Error err = r.bind_exchange("e3", "e1", "a.b");
    CHECK_ERR(err, ErrorCode::kPreconditionFailed);

    // A self loop is also rejected.
    err = r.bind_exchange("e2", "e2", "a.b");
    CHECK_ERR(err, ErrorCode::kPreconditionFailed);
}

TEST_CASE(routing_duplicate_binding_is_idempotent) {
    Router r;
    r.declare_queue("q");
    CHECK(!r.declare_exchange(
        ExchangeSpec{"d", ExchangeType::kDirect, "", false}));
    CHECK(!r.bind_queue("d", "q", "k"));
    CHECK(!r.bind_queue("d", "q", "k"));
    expect_queues(r.route(RoutableMessage{"d", "k", nullptr}), {"q"});
}
