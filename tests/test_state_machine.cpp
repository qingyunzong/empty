#include "alerteng/alert_engine.hpp"
#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace alerteng::test {

namespace {

AlertRule basicRule(DurationMs for_duration, DurationMs keep) {
    AlertRule rule;
    rule.name = "HighCpu";
    rule.op = CmpOp::Gt;
    rule.threshold = 80.0;
    rule.for_duration = for_duration;
    rule.keep_firing_for = keep;
    rule.staleness_delta = 50;
    return rule;
}

}  // namespace

TEST(StateMachine, pendingPromotesToFiringAtForBoundary) {
    EngineConfig config;
    config.rules.push_back(basicRule(100, 0));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}, {"metric", "cpu"}});

    engine.evaluate(1000, {valueSample(series, 90.0, 1000)});
    uint64_t fp = Engine::fingerprintOf(
        labelsOf({{"alertname", "HighCpu"}, {"host", "a"}, {"metric", "cpu"}}));
    const Alert* alert = findAlert(engine, fp);
    CHECK_TRUE(alert != nullptr);
    CHECK_EQ(alert->state, AlertState::Pending);
    CHECK_EQ(alert->active_since, 1000);

    engine.evaluate(1099, {valueSample(series, 91.0, 1099)});
    alert = findAlert(engine, fp);
    CHECK_EQ(alert->state, AlertState::Pending);

    engine.evaluate(1100, {valueSample(series, 92.0, 1100)});
    alert = findAlert(engine, fp);
    CHECK_EQ(alert->state, AlertState::Firing);
    CHECK_EQ(alert->fired_at, 1100);
}

TEST(StateMachine, conditionBreaksBeforeForResetsToInactive) {
    EngineConfig config;
    config.rules.push_back(basicRule(100, 0));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    engine.evaluate(50, {valueSample(series, 10.0, 50)});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));
    CHECK_TRUE(findAlert(engine, fp) == nullptr);

    engine.evaluate(120, {valueSample(series, 90.0, 120)});
    const Alert* alert = findAlert(engine, fp);
    CHECK_TRUE(alert != nullptr);
    CHECK_EQ(alert->state, AlertState::Pending);
    CHECK_EQ(alert->active_since, 120);
}

TEST(StateMachine, keepFiringReactivationDoesNotResetFor) {
    EngineConfig config;
    config.rules.push_back(basicRule(100, 200));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    engine.evaluate(100, {valueSample(series, 90.0, 100)});
    const Alert* alert = findAlert(engine, fp);
    CHECK_EQ(alert->state, AlertState::Firing);

    // Condition fails: enter KeepFiring with a deadline.
    engine.evaluate(200, {valueSample(series, 10.0, 200)});
    alert = findAlert(engine, fp);
    CHECK_EQ(alert->state, AlertState::KeepFiring);
    CHECK_EQ(alert->keep_firing_until, 400);

    // Re-assert one tick before the deadline: instantly back to Firing,
    // active_since/fired_at are preserved (for is not re-run).
    engine.evaluate(399, {valueSample(series, 95.0, 399)});
    alert = findAlert(engine, fp);
    CHECK_EQ(alert->state, AlertState::Firing);
    CHECK_EQ(alert->keep_firing_until, 0);
    CHECK_EQ(alert->active_since, 0);
    CHECK_EQ(alert->fired_at, 100);
}

TEST(StateMachine, keepFiringExpiresToInactive) {
    EngineConfig config;
    config.rules.push_back(basicRule(100, 200));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    engine.evaluate(100, {valueSample(series, 90.0, 100)});
    engine.evaluate(200, {valueSample(series, 10.0, 200)});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::KeepFiring);

    engine.evaluate(399, {valueSample(series, 10.0, 399)});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::KeepFiring);

    engine.evaluate(400, {valueSample(series, 10.0, 400)});
    CHECK_TRUE(findAlert(engine, fp) == nullptr);

    // Re-trigger after expiry must run the full for-duration again.
    engine.evaluate(450, {valueSample(series, 90.0, 450)});
    const Alert* alert = findAlert(engine, fp);
    CHECK_TRUE(alert != nullptr);
    CHECK_EQ(alert->state, AlertState::Pending);
    CHECK_EQ(alert->active_since, 450);
}

TEST(StateMachine, zeroForFiresImmediatelyAndZeroKeepRecoversAtOnce) {
    EngineConfig config;
    config.rules.push_back(basicRule(0, 0));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::Firing);

    engine.evaluate(10, {valueSample(series, 1.0, 10)});
    CHECK_TRUE(findAlert(engine, fp) == nullptr);
}

TEST(StateMachine, thresholdEdgeIsInclusiveForGte) {
    AlertRule rule = basicRule(0, 0);
    rule.op = CmpOp::Gte;
    rule.threshold = 80.0;
    EngineConfig config;
    config.rules.push_back(rule);
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 80.0, 0)});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::Firing);

    engine.evaluate(10, {valueSample(series, 79.99, 10)});
    CHECK_TRUE(findAlert(engine, fp) == nullptr);
}

}  // namespace alerteng::test
