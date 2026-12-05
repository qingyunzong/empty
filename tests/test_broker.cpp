#include "amqplite/amqplite.hpp"
#include "test_framework.hpp"

using namespace amqplite;

namespace {

void declare_dlx_topology(Broker& b) {
    CHECK(!b.router().declare_exchange(
        ExchangeSpec{"work", ExchangeType::kDirect, "", false}));
    CHECK(!b.router().declare_exchange(
        ExchangeSpec{"dlx", ExchangeType::kDirect, "", false}));
}

}  // namespace

TEST_CASE(broker_nack_dead_letters_and_records_x_death) {
    Broker broker;
    declare_dlx_topology(broker);
    QueueOptions work_opts;
    work_opts.dead_letter_exchange = "dlx";
    CHECK(!broker.declare_queue("work.q", work_opts));
    CHECK(!broker.declare_queue("dlq", QueueOptions{}));
    CHECK(!broker.router().bind_queue("work", "work.q", "k"));
    CHECK(!broker.router().bind_queue("dlx", "dlq", "k"));

    BasicProperties props;
    CHECK(broker.publish("work", "k", props, {1, 2, 3}) ==
          PublishOutcome::kRouted);
    CHECK_EQ(broker.queue_depth("work.q"), 1u);

    auto msg = broker.get("work.q");
    CHECK(msg != nullptr);
    CHECK(broker.nack("work.q", msg, false) ==
          NackOutcome::kDeadLettered);
    CHECK_EQ(broker.queue_depth("work.q"), 0u);
    CHECK_EQ(broker.queue_depth("dlq"), 1u);

    auto dead = broker.peek("dlq");
    CHECK(dead != nullptr);
    const FieldValue* xd = dead->properties.headers->find("x-death");
    CHECK(xd != nullptr);
    auto arr = std::get<std::shared_ptr<FieldArray>>(*xd);
    CHECK_EQ(arr->items.size(), 1u);
    auto entry = std::get<FieldTablePtr>(arr->items.front());
    CHECK_EQ(std::get<std::string>(*entry->find("queue")),
             std::string("work.q"));
    CHECK_EQ(std::get<std::string>(*entry->find("reason")),
             std::string("rejected"));
    CHECK_EQ(std::get<int32_t>(*entry->find("count")), 1);
    CHECK_EQ(std::get<std::string>(
                 *dead->properties.headers->find("x-first-death-reason")),
             std::string("rejected"));
}

TEST_CASE(broker_nack_requeue_keeps_message) {
    Broker broker;
    declare_dlx_topology(broker);
    CHECK(!broker.declare_queue("work.q", QueueOptions{}));
    CHECK(!broker.router().bind_queue("work", "work.q", "k"));

    BasicProperties props;
    broker.publish("work", "k", props, {7});
    auto msg = broker.get("work.q");
    CHECK(broker.nack("work.q", msg, true) == NackOutcome::kRequeued);
    CHECK_EQ(broker.queue_depth("work.q"), 1u);
    CHECK_EQ(broker.peek("work.q")->redeliveries, 1u);
}

TEST_CASE(broker_overflow_dead_letters_head) {
    Broker broker;
    declare_dlx_topology(broker);
    QueueOptions work_opts;
    work_opts.max_length = 2;
    work_opts.dead_letter_exchange = "dlx";
    CHECK(!broker.declare_queue("work.q", work_opts));
    CHECK(!broker.declare_queue("dlq", QueueOptions{}));
    CHECK(!broker.router().bind_queue("work", "work.q", "k"));
    CHECK(!broker.router().bind_queue("dlx", "dlq", "k"));

    BasicProperties props;
    for (int i = 0; i < 4; ++i) {
        broker.publish("work", "k", props,
                       std::vector<uint8_t>{static_cast<uint8_t>(i)});
    }
    CHECK_EQ(broker.queue_depth("work.q"), 2u);
    CHECK_EQ(broker.queue_depth("dlq"), 2u);

    auto dead = broker.peek("dlq");
    auto arr = std::get<std::shared_ptr<FieldArray>>(
        *dead->properties.headers->find("x-death"));
    auto entry = std::get<FieldTablePtr>(arr->items.front());
    CHECK_EQ(std::get<std::string>(*entry->find("reason")),
             std::string("maxlen"));
}

TEST_CASE(broker_head_ttl_expiry) {
    Broker broker(0);
    declare_dlx_topology(broker);
    QueueOptions work_opts;
    work_opts.message_ttl_ms = 100;
    work_opts.dead_letter_exchange = "dlx";
    CHECK(!broker.declare_queue("work.q", work_opts));
    CHECK(!broker.declare_queue("dlq", QueueOptions{}));
    CHECK(!broker.router().bind_queue("work", "work.q", "k"));
    CHECK(!broker.router().bind_queue("dlx", "dlq", "k"));

    BasicProperties props;
    broker.publish("work", "k", props, {1});
    broker.set_clock(50);
    TickReport report = broker.tick();
    CHECK_EQ(report.expired, 0u);
    CHECK_EQ(broker.queue_depth("work.q"), 1u);

    broker.set_clock(100);
    report = broker.tick();
    CHECK_EQ(report.expired, 1u);
    CHECK_EQ(report.dead_lettered, 1u);
    CHECK_EQ(broker.queue_depth("work.q"), 0u);
    CHECK_EQ(broker.queue_depth("dlq"), 1u);

    auto dead = broker.peek("dlq");
    auto arr = std::get<std::shared_ptr<FieldArray>>(
        *dead->properties.headers->find("x-death"));
    auto entry = std::get<FieldTablePtr>(arr->items.front());
    CHECK_EQ(std::get<std::string>(*entry->find("reason")),
             std::string("expired"));
}

TEST_CASE(broker_per_message_ttl) {
    Broker broker(0);
    declare_dlx_topology(broker);
    QueueOptions work_opts;
    work_opts.message_ttl_ms = 1000;
    work_opts.dead_letter_exchange = "dlx";
    CHECK(!broker.declare_queue("work.q", work_opts));
    CHECK(!broker.declare_queue("dlq", QueueOptions{}));
    CHECK(!broker.router().bind_queue("work", "work.q", "k"));
    CHECK(!broker.router().bind_queue("dlx", "dlq", "k"));

    BasicProperties props;
    props.expiration = "100";
    broker.publish("work", "k", props, {1});
    broker.set_clock(100);
    TickReport report = broker.tick();
    CHECK_EQ(report.expired, 1u);
    CHECK_EQ(broker.queue_depth("dlq"), 1u);
}

TEST_CASE(broker_x_death_counts_accumulate) {
    Broker broker;
    declare_dlx_topology(broker);
    QueueOptions opts;
    opts.dead_letter_exchange = "dlx";
    CHECK(!broker.declare_queue("work.q", opts));
    CHECK(!broker.declare_queue("dlq", QueueOptions{}));
    CHECK(!broker.router().bind_queue("work", "work.q", "k"));
    CHECK(!broker.router().bind_queue("dlx", "dlq", "k"));

    BasicProperties props;
    broker.publish("work", "k", props, {1});
    auto first = broker.get("work.q");
    broker.nack("work.q", first, false);

    // Move the dead-lettered message back and reject again.
    auto again = broker.get("dlq");
    broker.publish("work", "k", again->properties, again->body);
    auto second = broker.get("work.q");
    broker.nack("work.q", second, false);

    auto dead = broker.peek("dlq");
    auto arr = std::get<std::shared_ptr<FieldArray>>(
        *dead->properties.headers->find("x-death"));
    bool found_count_two = false;
    for (const FieldValue& v : arr->items) {
        auto entry = std::get<FieldTablePtr>(v);
        if (std::get<std::string>(*entry->find("queue")) == "work.q" &&
            std::get<int32_t>(*entry->find("count")) == 2) {
            found_count_two = true;
        }
    }
    CHECK(found_count_two);
}

TEST_CASE(broker_automatic_dl_cycle_is_intercepted) {
    Broker broker;
    // q1 DLX -> e1 -> q2; q2 DLX -> e2 -> q1. Both triggers are automatic
    // (queue overflow / TTL), so the second loop must be discarded.
    CHECK(!broker.router().declare_exchange(
        ExchangeSpec{"e1", ExchangeType::kDirect, "", false}));
    CHECK(!broker.router().declare_exchange(
        ExchangeSpec{"e2", ExchangeType::kDirect, "", false}));

    QueueOptions q1_opts;
    q1_opts.max_length = 1;
    q1_opts.dead_letter_exchange = "e1";
    QueueOptions q2_opts;
    q2_opts.max_length = 1;
    q2_opts.dead_letter_exchange = "e2";
    CHECK(!broker.declare_queue("q1", q1_opts));
    CHECK(!broker.declare_queue("q2", q2_opts));
    CHECK(!broker.router().bind_queue("e1", "q2", "k"));
    CHECK(!broker.router().bind_queue("e2", "q1", "k"));

    BasicProperties props;
    broker.publish("e2", "k", props, {0});  // -> q1 (depth 1)
    broker.publish("e2", "k", props, {1});  // q1 overflow -> q2 (depth 1)
    CHECK_EQ(broker.queue_depth("q1"), 1u);
    CHECK_EQ(broker.queue_depth("q2"), 1u);
    CHECK_EQ(broker.total_discarded(), 0u);

    // q2 overflow: message tries to return to q1, which already appears in
    // its automatic DL history, so it is discarded rather than amplified.
    broker.publish("e1", "k", props, {2});
    CHECK_EQ(broker.queue_depth("q1"), 1u);
    CHECK_EQ(broker.queue_depth("q2"), 1u);
    CHECK_EQ(broker.total_discarded(), 1u);
}

TEST_CASE(broker_manual_reject_resets_dl_cycle) {
    Broker broker;
    CHECK(!broker.router().declare_exchange(
        ExchangeSpec{"e1", ExchangeType::kDirect, "", false}));
    CHECK(!broker.router().declare_exchange(
        ExchangeSpec{"e2", ExchangeType::kDirect, "", false}));
    QueueOptions q1_opts;
    q1_opts.dead_letter_exchange = "e1";
    QueueOptions q2_opts;
    q2_opts.dead_letter_exchange = "e2";
    CHECK(!broker.declare_queue("q1", q1_opts));
    CHECK(!broker.declare_queue("q2", q2_opts));
    CHECK(!broker.router().bind_queue("e1", "q2", "k"));
    CHECK(!broker.router().bind_queue("e2", "q1", "k"));

    BasicProperties props;
    broker.publish("e2", "k", props, {1});  // q1
    auto first = broker.get("q1");
    CHECK(broker.nack("q1", first, false) ==
          NackOutcome::kDeadLettered);  // manual -> q2
    CHECK_EQ(broker.queue_depth("q2"), 1u);

    // Human reject at q2 resets the automatic-cycle history, so delivery
    // back to q1 is allowed even though q1 was visited before.
    auto second = broker.get("q2");
    CHECK(broker.nack("q2", second, false) ==
          NackOutcome::kDeadLettered);
    CHECK_EQ(broker.queue_depth("q1"), 1u);
    CHECK_EQ(broker.total_discarded(), 0u);
}

TEST_CASE(broker_unroutable_publish_and_dlx_drop) {
    Broker broker;
    CHECK(!broker.router().declare_exchange(
        ExchangeSpec{"lonely", ExchangeType::kDirect, "", false}));
    CHECK(!broker.declare_queue("q", QueueOptions{}));
    BasicProperties props;
    CHECK(broker.publish("lonely", "nowhere", props, {}) ==
          PublishOutcome::kUnroutable);
    CHECK_EQ(broker.queue_depth("q"), 0u);

    // No DLX configured: rejected message is safely discarded.
    CHECK(!broker.router().bind_queue("lonely", "q", "k"));
    broker.publish("lonely", "k", props, {9});
    auto msg = broker.get("q");
    CHECK(broker.nack("q", msg, false) ==
          NackOutcome::kDiscardedNoDlx);
    CHECK_EQ(broker.total_discarded(), 1u);
}
