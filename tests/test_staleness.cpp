#include "alerteng/alert_engine.hpp"
#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace alerteng::test {

namespace {

AlertRule stalenessRule(DurationMs keep) {
    AlertRule rule;
    rule.name = "HighCpu";
    rule.op = CmpOp::Gt;
    rule.threshold = 80.0;
    rule.for_duration = 0;
    rule.keep_firing_for = keep;
    rule.staleness_delta = 100;
    return rule;
}

}  // namespace

TEST(Staleness, shortGapReusesLastValue) {
    EngineConfig config;
    config.rules.push_back(stalenessRule(0));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::Firing);

    // No sample at t=50/100; age within staleness_delta (inclusive) keeps the value.
    engine.evaluate(50, {});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::Firing);
    engine.evaluate(100, {});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::Firing);
}

TEST(Staleness, timeoutBeyondStalenessTreatsSeriesAsAbsent) {
    EngineConfig config;
    config.rules.push_back(stalenessRule(0));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    engine.evaluate(101, {});
    CHECK_TRUE(findAlert(engine, fp) == nullptr);
}

TEST(Staleness, staleMarkerTerminatesImmediatelyEvenInsideDelta) {
    EngineConfig config;
    config.rules.push_back(stalenessRule(300));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    engine.evaluate(10, {staleSample(series, 10)});
    const Alert* alert = findAlert(engine, fp);
    CHECK_TRUE(alert != nullptr);
    CHECK_EQ(alert->state, AlertState::KeepFiring);
    CHECK_EQ(alert->keep_firing_until, 310);
}

TEST(Staleness, freshSampleAfterStaleMarkerRevivesSeries) {
    EngineConfig config;
    config.rules.push_back(stalenessRule(300));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    engine.evaluate(10, {staleSample(series, 10)});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::KeepFiring);

    engine.evaluate(20, {valueSample(series, 95.0, 20)});
    const Alert* alert = findAlert(engine, fp);
    CHECK_EQ(alert->state, AlertState::Firing);
    CHECK_EQ(alert->keep_firing_until, 0);
}

TEST(Staleness, gapThenRecoveryEvaluatesCarriedValueBeforeNewSample) {
    EngineConfig config;
    config.rules.push_back(stalenessRule(0));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    engine.evaluate(60, {});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::Firing);
    engine.evaluate(90, {valueSample(series, 5.0, 90)});
    CHECK_TRUE(findAlert(engine, fp) == nullptr);
}

TEST(Staleness, timeoutWithKeepFiringCountsDownThenExpires) {
    EngineConfig config;
    config.rules.push_back(stalenessRule(200));
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(labelsOf({{"alertname", "HighCpu"}, {"host", "a"}}));

    engine.evaluate(0, {valueSample(series, 90.0, 0)});
    engine.evaluate(150, {});  // age 150 > delta 100 -> KeepFiring
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::KeepFiring);
    CHECK_EQ(findAlert(engine, fp)->keep_firing_until, 350);

    engine.evaluate(349, {});
    CHECK_EQ(findAlert(engine, fp)->state, AlertState::KeepFiring);
    engine.evaluate(350, {});
    CHECK_TRUE(findAlert(engine, fp) == nullptr);
}

}  // namespace alerteng::test
