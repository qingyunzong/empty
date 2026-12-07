#include "alerteng/alert_engine.hpp"
#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace alerteng::test {

TEST(Matchers, eqAndNeqIncludingAbsentKey) {
    Labels labels = labelsOf({{"env", "prod"}, {"team", "a"}});

    CHECK_TRUE(Matcher::eq("env", "prod").matches(labels));
    CHECK_FALSE(Matcher::eq("env", "dev").matches(labels));
    CHECK_FALSE(Matcher::eq("missing", "x").matches(labels));

    CHECK_TRUE(Matcher::neq("env", "dev").matches(labels));
    CHECK_FALSE(Matcher::neq("env", "prod").matches(labels));
    CHECK_TRUE(Matcher::neq("missing", "x").matches(labels));
}

TEST(Matchers, prefixAndNotPrefix) {
    Labels labels = labelsOf({{"service", "db-primary"}});

    CHECK_TRUE(Matcher::prefix("service", "db").matches(labels));
    CHECK_TRUE(Matcher::prefix("service", "db-primary").matches(labels));
    CHECK_FALSE(Matcher::prefix("service", "web").matches(labels));
    CHECK_FALSE(Matcher::prefix("missing", "db").matches(labels));

    CHECK_TRUE(Matcher::notPrefix("missing", "db").matches(labels));
    CHECK_FALSE(Matcher::notPrefix("service", "db").matches(labels));
}

TEST(Matchers, regexFullMatchWithNfa) {
    Labels labels = labelsOf({{"host", "node-17"}, {"code", "503"}});

    CHECK_TRUE(Matcher::regex("host", "node-[0-9]+").matches(labels));
    CHECK_FALSE(Matcher::regex("host", "node-[0-9]").matches(labels));
    CHECK_TRUE(Matcher::regex("host", "node-(12|17)").matches(labels));
    CHECK_TRUE(Matcher::regex("code", "5..").matches(labels));
    CHECK_TRUE(Matcher::regex("code", "[3-5]0[0-9]").matches(labels));
    CHECK_TRUE(Matcher::regex("host", "node-\\d+").matches(labels));
    CHECK_TRUE(Matcher::regex("host", "(node|web)-\\w+").matches(labels));
    CHECK_FALSE(Matcher::regex("host", "web.*").matches(labels));
    CHECK_TRUE(Matcher::notRegex("host", "web.*").matches(labels));
    CHECK_TRUE(Matcher::notRegex("missing", ".*").matches(labels));
}

TEST(Matchers, regexQuantifiersAndGroups) {
    Labels labels = labelsOf({{"v", "abab"}});

    CHECK_TRUE(Matcher::regex("v", "(ab)+").matches(labels));
    CHECK_FALSE(Matcher::regex("v", "(ab)+c").matches(labels));
    CHECK_TRUE(Matcher::regex("v", "a(bab)?").matches(labelsOf({{"v", "abab"}})));
    CHECK_TRUE(Matcher::regex("v", "a*b*").matches(labelsOf({{"v", "abbb"}})));
    CHECK_TRUE(Matcher::regex("v", "x|abab").matches(labels));
    CHECK_TRUE(Matcher::regex("v", "[^0-9]+").matches(labels));
    CHECK_FALSE(Matcher::regex("v", "[^0-9]+").matches(labelsOf({{"v", "abc1"}})));
}

TEST(Matchers, invalidRegexCompilesToNonMatching) {
    std::string error;
    Matcher matcher = Matcher::regex("v", "a(b", &error);
    CHECK_FALSE(error.empty());
    CHECK_FALSE(matcher.matches(labelsOf({{"v", "ab"}})));
}

TEST(Matchers, fingerprintCanonicalizesInsertionOrder) {
    Labels first;
    first["b"] = "2";
    first["a"] = "1";
    first["c"] = "3";

    Labels second;
    second["c"] = "3";
    second["a"] = "1";
    second["b"] = "2";

    CHECK_EQ(labelFingerprint(first), labelFingerprint(second));

    Labels different = first;
    different["a"] = "9";
    CHECK_TRUE(labelFingerprint(first) != labelFingerprint(different));
}

TEST(Matchers, matcherSetCombinesWithAnd) {
    MatcherSet set = {
        Matcher::eq("env", "prod"),
        Matcher::prefix("service", "db"),
        Matcher::regex("host", "node-\\d+"),
    };
    Labels matching = labelsOf({{"env", "prod"}, {"service", "db-1"}, {"host", "node-2"}});
    Labels failing = labelsOf({{"env", "dev"}, {"service", "db-1"}, {"host", "node-2"}});

    CHECK_TRUE(matchAll(set, matching));
    CHECK_FALSE(matchAll(set, failing));
}

}  // namespace alerteng::test
