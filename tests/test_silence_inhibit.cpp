#include "alerteng/alert_engine.hpp"
#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace alerteng::test {

namespace {

EngineConfig inhibitConfig() {
    AlertRule rule;
    rule.name = "Alert";
    rule.op = CmpOp::Gt;
    rule.threshold = 1.0;
    rule.for_duration = 0;
    rule.keep_firing_for = 0;
    rule.staleness_delta = 1000;

    EngineConfig config;
    config.rules.push_back(rule);
    Route root;
    root.receiver = "default";
    config.route_tree = root;
    return config;
}

Alert makeAlert(const Labels& labels, AlertState state) {
    Alert alert;
    alert.labels = labels;
    alert.fingerprint = Engine::fingerprintOf(labels);
    alert.state = state;
    return alert;
}

}  // namespace

TEST(Silence, halfOpenWindowBoundaries) {
    EngineConfig config = inhibitConfig();
    SilenceRule silence;
    silence.matchers = {Matcher::eq("alertname", "Alert")};
    silence.starts_at = 100;
    silence.ends_at = 200;
    config.silences.push_back(silence);
    Engine engine(std::move(config));
    Labels series = labelsOf({{"host", "a"}});
    uint64_t fp = Engine::fingerprintOf(
        labelsOf({{"alertname", "Alert"}, {"host", "a"}}));

    engine.evaluate(99, {valueSample(series, 2.0, 99)});
    CHECK_TRUE(hasNotification(engine, fp, "default"));

    engine.evaluate(100, {valueSample(series, 2.0, 100)});
    CHECK_FALSE(hasNotification(engine, fp, "default"));

    engine.evaluate(199, {valueSample(series, 2.0, 199)});
    CHECK_FALSE(hasNotification(engine, fp, "default"));

    engine.evaluate(200, {valueSample(series, 2.0, 200)});
    CHECK_TRUE(hasNotification(engine, fp, "default"));
}

TEST(Inhibit, targetSuppressedWhenSourceActiveAndEqualLabelsMatch) {
    InhibitRule inhibit;
    inhibit.source_matchers = {Matcher::eq("severity", "critical")};
    inhibit.target_matchers = {Matcher::eq("severity", "warning")};
    inhibit.equal = {"zone"};

    Labels source_labels = labelsOf({{"alertname", "Alert"}, {"severity", "critical"}, {"zone", "z1"}});
    Labels target_labels = labelsOf({{"alertname", "Alert"}, {"severity", "warning"}, {"zone", "z1"}});
    Alert source = makeAlert(source_labels, AlertState::Firing);
    Alert target = makeAlert(target_labels, AlertState::Firing);

    CHECK_TRUE(matchAll(inhibit.source_matchers, source.labels));
    CHECK_TRUE(matchAll(inhibit.target_matchers, target.labels));

    EngineConfig config = inhibitConfig();
    config.inhibits.push_back(inhibit);
    Engine engine(std::move(config));
    engine.evaluate(0, {valueSample(source_labels, 2.0, 0),
                        valueSample(target_labels, 2.0, 0)});

    uint64_t target_fp = Engine::fingerprintOf(target_labels);
    uint64_t source_fp = Engine::fingerprintOf(source_labels);
    CHECK_TRUE(hasNotification(engine, source_fp, "default"));
    CHECK_FALSE(hasNotification(engine, target_fp, "default"));
}

TEST(Inhibit, mismatchOnEqualLabelBreaksSuppression) {
    InhibitRule inhibit;
    inhibit.source_matchers = {Matcher::eq("severity", "critical")};
    inhibit.target_matchers = {Matcher::eq("severity", "warning")};
    inhibit.equal = {"zone"};

    EngineConfig config = inhibitConfig();
    config.inhibits.push_back(inhibit);
    Engine engine(std::move(config));

    Labels source_labels = labelsOf({{"severity", "critical"}, {"zone", "z1"}});
    Labels target_labels = labelsOf({{"severity", "warning"}, {"zone", "z2"}});
    engine.evaluate(0, {valueSample(source_labels, 2.0, 0),
                        valueSample(target_labels, 2.0, 0)});

    uint64_t target_fp = Engine::fingerprintOf(
        labelsOf({{"alertname", "Alert"}, {"severity", "warning"}, {"zone", "z2"}}));
    CHECK_TRUE(hasNotification(engine, target_fp, "default"));
}

TEST(Inhibit, equalKeyMissingOnBothSidesCountsAsEqual) {
    InhibitRule inhibit;
    inhibit.source_matchers = {Matcher::eq("severity", "critical")};
    inhibit.target_matchers = {Matcher::eq("severity", "warning")};
    inhibit.equal = {"zone", "shard"};

    EngineConfig config = inhibitConfig();
    config.inhibits.push_back(inhibit);
    Engine engine(std::move(config));

    Labels source_labels = labelsOf({{"severity", "critical"}, {"zone", "z1"}});
    Labels target_labels = labelsOf({{"severity", "warning"}, {"zone", "z1"}});
    engine.evaluate(0, {valueSample(source_labels, 2.0, 0),
                        valueSample(target_labels, 2.0, 0)});

    uint64_t target_fp = Engine::fingerprintOf(
        labelsOf({{"alertname", "Alert"}, {"severity", "warning"}, {"zone", "z1"}}));
    CHECK_FALSE(hasNotification(engine, target_fp, "default"));
}

TEST(Inhibit, equalKeyMissingOnOneSideBreaksSuppression) {
    InhibitRule inhibit;
    inhibit.source_matchers = {Matcher::eq("severity", "critical")};
    inhibit.target_matchers = {Matcher::eq("severity", "warning")};
    inhibit.equal = {"zone"};

    EngineConfig config = inhibitConfig();
    config.inhibits.push_back(inhibit);
    Engine engine(std::move(config));

    Labels source_labels = labelsOf({{"severity", "critical"}, {"zone", "z1"}});
    Labels target_labels = labelsOf({{"severity", "warning"}});
    engine.evaluate(0, {valueSample(source_labels, 2.0, 0),
                        valueSample(target_labels, 2.0, 0)});

    uint64_t target_fp = Engine::fingerprintOf(
        labelsOf({{"alertname", "Alert"}, {"severity", "warning"}}));
    CHECK_TRUE(hasNotification(engine, target_fp, "default"));
}

TEST(Inhibit, nonActiveSourceDoesNotSuppress) {
    InhibitRule inhibit;
    inhibit.source_matchers = {Matcher::eq("severity", "critical")};
    inhibit.target_matchers = {Matcher::eq("severity", "warning")};
    inhibit.equal = {"zone"};

    EngineConfig config = inhibitConfig();
    config.inhibits.push_back(inhibit);
    Engine engine(std::move(config));

    // Source series fails the rule, so no active source alert exists.
    Labels source_labels = labelsOf({{"severity", "critical"}, {"zone", "z1"}});
    Labels target_labels = labelsOf({{"severity", "warning"}, {"zone", "z1"}});
    engine.evaluate(0, {valueSample(source_labels, 0.5, 0),
                        valueSample(target_labels, 2.0, 0)});

    uint64_t target_fp = Engine::fingerprintOf(
        labelsOf({{"alertname", "Alert"}, {"severity", "warning"}, {"zone", "z1"}}));
    CHECK_TRUE(hasNotification(engine, target_fp, "default"));
}

TEST(Inhibit, keepFiringSourceStillSuppresses) {
    InhibitRule inhibit;
    inhibit.source_matchers = {Matcher::eq("severity", "critical")};
    inhibit.target_matchers = {Matcher::eq("severity", "warning")};
    inhibit.equal = {"zone"};

    EngineConfig config = inhibitConfig();
    config.rules[0].keep_firing_for = 500;
    config.inhibits.push_back(inhibit);
    Engine engine(std::move(config));

    Labels source_labels = labelsOf({{"severity", "critical"}, {"zone", "z1"}});
    Labels target_labels = labelsOf({{"severity", "warning"}, {"zone", "z1"}});
    engine.evaluate(0, {valueSample(source_labels, 2.0, 0),
                        valueSample(target_labels, 2.0, 0)});
    // Source condition drops but stays active via KeepFiring.
    engine.evaluate(10, {valueSample(source_labels, 0.1, 10),
                         valueSample(target_labels, 2.0, 10)});

    uint64_t target_fp = Engine::fingerprintOf(
        labelsOf({{"alertname", "Alert"}, {"severity", "warning"}, {"zone", "z1"}}));
    CHECK_FALSE(hasNotification(engine, target_fp, "default"));
}

TEST(Inhibit, alertNeverSuppressesItself) {
    InhibitRule inhibit;
    inhibit.source_matchers = {Matcher::eq("alertname", "Alert")};
    inhibit.target_matchers = {Matcher::eq("alertname", "Alert")};
    inhibit.equal = {};

    EngineConfig config = inhibitConfig();
    config.inhibits.push_back(inhibit);
    Engine engine(std::move(config));

    Labels labels = labelsOf({{"host", "a"}});
    engine.evaluate(0, {valueSample(labels, 2.0, 0)});
    uint64_t fp = Engine::fingerprintOf(
        labelsOf({{"alertname", "Alert"}, {"host", "a"}}));
    CHECK_TRUE(hasNotification(engine, fp, "default"));
    CHECK_EQ(engine.alerts().size(), static_cast<size_t>(1));
}

}  // namespace alerteng::test
