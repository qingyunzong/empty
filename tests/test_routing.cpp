#include "alerteng/alert_engine.hpp"
#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace alerteng::test {

namespace {

Route buildTree() {
    Route root;
    root.receiver = "fallback";

    Route team_a;
    team_a.matchers = {Matcher::eq("team", "a")};
    team_a.receiver = "team-a-default";

    Route critical;
    critical.matchers = {Matcher::eq("severity", "critical")};
    critical.receiver = "oncall-a";
    critical.continue_matching = true;

    Route page;
    page.matchers = {Matcher::prefix("service", "db")};
    page.receiver = "dba";
    critical.children.push_back(page);

    Route warning;
    warning.matchers = {Matcher::eq("severity", "warning")};
    warning.receiver = "warn-a";
    team_a.children.push_back(critical);
    team_a.children.push_back(warning);

    Route team_b;
    team_b.matchers = {Matcher::eq("team", "b")};
    team_b.receiver = "team-b";

    root.children.push_back(team_a);
    root.children.push_back(team_b);
    return root;
}

}  // namespace

TEST(Routing, continueBranchFansOutToMultipleReceivers) {
    Route root = buildTree();
    Labels labels = labelsOf({
        {"team", "a"}, {"severity", "critical"}, {"service", "db-primary"}});

    std::vector<std::string> receivers = resolveRoute(root, labels);
    CHECK_EQ(receivers.size(), static_cast<size_t>(3));
    CHECK_EQ(receivers[0], std::string("dba"));
    CHECK_EQ(receivers[1], std::string("oncall-a"));
    CHECK_EQ(receivers[2], std::string("team-a-default"));
}

TEST(Routing, nonContinueFirstMatchStopsSiblingEvaluation) {
    Route root = buildTree();
    Labels labels = labelsOf({{"team", "a"}, {"severity", "warning"}});

    std::vector<std::string> receivers = resolveRoute(root, labels);
    CHECK_EQ(receivers.size(), static_cast<size_t>(1));
    CHECK_EQ(receivers[0], std::string("warn-a"));
}

TEST(Routing, fallbackReceiverWhenNothingMatches) {
    Route root = buildTree();
    Labels labels = labelsOf({{"team", "unknown"}});

    std::vector<std::string> receivers = resolveRoute(root, labels);
    CHECK_EQ(receivers.size(), static_cast<size_t>(1));
    CHECK_EQ(receivers[0], std::string("fallback"));
}

TEST(Routing, matchedLeafWithoutReceiverInheritsParent) {
    Route root = buildTree();
    Labels labels = labelsOf({{"team", "b"}});

    std::vector<std::string> receivers = resolveRoute(root, labels);
    CHECK_EQ(receivers.size(), static_cast<size_t>(1));
    CHECK_EQ(receivers[0], std::string("team-b"));
}

TEST(Routing, continueOnCriticalWithoutDeeperMatchUsesInheritedReceiver) {
    Route root = buildTree();
    Labels labels = labelsOf({{"team", "a"}, {"severity", "critical"}, {"service", "web"}});

    std::vector<std::string> receivers = resolveRoute(root, labels);
    CHECK_EQ(receivers.size(), static_cast<size_t>(2));
    CHECK_EQ(receivers[0], std::string("oncall-a"));
    CHECK_EQ(receivers[1], std::string("team-a-default"));
}

TEST(Routing, duplicateReceiversAreDeduplicated) {
    Route root;
    root.receiver = "same";
    Route first;
    first.matchers = {Matcher::eq("env", "prod")};
    first.receiver = "same";
    first.continue_matching = true;
    Route second;
    second.matchers = {Matcher::eq("env", "prod")};
    second.receiver = "same";
    root.children.push_back(first);
    root.children.push_back(second);

    std::vector<std::string> receivers =
        resolveRoute(root, labelsOf({{"env", "prod"}}));
    CHECK_EQ(receivers.size(), static_cast<size_t>(1));
    CHECK_EQ(receivers[0], std::string("same"));
}

}  // namespace alerteng::test
