#include <gtest/gtest.h>

#include "Health/HealthAggregator.h"
#include "Health/HealthProfileRegistry.h"
#include "Health/HealthTypes.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace
{
HealthProfile makeProfile(const std::string &id = "model")
{
    HealthProfile profile;
    profile.id = id;
    profile.displayName = "模型";
    profile.attentionWindowSeconds = 300;
    profile.attentionMinFailures = 3;
    profile.attentionMinRatio = 0.5;
    profile.transientWindowSeconds = 300;
    profile.transientMinFailures = 8;
    profile.transientMinRatio = 0.8;
    profile.transientMinDurationSeconds = 60;
    profile.recoverySuccesses = 3;
    profile.recoveryQuietSeconds = 60;
    profile.minOutageToReportSeconds = 60;
    profile.alertCooldownSeconds = 3600;
    profile.maxAlertCooldownSeconds = 28800;
    return profile;
}

HealthSignal okSignal(const std::string &subject)
{
    HealthSignal signal;
    signal.sourceId = "model";
    signal.subject = subject;
    signal.ok = true;
    return signal;
}

HealthSignal failedSignal(const std::string &subject, HealthSeverity severity, int code = 0,
                          const std::string &detail = {})
{
    HealthSignal signal;
    signal.sourceId = "model";
    signal.subject = subject;
    signal.ok = false;
    signal.severity = severity;
    signal.code = code;
    signal.detail = detail;
    return signal;
}

void reportFailures(HealthAggregator &aggregator, const std::string &subject,
                    HealthSeverity severity, int count, int code = 0,
                    const std::string &detail = {})
{
    for (int i = 0; i < count; ++i)
        aggregator.report(failedSignal(subject, severity, code, detail));
}

bool hasEvent(const std::vector<HealthEvent> &events, const std::string &subject,
              HealthEventKind kind)
{
    return std::any_of(events.begin(), events.end(), [&](const HealthEvent &event) {
        return event.subject == subject && event.kind == kind;
    });
}

std::size_t utf8Chars(const std::string &text)
{
    std::size_t count = 0;
    for (unsigned char c : text)
        if ((c & 0xC0) != 0x80)
            ++count;
    return count;
}
} // namespace

TEST(HealthAggregatorTest, BelowThresholdProducesNoEvent)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 2, 500, "余额不足");
    EXPECT_TRUE(aggregator.collect(now).empty());
}

TEST(HealthAggregatorTest, AttentionNeedsBothCountAndRatio)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    // 3 次失败 + 3 次成功 = 50%，达到阈值
    reportFailures(aggregator, "good", HealthSeverity::NeedsAttention, 3, 401, "权限被拒");
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("good"));

    // 3 次失败 + 4 次成功 ≈ 43%，比例不够
    reportFailures(aggregator, "bad", HealthSeverity::NeedsAttention, 3, 401, "权限被拒");
    for (int i = 0; i < 4; ++i)
        aggregator.report(okSignal("bad"));

    const std::vector<HealthEvent> events = aggregator.collect(now);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "good", HealthEventKind::Alert));
    EXPECT_FALSE(hasEvent(events, "bad", HealthEventKind::Alert));

    const HealthEvent &event = events[0];
    EXPECT_EQ(event.sourceId, "model");
    EXPECT_EQ(event.displayName, "模型");
    EXPECT_EQ(event.severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(event.code, 401);
    EXPECT_EQ(event.detail, "权限被拒");
    EXPECT_EQ(event.windowFailures, 3);
    EXPECT_EQ(event.windowAttempts, 6);

    const std::string text = HealthAggregator::format(event);
    EXPECT_NE(text.find("【自检】"), std::string::npos);
    EXPECT_NE(text.find("模型"), std::string::npos);
    EXPECT_NE(text.find("good"), std::string::npos);
    EXPECT_NE(text.find("需要处理"), std::string::npos);
    EXPECT_NE(text.find("code=401"), std::string::npos);
    EXPECT_NE(text.find("权限被拒"), std::string::npos);
    EXPECT_NE(text.find("最近 5 分钟内失败 3 次、成功 3 次"), std::string::npos) << text;
}

TEST(HealthAggregatorTest, AlertUsesLastFailureOfItsOwnClass)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention, 401, "权限被拒"));
    aggregator.report(failedSignal("m1", HealthSeverity::Transient, 429, "触发限流"));
    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention, 401, "权限被拒"));
    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention, 401, "权限被拒"));

    const std::vector<HealthEvent> events = aggregator.collect(now);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(events[0].code, 401);
    EXPECT_EQ(events[0].detail, "权限被拒");
}

// 没有状态码的来源（如配置引用检查）不写 "code=0"
TEST(HealthAggregatorTest, FormatOmitsMissingStatusCode)
{
    HealthEvent event;
    event.kind = HealthEventKind::Alert;
    event.displayName = "配置";
    event.subject = "chat.default_model";
    event.severity = HealthSeverity::NeedsAttention;
    event.detail = "引用的模型不在注册表中";
    event.windowFailures = 1;
    event.windowAttempts = 1;

    const std::string text = HealthAggregator::format(event);
    EXPECT_EQ(text.find("code="), std::string::npos);
    EXPECT_NE(text.find("原因：引用的模型不在注册表中"), std::string::npos);
    EXPECT_NE(text.find("失败 1 次、成功 0 次"), std::string::npos);
}

TEST(HealthAggregatorTest, TransientNeedsCountRatioAndDuration)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "slow", HealthSeverity::Transient, 8, 429, "触发限流");
    // 第一次失败才刚发生，尚未持续 60 秒
    EXPECT_TRUE(aggregator.collect(now).empty());

    now = 1060;
    const std::vector<HealthEvent> events = aggregator.collect(now);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "slow", HealthEventKind::Alert));
    EXPECT_EQ(events[0].severity, HealthSeverity::Transient);
    EXPECT_EQ(events[0].windowFailures, 8);
    EXPECT_EQ(events[0].windowAttempts, 8);
    EXPECT_NE(HealthAggregator::format(events[0]).find("临时故障"), std::string::npos);
}

TEST(HealthAggregatorTest, TransientRatioBelowProfileDoesNotFire)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "noisy", HealthSeverity::Transient, 8, 500, "超时");
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("noisy"));

    now = 1060;
    EXPECT_TRUE(aggregator.collect(now).empty()); // 8/11 ≈ 73% < 80%
}

TEST(HealthAggregatorTest, RecoveryRequiresConsecutiveSuccesses)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.minOutageToReportSeconds = 0; // 本用例只验证“连续成功”的计数
    profile.recoveryQuietSeconds = 0;     // 安静期另有专门用例
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    now = 1000;
    ASSERT_EQ(aggregator.collect(now).size(), 1U);

    // 2 次成功不够
    now = 1010;
    aggregator.report(okSignal("m1"));
    aggregator.report(okSignal("m1"));
    now = 1011;
    EXPECT_TRUE(aggregator.collect(now).empty());

    // 一次失败把连续成功清零
    now = 1012;
    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention));
    now = 1015;
    EXPECT_TRUE(aggregator.collect(now).empty()); // 失败后不恢复；同一类警仍在冷却期

    // 再连续 3 次成功才恢复
    now = 1020;
    aggregator.report(okSignal("m1"));
    aggregator.report(okSignal("m1"));
    aggregator.report(okSignal("m1"));
    now = 1022;
    const std::vector<HealthEvent> events = aggregator.collect(now);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "m1", HealthEventKind::Recovery));
    EXPECT_EQ(events[0].outageSeconds, 22);
    EXPECT_NE(HealthAggregator::format(events[0]).find("已恢复"), std::string::npos);
}

TEST(HealthAggregatorTest, AlertDoesNotImmediatelyRecoverOnPreexistingSuccesses)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.minOutageToReportSeconds = 0;
    profile.recoveryQuietSeconds = 0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    // 先失败后成功：报警时窗口比例仍达标，但成功发生在报警之前
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("m1"));
    ASSERT_TRUE(hasEvent(aggregator.collect(now), "m1", HealthEventKind::Alert));
    EXPECT_TRUE(aggregator.collect(now).empty()); // 不能借用报警前的成功立即恢复

    now = 1010;
    aggregator.report(okSignal("m1"));
    aggregator.report(okSignal("m1"));
    aggregator.report(okSignal("m1"));
    EXPECT_TRUE(hasEvent(aggregator.collect(1010), "m1", HealthEventKind::Recovery));
}

TEST(HealthAggregatorTest, ShortOutageClearsStateWithoutRecoveryMessageAndRearmsThresholds)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile(); // minOutageToReportSeconds = 60
    profile.recoveryQuietSeconds = 0;      // 本用例看的是“中断太短不报恢复”
    profile.alertCooldownSeconds = 10;     // 冷却不挡住“重新满足阈值就报”
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(now).size(), 1U);

    // 中断只有 12 秒：连续成功清状态，但不产出恢复消息
    now = 1010;
    aggregator.report(okSignal("m1"));
    aggregator.report(okSignal("m1"));
    aggregator.report(okSignal("m1"));
    now = 1012;
    EXPECT_TRUE(aggregator.collect(now).empty());

    // 恢复后再坏：必须重新满足阈值，一次失败不报
    now = 1020;
    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention));
    EXPECT_TRUE(aggregator.collect(1020).empty());

    // 凑够 3 次才重新报警
    now = 1021;
    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention));
    now = 1022;
    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention));
    EXPECT_TRUE(hasEvent(aggregator.collect(1022), "m1", HealthEventKind::Alert));
}

TEST(HealthAggregatorTest, SameClassIsSuppressedInsideCooldown)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.alertCooldownSeconds = 100;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);

    // 基础冷却 100 秒：到点之前不重复报
    now = 1010;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    EXPECT_TRUE(aggregator.collect(1010).empty());

    // 第一次重复的冷却翻倍成 200 秒：1050 还不报
    now = 1050;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    EXPECT_TRUE(aggregator.collect(1050).empty());

    // 1000 + 200 = 1200 才报
    now = 1200;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    const std::vector<HealthEvent> events = aggregator.collect(1200);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "m1", HealthEventKind::Alert));
}

TEST(HealthAggregatorTest, SubjectCapEvictsLeastRecentlyUpdated)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    // victim 先攒 2 次失败（差一次到阈值）
    reportFailures(aggregator, "victim", HealthSeverity::NeedsAttention, 2);

    // 填满其余 63 个对象；用更晚的时刻让 victim 严格成为最久未更新的那个
    now = 1001;
    for (std::size_t i = 0; i + 1 < HealthAggregator::kMaxTrackedSubjects; ++i)
        aggregator.report(okSignal("other" + std::to_string(i)));
    EXPECT_EQ(aggregator.trackedSubjectCount(), HealthAggregator::kMaxTrackedSubjects);

    // 碰一下 other0，让 victim 成为最久未更新的对象
    now = 1002;
    aggregator.report(okSignal("other0"));

    // 第 65 个对象进来，淘汰 victim
    now = 1003;
    aggregator.report(okSignal("newcomer"));
    EXPECT_EQ(aggregator.trackedSubjectCount(), HealthAggregator::kMaxTrackedSubjects);

    // victim 的记录已被淘汰：新增一次失败只从 1 开始，不报警
    now = 1004;
    aggregator.report(failedSignal("victim", HealthSeverity::NeedsAttention));
    const std::vector<HealthEvent> events = aggregator.collect(1004);
    EXPECT_FALSE(hasEvent(events, "victim", HealthEventKind::Alert));
    EXPECT_EQ(aggregator.trackedSubjectCount(), HealthAggregator::kMaxTrackedSubjects);
}

// 模型服务的报错写进日志前也经这个函数（ChatService，#25）：密钥抹掉，其余的字留着供排障
TEST(HealthAggregatorTest, SanitizeKeepsTheReasonAndHidesOnlyTheKeys)
{
    EXPECT_EQ(HealthAggregator::sanitizeDetail("Incorrect API key provided: sk-test0123."),
              "Incorrect API key provided: [已隐藏].");
    EXPECT_EQ(HealthAggregator::sanitizeDetail("header was\nauthorization: bearer abc123"),
              "header was authorization: bearer [已隐藏]");
    EXPECT_EQ(HealthAggregator::sanitizeDetail("token 0123456789abcdef0123456789abcdef expired"),
              "token [已隐藏] expired");
    EXPECT_EQ(HealthAggregator::sanitizeDetail("余额不足，请充值"), "余额不足，请充值");
    EXPECT_EQ(HealthAggregator::sanitizeDetail(""), "");
}

TEST(HealthAggregatorTest, DetailIsSanitizedAndTruncated)
{
    const std::string secret = "sk-abcdefghijklmnopqrstuvwxyz0123456789";
    const std::string bearerSecret = "abcdefghijklmnop";
    const std::string longToken(40, 'A');
    std::string longText;
    for (int i = 0; i < 300; ++i)
        longText += "坏";

    const std::string detail =
        "余额不足 " + secret + " Bearer " + bearerSecret + " " + longToken + " " + longText;
    const std::string clean = HealthAggregator::sanitizeDetail(detail);
    EXPECT_EQ(clean.find(secret), std::string::npos);
    EXPECT_EQ(clean.find(bearerSecret), std::string::npos);
    EXPECT_EQ(clean.find(longToken), std::string::npos);
    EXPECT_NE(clean.find("[已隐藏]"), std::string::npos);
    EXPECT_EQ(utf8Chars(clean), HealthAggregator::kMaxDetailChars);

    // 汇总器存下来的 detail 也已经是净化后的
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 2000;
    HealthAggregator aggregator(registry, [&now] { return now; });
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 402, detail);
    const std::vector<HealthEvent> events = aggregator.collect(now);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].detail.find(secret), std::string::npos);
    EXPECT_EQ(events[0].detail.find(bearerSecret), std::string::npos);
    EXPECT_EQ(events[0].detail.find(longToken), std::string::npos);
}

TEST(HealthAggregatorTest, UnregisteredSourceIsDropped)
{
    HealthProfileRegistry registry;
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    aggregator.report(failedSignal("unknown", HealthSeverity::NeedsAttention));
    EXPECT_TRUE(aggregator.collect(now).empty());
    EXPECT_EQ(aggregator.trackedSubjectCount(), 0U);
}

TEST(HealthAggregatorTest, SamplesOutsideWindowDoNotCount)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    now = 1301; // 窗口 300 秒，样本全部过期
    EXPECT_TRUE(aggregator.collect(now).empty());
}

// 间歇故障（坏了又缓过来、再坏）在一小时内只报一次：恢复不重置冷却，
// 所以不会“报警→恢复→再报警”地刷屏。
TEST(HealthAggregatorTest, IntermittentFaultReportsOnceWithinCooldown)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile()); // 冷却 3600，安静期 60，恢复需 3 次成功
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    int alerts = 0;
    int recoveries = 0;
    // 30 个来回：每次 3 失败 → 判定，3 成功 → 判定，时间前进 10 秒
    for (int round = 0; round < 30; ++round)
    {
        reportFailures(aggregator, "flaky", HealthSeverity::NeedsAttention, 3, 503, "上游抖动");
        for (const HealthEvent &event : aggregator.collect(now))
            (event.kind == HealthEventKind::Alert ? alerts : recoveries) += 1;

        now += 10;
        for (int i = 0; i < 3; ++i)
            aggregator.report(okSignal("flaky"));
        for (const HealthEvent &event : aggregator.collect(now))
            (event.kind == HealthEventKind::Alert ? alerts : recoveries) += 1;
        now += 10;
    }

    EXPECT_EQ(alerts, 1);
    EXPECT_EQ(recoveries, 0); // 安静期没到，就还没恢复
}

// 恢复要等安静期：连续成功够数但距最近一次失败还不够久，不算恢复
TEST(HealthAggregatorTest, RecoveryWaitsForQuietPeriod)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.recoveryQuietSeconds = 600;
    profile.minOutageToReportSeconds = 0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);

    // 3 次成功，但距最近一次失败只有 10 秒：不恢复
    now = 1010;
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("m1"));
    EXPECT_TRUE(aggregator.collect(1010).empty());

    // 安静期到（1000 + 600）才恢复，中断时长从报警起始算
    now = 1600;
    const std::vector<HealthEvent> events = aggregator.collect(1600);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "m1", HealthEventKind::Recovery));
    EXPECT_EQ(events[0].outageSeconds, 600);

    // 恢复不重置同类报警的冷却：马上再坏，也要等冷却到了才报
    now = 1610;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    EXPECT_TRUE(aggregator.collect(1610).empty());
}

// 持续故障：报警间隔按 1×、2×、4×…… 翻倍，封顶 maxAlertCooldownSeconds
TEST(HealthAggregatorTest, RepeatedAlertsBackOffExponentiallyAndCap)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.alertCooldownSeconds = 100;
    profile.maxAlertCooldownSeconds = 800;
    profile.recoverySuccesses = 1000; // 本用例不让它恢复
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    std::vector<std::int64_t> alertTimes;
    for (int step = 0; step < 250; ++step)
    {
        aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention, 503, "上游不可用"));
        for (const HealthEvent &event : aggregator.collect(now))
            if (event.kind == HealthEventKind::Alert)
                alertTimes.push_back(now);
        now += 10;
    }

    // 第 3 次失败（1020）才够阈值；之后间隔 100、200、400、800、800（封顶）
    const std::vector<std::int64_t> expected = {1020, 1120, 1320, 1720, 2520, 3320};
    ASSERT_EQ(alertTimes.size(), expected.size());
    EXPECT_EQ(alertTimes, expected);
}

// 短中断没有报出恢复消息：状态清了，但翻倍计数不归零
//（第一次报警后间隔 base；第二次报警后间隔 2×base，而不是从头再来）
TEST(HealthAggregatorTest, UnreportedRecoveryKeepsBackoffCounter)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.alertCooldownSeconds = 100;
    profile.recoveryQuietSeconds = 0;
    profile.minOutageToReportSeconds = 60; // 中断 10 秒 < 60，不报恢复
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);

    // 中断 10 秒：连续成功清状态，但不产出恢复消息（因此翻倍计数保留在 1）
    now = 1010;
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("m1"));
    EXPECT_TRUE(aggregator.collect(1010).empty());

    // 再坏：第一次报警后的间隔仍是 base=100，1100 报第二次
    now = 1100;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1100).size(), 1U);

    // 第二次报警后的间隔是 2×100=200：1200 还不到，1300 才报
    //（如果短中断把翻倍计数清零了，这里 1200 就会报）
    now = 1200;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    EXPECT_TRUE(aggregator.collect(1200).empty());

    now = 1300;
    const std::vector<HealthEvent> events = aggregator.collect(1300);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "m1", HealthEventKind::Alert));
}

// 每个对象的样本数有上限：窗口再长，也只留最近 kMaxSamplesPerSubject 个
TEST(HealthAggregatorTest, SamplesPerSubjectAreCapped)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.attentionWindowSeconds = 3600;
    profile.attentionMinRatio = 1.0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "hot", HealthSeverity::NeedsAttention,
                   static_cast<int>(HealthAggregator::kMaxSamplesPerSubject) + 44);
    const std::vector<HealthEvent> events = aggregator.collect(now);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].windowFailures,
              static_cast<int>(HealthAggregator::kMaxSamplesPerSubject));
}

// 淘汰对象时优先淘汰“没在报警”的：正在报警的对象不能悄悄消失（否则永远收不到恢复）
TEST(HealthAggregatorTest, EvictionPrefersSubjectsThatAreNotAlerting)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    // loud：报警中
    reportFailures(aggregator, "loud", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);

    // 其余 63 个是安静对象，时间更晚
    now = 1001;
    for (std::size_t i = 0; i + 1 < HealthAggregator::kMaxTrackedSubjects; ++i)
        aggregator.report(okSignal("idle" + std::to_string(i)));
    EXPECT_EQ(aggregator.trackedSubjectCount(), HealthAggregator::kMaxTrackedSubjects);

    // 第 65 个进来：被淘汰的是最久未更新的安静对象，报警中的 loud 留着
    now = 1002;
    aggregator.report(okSignal("newcomer"));
    EXPECT_TRUE(aggregator.hasSubject("model", "loud"));
    EXPECT_TRUE(aggregator.hasSubject("model", "newcomer"));
    EXPECT_EQ(aggregator.trackedSubjectCount(), HealthAggregator::kMaxTrackedSubjects);
}

// 全都在报警中：只能按最久未更新淘汰（资源上限压过语义），并记一条 WARNING
TEST(HealthAggregatorTest, AllAlertingFallsBackToOldestSubject)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.attentionMinFailures = 1;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    for (std::size_t i = 0; i < HealthAggregator::kMaxTrackedSubjects; ++i)
    {
        now = 1000 + static_cast<std::int64_t>(i);
        aggregator.report(failedSignal("s" + std::to_string(i), HealthSeverity::NeedsAttention));
    }
    // 全部样本都还在 300 秒窗口内
    EXPECT_EQ(aggregator.collect(now).size(), HealthAggregator::kMaxTrackedSubjects);

    now = 3000;
    aggregator.report(okSignal("newcomer"));
    EXPECT_EQ(aggregator.trackedSubjectCount(), HealthAggregator::kMaxTrackedSubjects);
    EXPECT_TRUE(aggregator.hasSubject("model", "newcomer"));
    EXPECT_FALSE(aggregator.hasSubject("model", "s0")); // 最久未更新的那个被淘汰
}

// 两类失败各自独立：Attention 报警修好后，即使该对象仍偶发 Transient 失败，
// Attention 也能按自己的安静期报出恢复，并把翻倍计数归零。
TEST(HealthAggregatorTest, TransientNoiseDoesNotBlockAttentionRecovery)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.alertCooldownSeconds = 300;
    profile.maxAlertCooldownSeconds = 2400;
    profile.recoveryQuietSeconds = 60;
    profile.minOutageToReportSeconds = 60;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    // 余额不足：Attention 报警
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 402, "余额不足");
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);

    // 之后每 5 分钟一次 Transient 失败，其间成功不断；Transient 次数远不到阈值
    std::vector<HealthEvent> recoveredEvents;
    for (int step = 0; step < 5; ++step)
    {
        now += 300;
        aggregator.report(failedSignal("m1", HealthSeverity::Transient, 429, "偶发限流"));
        for (int i = 0; i < 3; ++i)
            aggregator.report(okSignal("m1"));
        for (HealthEvent &event : aggregator.collect(now))
        {
            EXPECT_EQ(event.severity, HealthSeverity::NeedsAttention) << "只有 Attention 在报警";
            EXPECT_EQ(event.kind, HealthEventKind::Recovery);
            recoveredEvents.push_back(std::move(event));
        }
    }
    ASSERT_EQ(recoveredEvents.size(), 1U);
    EXPECT_NE(HealthAggregator::format(recoveredEvents[0]).find("需要处理"), std::string::npos)
        << "恢复消息要说明恢复的是哪一类";
}

// 报出了恢复消息之后，这一类的翻倍计数归零：下一次报警只等基础冷却
TEST(HealthAggregatorTest, ReportedRecoveryResetsBackoffStreak)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.alertCooldownSeconds = 300;
    profile.maxAlertCooldownSeconds = 2400;
    profile.recoveryQuietSeconds = 60;
    profile.minOutageToReportSeconds = 60;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 402, "余额不足");
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);

    // 300 秒后完全好了：恢复消息报出（中断 300 ≥ 60），翻倍计数归零
    now = 1300;
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("m1"));
    ASSERT_EQ(aggregator.collect(1300).size(), 1U);

    // 再坏：距上次报警 450 秒。基础冷却 300 → 报；若翻倍计数没归零（2×600）则不该报
    now = 1450;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 402, "再次余额不足");
    const std::vector<HealthEvent> events = aggregator.collect(1450);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "m1", HealthEventKind::Alert));
}

// 反过来：Transient 报警期间零星 Attention 失败不打断 Transient 的恢复；
// 但 Attention 自己满足阈值时照常报警。
TEST(HealthAggregatorTest, AttentionNoiseDoesNotBlockTransientRecovery)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.recoveryQuietSeconds = 60;
    profile.minOutageToReportSeconds = 60;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    // 8 次限流：要持续 60 秒才报
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 429, "限流");
    EXPECT_TRUE(aggregator.collect(1000).empty());
    now = 1060;
    ASSERT_EQ(aggregator.collect(1060).size(), 1U);

    // 一次 Attention 失败 + 3 次成功：Transient 的连续成功与安静期都不受影响
    now = 1120;
    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention, 401, "一次鉴权失败"));
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("m1"));

    std::vector<HealthEvent> events = aggregator.collect(1120);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "m1", HealthEventKind::Recovery));
    EXPECT_EQ(events[0].severity, HealthSeverity::Transient);

    // Attention 自己凑够阈值（累计 4 次）就照常报警
    now = 1200;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 401, "权限被拒");
    events = aggregator.collect(1200);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "m1", HealthEventKind::Alert));
    EXPECT_EQ(events[0].severity, HealthSeverity::NeedsAttention);
}

// 两类都在报警：各自独立判定恢复，各出一条带类别的恢复消息
TEST(HealthAggregatorTest, BothClassesRecoverIndependently)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.recoveryQuietSeconds = 60;
    profile.minOutageToReportSeconds = 60;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    // 先是临时故障持续够时长报出；之后才出现需要处理的失败，也照常报出——
    // “需要处理时压住临时故障”只拦新的临时报警，不拦已经挂着的
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 429, "限流");
    EXPECT_TRUE(aggregator.collect(1000).empty()); // 还没持续够
    now = 1060;
    const std::vector<HealthEvent> transientAlerts = aggregator.collect(1060);
    ASSERT_EQ(transientAlerts.size(), 1U);
    EXPECT_EQ(transientAlerts[0].severity, HealthSeverity::Transient);
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 402, "余额不足");
    const std::vector<HealthEvent> attentionAlerts = aggregator.collect(1060);
    ASSERT_EQ(attentionAlerts.size(), 1U);
    EXPECT_EQ(attentionAlerts[0].severity, HealthSeverity::NeedsAttention);

    now = 1200;
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("m1"));
    const std::vector<HealthEvent> recoveries = aggregator.collect(1200);
    ASSERT_EQ(recoveries.size(), 2U);
    std::set<HealthSeverity> severities;
    for (const HealthEvent &event : recoveries)
    {
        EXPECT_EQ(event.kind, HealthEventKind::Recovery);
        severities.insert(event.severity);
    }
    EXPECT_EQ(severities.size(), 2U);
}

// 高频对象：样本被 256 条上限挤出后，“持续时长”仍按本轮故障的首次失败算
TEST(HealthAggregatorTest, TransientDurationSurvivesSampleCap)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile()); // 窗口 300、8 次、80%、持续 60 秒
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    // 每秒 10 次失败，持续 5 分钟：样本队列早已被 256 条上限截断
    for (int second = 0; second <= 300; ++second)
    {
        now = 1000 + second;
        for (int i = 0; i < 10; ++i)
            aggregator.report(failedSignal("m1", HealthSeverity::Transient, 429, "限流"));
        if (second < 60)
        {
            EXPECT_TRUE(aggregator.collect(now).empty()) << second;
        }
    }

    const std::vector<HealthEvent> events = aggregator.collect(1300);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_TRUE(hasEvent(events, "m1", HealthEventKind::Alert));
    EXPECT_EQ(events[0].firstFailureAt, 1000); // 首次失败是这一轮故障的起点，不是被挤剩的第一条
    EXPECT_GE(1300 - events[0].firstFailureAt, 60);
}

// 持续故障跨窗口：首次失败保持这次故障真正的开始时刻，不被窗口重置。
// 覆盖 Attention 每 250 秒一次失败、跨两个窗口，中间一次报警被冷却挡住，之后再恢复。
TEST(HealthAggregatorTest, FailureStartIsKeptAcrossWindows)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.attentionWindowSeconds = 900;
    profile.attentionMinFailures = 3;
    profile.attentionMinRatio = 0.0;
    profile.recoverySuccesses = 1;
    profile.recoveryQuietSeconds = 0;
    profile.minOutageToReportSeconds = 0;
    profile.alertCooldownSeconds = 1500;
    profile.maxAlertCooldownSeconds = 100000;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    std::vector<HealthEvent> alerts;
    std::vector<HealthEvent> recoveries;
    const auto pump = [&]()
    {
        for (HealthEvent &event : aggregator.collect(now))
            (event.kind == HealthEventKind::Alert ? alerts : recoveries).push_back(std::move(event));
    };

    // 每 250 秒一次失败，一直持续到跨过窗口（900 秒）
    for (now = 1000; now <= 2750; now += 250)
    {
        aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention, 402, "余额不足"));
        pump();
    }
    // 第一次报警在 1500（1000、1250、1500 三次）
    ASSERT_EQ(alerts.size(), 1U);
    EXPECT_EQ(alerts[0].firstFailureAt, 1000);

    // 3000：冷却（1500 秒）刚到期；窗口里还有 2250/2500/2750 三次失败，
    // 但 1000 已经滚出窗口——旧实现会在这里清空首次失败、以 -1 报警
    now = 3000;
    pump();
    ASSERT_EQ(alerts.size(), 2U);
    EXPECT_EQ(alerts[1].firstFailureAt, 1000) << "首次失败要保持这次故障真正的开始时刻";

    // 恢复：中断时长从首次失败算到恢复
    now = 3050;
    aggregator.report(okSignal("m1"));
    pump();
    ASSERT_EQ(recoveries.size(), 1U);
    EXPECT_EQ(recoveries[0].firstFailureAt, 1000);
    EXPECT_EQ(recoveries[0].outageSeconds, 3050 - 1000);
    EXPECT_LT(recoveries[0].outageSeconds, 86400) << "中断时长不能是几万天";

    // 第二段故障（恢复之后又重新坏）：仍然每 250 秒一次，跨过窗口后再报警
    for (now = 3500; now <= 4500; now += 250)
    {
        aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention, 402, "余额不足"));
        pump();
    }
    now = 4550;
    pump();
    ASSERT_EQ(alerts.size(), 3U) << "第二段故障的报警";
    EXPECT_EQ(alerts[2].firstFailureAt, 3500) << "第二段的首次失败是 3500，而不是被窗口重置后的时刻";

    now = 4600;
    aggregator.report(okSignal("m1"));
    pump();
    ASSERT_EQ(recoveries.size(), 2U);
    EXPECT_EQ(recoveries[1].firstFailureAt, 3500);
    EXPECT_EQ(recoveries[1].outageSeconds, 4600 - 3500);
}

// 持续故障跨窗口时，Transient 的持续时长不被重置：每 250 秒一次失败，
// 过了一个窗口之后仍然每次冷却到期就报（旧实现会因首次失败被清空而停报约 300 秒）。
TEST(HealthAggregatorTest, TransientDurationIsNotResetAcrossWindows)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.transientWindowSeconds = 900;
    profile.transientMinFailures = 3;
    profile.transientMinRatio = 0.0;
    profile.transientMinDurationSeconds = 300;
    profile.alertCooldownSeconds = 100;
    profile.maxAlertCooldownSeconds = 100; // 冷却封顶在 100，不随重复次数翻倍
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    std::vector<std::int64_t> alertTimes;
    std::vector<std::int64_t> firstFailures;
    for (now = 1000; now <= 3500; now += 250)
    {
        aggregator.report(failedSignal("m1", HealthSeverity::Transient, 429, "限流"));
        for (const HealthEvent &event : aggregator.collect(now))
        {
            if (event.kind != HealthEventKind::Alert)
                continue;
            alertTimes.push_back(now);
            firstFailures.push_back(event.firstFailureAt);
        }
    }

    // 从 1500（持续满 300 秒）起，每次冷却到期都报：1500、1750、…、3500
    std::vector<std::int64_t> expected;
    for (std::int64_t at = 1500; at <= 3500; at += 250)
        expected.push_back(at);
    EXPECT_EQ(alertTimes, expected);
    for (const std::int64_t firstFailure : firstFailures)
        EXPECT_EQ(firstFailure, 1000) << "持续故障的首次失败不随窗口滚动";
}


// 一件事只报一次：同一对象已有“需要处理”的报警挂着时，不再另报“临时故障”
// （线上那次：看图密钥失效报了需要处理，同一模型的连接失败又报了一条临时故障）
TEST(HealthAggregatorTest, AttentionAlertSuppressesTransientForTheSameSubject)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile(); // transient：8 次、80%、持续 60 秒
    profile.suppressTransientWhileAttention = true;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 401, "invalid key");
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 503, "无法连接");
    reportFailures(aggregator, "m2", HealthSeverity::Transient, 8, 503, "无法连接");
    const std::vector<HealthEvent> first = aggregator.collect(1000);
    ASSERT_EQ(first.size(), 1U);
    EXPECT_EQ(first[0].severity, HealthSeverity::NeedsAttention);

    now = 1100; // 临时故障早已持续够时长
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 503, "无法连接");
    const std::vector<HealthEvent> later = aggregator.collect(1100);
    EXPECT_FALSE(hasEvent(later, "m1", HealthEventKind::Alert))
        << "m1 的需要处理报警还挂着，临时故障不该另报";
    EXPECT_TRUE(hasEvent(later, "m2", HealthEventKind::Alert))
        << "别的对象不受影响";
}

TEST(HealthAggregatorTest, FormatLeadsWithAdviceAndPlainCounts)
{
    HealthEvent event;
    event.kind = HealthEventKind::Alert;
    event.sourceId = "model";
    event.displayName = "模型";
    event.subject = "deepseek-flash，配置 models.vision";
    event.severity = HealthSeverity::NeedsAttention;
    event.code = 401;
    event.detail = "invalid key";
    event.hint = "密钥无效或已被吊销，请检查配置 models.vision 里的密钥";
    event.windowFailures = 3;
    event.windowAttempts = 3;
    event.windowSeconds = 900;
    event.firstFailureAt = 1000;
    event.collectedAt = 1240;

    const std::string text = HealthAggregator::format(event);
    EXPECT_NE(text.find("【自检】模型（deepseek-flash，配置 models.vision）需要处理："
                        "密钥无效或已被吊销，请检查配置 models.vision 里的密钥。"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("最近 15 分钟内失败 3 次、成功 0 次"), std::string::npos) << text;
    EXPECT_NE(text.find("首次失败于 4 分钟前"), std::string::npos) << text;
}

TEST(HealthAggregatorTest, HintTravelsIntoTheAlertAndIsSanitized)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    for (int i = 0; i < 3; ++i)
    {
        HealthSignal signal = failedSignal("m1", HealthSeverity::NeedsAttention, 401, "invalid");
        signal.hint = "请检查密钥 sk-abcdefghijklmnopqrstuvwxyz123456";
        aggregator.report(std::move(signal));
    }
    const std::vector<HealthEvent> events = aggregator.collect(1000);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_NE(events[0].hint.find("请检查密钥"), std::string::npos);
    EXPECT_EQ(events[0].hint.find("abcdefghijklmnopqrstuvwxyz123456"), std::string::npos)
        << "建议文字同样要抹掉疑似密钥";
    EXPECT_EQ(events[0].windowSeconds, 300);
}


// 压制是档案的开关：默认不压，两类各报各的
TEST(HealthAggregatorTest, SuppressionIsOffUnlessTheProfileAsks)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 401, "invalid key");
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 503, "无法连接");
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);
    now = 1100;
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 503, "无法连接");
    const std::vector<HealthEvent> later = aggregator.collect(1100);
    ASSERT_EQ(later.size(), 1U);
    EXPECT_EQ(later[0].severity, HealthSeverity::Transient);
}

// 需要处理的那类恢复后，被压住的临时故障照常判定、照常报出
TEST(HealthAggregatorTest, TransientFiresAfterAttentionRecovers)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.suppressTransientWhileAttention = true;
    profile.recoveryQuietSeconds = 0;
    profile.minOutageToReportSeconds = 0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 401, "invalid key");
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);

    now = 1010;
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("m1"));
    const std::vector<HealthEvent> recovered = aggregator.collect(1010);
    ASSERT_TRUE(hasEvent(recovered, "m1", HealthEventKind::Recovery));

    now = 1020;
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 503, "无法连接");
    EXPECT_TRUE(aggregator.collect(1020).empty()); // 还没持续够
    now = 1090;
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 503, "无法连接");
    const std::vector<HealthEvent> transientAlerts = aggregator.collect(1090);
    ASSERT_EQ(transientAlerts.size(), 1U);
    EXPECT_EQ(transientAlerts[0].severity, HealthSeverity::Transient);
}

// 报警中的对象闲置到期：告诉收件人不再跟踪，并清掉（否则改了配置后它永远等不到恢复）
TEST(HealthAggregatorTest, AlertingSubjectIsRetiredAfterStayingIdle)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.staleSubjectSeconds = 3600;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "old-config", HealthSeverity::NeedsAttention, 3, 401, "invalid key");
    reportFailures(aggregator, "quiet", HealthSeverity::NeedsAttention, 1, 401, "invalid key");
    ASSERT_EQ(aggregator.collect(1000).size(), 1U); // 只有 old-config 报了警

    EXPECT_TRUE(aggregator.collect(1000 + 3599).empty()) << "还没闲置够";
    EXPECT_TRUE(aggregator.hasSubject("model", "quiet"));

    const std::vector<HealthEvent> retired = aggregator.collect(1000 + 3600);
    ASSERT_EQ(retired.size(), 1U) << "没报警的对象只静默清掉";
    EXPECT_EQ(retired[0].kind, HealthEventKind::Retired);
    EXPECT_EQ(retired[0].subject, "old-config");
    const std::string text = HealthAggregator::format(retired[0]);
    EXPECT_NE(text.find("不再跟踪"), std::string::npos) << text;
    EXPECT_NE(text.find("1 小时没有任何上报"), std::string::npos) << text;
    EXPECT_FALSE(aggregator.hasSubject("model", "old-config"));
    EXPECT_FALSE(aggregator.hasSubject("model", "quiet"));
}


// 闲置到期但这一轮能恢复（例如自检关着期间已经好了）：先报“已恢复”，不报“不再跟踪”；
// 恢复后的下一轮再静默清掉
TEST(HealthAggregatorTest, RecoverableSubjectRecoversInsteadOfBeingRetired)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.staleSubjectSeconds = 3600;
    profile.recoveryQuietSeconds = 0;
    profile.minOutageToReportSeconds = 0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 401, "invalid key");
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);
    now = 1010;
    for (int i = 0; i < 3; ++i)
        aggregator.report(okSignal("m1")); // 好了，但这期间没人 collect

    const std::vector<HealthEvent> later = aggregator.collect(1010 + 3600);
    ASSERT_EQ(later.size(), 1U);
    EXPECT_EQ(later[0].kind, HealthEventKind::Recovery);
    EXPECT_TRUE(aggregator.collect(1010 + 3601).empty()) << "恢复后再清掉时不发消息";
    EXPECT_FALSE(aggregator.hasSubject("model", "m1"));
}

// 被清掉的对象重新出现：从全新状态开始判定（阈值、冷却都重新算）
TEST(HealthAggregatorTest, RetiredSubjectStartsFreshWhenItReturns)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.staleSubjectSeconds = 3600;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 401, "invalid key");
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);
    const std::vector<HealthEvent> retired = aggregator.collect(1000 + 3600);
    ASSERT_EQ(retired.size(), 1U);
    ASSERT_EQ(retired[0].kind, HealthEventKind::Retired);

    now = 5000;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 2, 401, "invalid key");
    EXPECT_TRUE(aggregator.collect(5000).empty()) << "重新出现后要重新凑够阈值";
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 1, 401, "invalid key");
    const std::vector<HealthEvent> again = aggregator.collect(5000);
    ASSERT_EQ(again.size(), 1U) << "旧的冷却随对象一起清掉了，凑够阈值就报";
    EXPECT_EQ(again[0].kind, HealthEventKind::Alert);
}

namespace
{
void reportSuccesses(HealthAggregator &aggregator, const std::string &subject, int count)
{
    for (int i = 0; i < count; ++i)
        aggregator.report(okSignal(subject));
}
} // namespace

// 窗口的边界：正好满一个窗口的样本还算，多一秒就不算
TEST(HealthAggregatorTest, SampleExactlyOneWindowOldStillCounts)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 1);
    now = 1001;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 2);
    EXPECT_TRUE(aggregator.collect(1301).empty()) << "最早那次已经过期，只剩两次";

    HealthAggregator onEdge(registry, [&now] { return now; });
    now = 1000;
    reportFailures(onEdge, "m1", HealthSeverity::NeedsAttention, 3);
    const std::vector<HealthEvent> events = onEdge.collect(1300);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].windowFailures, 3);
}

// 两类各用各的窗口：样本队列按较长的那个保留，短的那类不把窗口外的算进来
TEST(HealthAggregatorTest, EachClassUsesItsOwnWindow)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.attentionWindowSeconds = 100;
    profile.transientWindowSeconds = 500;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3, 401, "权限被拒");
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8, 429, "限流");
    const std::vector<HealthEvent> events = aggregator.collect(1101);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].severity, HealthSeverity::Transient);
    EXPECT_EQ(events[0].windowSeconds, 500);
    EXPECT_EQ(events[0].firstFailureAt, 1000);
    EXPECT_EQ(events[0].collectedAt, 1101);

    // 反过来，长窗口是“需要处理”那一类
    HealthProfile other = makeProfile("other");
    other.attentionWindowSeconds = 500;
    other.transientWindowSeconds = 100;
    registry.registerProfile(other);
    for (int i = 0; i < 8; ++i)
    {
        HealthSignal attention = failedSignal("x", HealthSeverity::NeedsAttention, 401);
        HealthSignal transient = failedSignal("x", HealthSeverity::Transient, 429);
        attention.sourceId = transient.sourceId = "other";
        aggregator.report(attention);
        aggregator.report(transient);
    }
    const std::vector<HealthEvent> second = aggregator.collect(1101);
    ASSERT_EQ(second.size(), 1U);
    EXPECT_EQ(second[0].sourceId, "other");
    EXPECT_EQ(second[0].severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(second[0].windowSeconds, 500);
}

// 临时故障三个条件的边界：次数差一次、比例正好、持续时长差一秒
TEST(HealthAggregatorTest, TransientThresholdsAreInclusive)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile()); // 8 次、80%、持续 60 秒
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "seven", HealthSeverity::Transient, 7);
    reportFailures(aggregator, "eighty-percent", HealthSeverity::Transient, 8);
    reportSuccesses(aggregator, "eighty-percent", 2);

    EXPECT_TRUE(aggregator.collect(1059).empty());
    const std::vector<HealthEvent> events = aggregator.collect(1060);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].subject, "eighty-percent");
    EXPECT_EQ(events[0].windowAttempts, 10);
}

// 持续时长只约束临时故障。上报与 collect 各自取时间，collect 的时刻可能早一秒：
// “需要处理”照样立刻报
TEST(HealthAggregatorTest, AttentionFiresEvenWhenCollectClockLagsBehind)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.transientMinDurationSeconds = 0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8);
    const std::vector<HealthEvent> events = aggregator.collect(999);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].severity, HealthSeverity::NeedsAttention);
}

// 没有留下首次失败时刻时按“现在”算，不拿 -1 去做减法
TEST(HealthAggregatorTest, MissingFirstFailureFallsBackToNow)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.attentionMinFailures = 0; // 一次都没失败也报，才走得到这里
    profile.attentionMinRatio = 0.0;
    profile.transientMinFailures = 0;
    profile.transientMinRatio = 0.0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    aggregator.report(okSignal("m1"));
    const std::vector<HealthEvent> events = aggregator.collect(1100);
    ASSERT_EQ(events.size(), 1U) << "临时故障的持续时长从 0 起算，还不够";
    EXPECT_EQ(events[0].severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(events[0].firstFailureAt, 1100);
}

// 安静期与最短中断的边界：差一秒不恢复；中断正好够长就报出来
TEST(HealthAggregatorTest, RecoveryBoundariesAreInclusive)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile()); // 安静期 60，最短中断 60
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);
    now = 1010;
    reportSuccesses(aggregator, "m1", 3);
    EXPECT_TRUE(aggregator.collect(1059).empty());
    const std::vector<HealthEvent> events = aggregator.collect(1060);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].kind, HealthEventKind::Recovery);
    EXPECT_EQ(events[0].outageSeconds, 60);
}

TEST(HealthAggregatorTest, OutageOneSecondTooShortIsNotReported)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.recoveryQuietSeconds = 0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);
    now = 1010;
    reportSuccesses(aggregator, "m1", 3);
    EXPECT_TRUE(aggregator.collect(1059).empty());
    EXPECT_TRUE(aggregator.collect(1060).empty()) << "状态在 1059 已经清掉，不会再补报";
}

// 恢复事件交代的是报警那时的规模，不是现在窗口里的
TEST(HealthAggregatorTest, RecoveryCarriesTheAlertSnapshot)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.attentionWindowSeconds = 200;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    HealthSignal failed = failedSignal("m1", HealthSeverity::NeedsAttention, 401, "权限被拒");
    failed.hint = "请检查密钥";
    for (int i = 0; i < 3; ++i)
        aggregator.report(failed);
    reportSuccesses(aggregator, "m1", 1);
    ASSERT_EQ(aggregator.collect(1005).size(), 1U);

    now = 1100;
    reportSuccesses(aggregator, "m1", 3);
    const std::vector<HealthEvent> events = aggregator.collect(1100);
    ASSERT_EQ(events.size(), 1U);
    const HealthEvent &event = events[0];
    EXPECT_EQ(event.kind, HealthEventKind::Recovery);
    EXPECT_EQ(event.sourceId, "model");
    EXPECT_EQ(event.subject, "m1");
    EXPECT_EQ(event.displayName, "模型");
    EXPECT_EQ(event.severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(event.code, 401);
    EXPECT_EQ(event.detail, "权限被拒");
    EXPECT_EQ(event.hint, "请检查密钥");
    EXPECT_EQ(event.windowFailures, 3);
    EXPECT_EQ(event.windowAttempts, 4);
    EXPECT_EQ(event.windowSeconds, 200);
    EXPECT_EQ(event.firstFailureAt, 1000);
    EXPECT_EQ(event.collectedAt, 1100);
    EXPECT_EQ(event.outageSeconds, 100);
}

// 报警还挂着时又报一次：中断仍从第一次报警的起点算，快照换成最近一次的，
// 恢复所需的连续成功从最近一次报警之后重新数
TEST(HealthAggregatorTest, RepeatedAlertKeepsTheIncidentStart)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.alertCooldownSeconds = 100;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);

    // 隔了不止一个窗口又坏：首次失败换成新的，但报警一直没恢复过
    now = 1400;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 5);
    reportSuccesses(aggregator, "m1", 3);
    const std::vector<HealthEvent> repeated = aggregator.collect(1400);
    ASSERT_EQ(repeated.size(), 1U);
    EXPECT_EQ(repeated[0].kind, HealthEventKind::Alert);
    EXPECT_EQ(repeated[0].firstFailureAt, 1400);

    now = 1500;
    reportSuccesses(aggregator, "m1", 2);
    EXPECT_TRUE(aggregator.collect(1500).empty()) << "报警之前的 3 次成功不算";
    reportSuccesses(aggregator, "m1", 1);
    const std::vector<HealthEvent> recovered = aggregator.collect(1500);
    ASSERT_EQ(recovered.size(), 1U);
    EXPECT_EQ(recovered[0].kind, HealthEventKind::Recovery);
    EXPECT_EQ(recovered[0].outageSeconds, 500);
    EXPECT_EQ(recovered[0].windowFailures, 5);
    EXPECT_EQ(recovered[0].windowAttempts, 8);
    EXPECT_EQ(recovered[0].firstFailureAt, 1400);
}

// 恢复只丢这一类的失败样本：成功样本留着，仍算进之后的分母
TEST(HealthAggregatorTest, RecoveryKeepsSuccessSamples)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.alertCooldownSeconds = 10;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);
    now = 1100;
    reportSuccesses(aggregator, "m1", 3);
    ASSERT_EQ(aggregator.collect(1100).size(), 1U);

    now = 1110;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    const std::vector<HealthEvent> again = aggregator.collect(1110);
    ASSERT_EQ(again.size(), 1U);
    EXPECT_EQ(again[0].windowFailures, 3);
    EXPECT_EQ(again[0].windowAttempts, 6);
}

// 同一轮里两类都够条件：先“需要处理”再“临时故障”；对象按名字排
TEST(HealthAggregatorTest, EventsComeInSubjectThenSeverityOrder)
{
    HealthProfileRegistry registry;
    registry.registerProfile(makeProfile());
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    for (const char *subject : {"b", "a"})
    {
        reportFailures(aggregator, subject, HealthSeverity::Transient, 8);
        reportFailures(aggregator, subject, HealthSeverity::NeedsAttention, 3);
    }
    const std::vector<HealthEvent> events = aggregator.collect(1100);
    ASSERT_EQ(events.size(), 4U);
    EXPECT_EQ(events[0].subject, "a");
    EXPECT_EQ(events[0].severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(events[1].subject, "a");
    EXPECT_EQ(events[1].severity, HealthSeverity::Transient);
    EXPECT_EQ(events[2].subject, "b");
    EXPECT_EQ(events[3].subject, "b");
}

// 压制临时故障：同一轮刚报出的“需要处理”就算挂着；它一恢复，同一轮就能报临时故障
TEST(HealthAggregatorTest, SuppressionFollowsAttentionWithinTheSameRound)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.suppressTransientWhileAttention = true;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    reportFailures(aggregator, "m1", HealthSeverity::Transient, 20);
    const std::vector<HealthEvent> first = aggregator.collect(1100);
    ASSERT_EQ(first.size(), 1U);
    EXPECT_EQ(first[0].severity, HealthSeverity::NeedsAttention);

    now = 1200;
    reportSuccesses(aggregator, "m1", 3);
    const std::vector<HealthEvent> second = aggregator.collect(1200);
    ASSERT_EQ(second.size(), 2U);
    EXPECT_EQ(second[0].kind, HealthEventKind::Recovery);
    EXPECT_EQ(second[0].severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(second[1].kind, HealthEventKind::Alert);
    EXPECT_EQ(second[1].severity, HealthSeverity::Transient);
}

// 压制只拦新的临时报警：已经挂着的照常恢复，哪怕“需要处理”还没好
TEST(HealthAggregatorTest, SuppressionDoesNotBlockTransientRecovery)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.suppressTransientWhileAttention = true;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::Transient, 8);
    ASSERT_EQ(aggregator.collect(1060).size(), 1U);
    now = 1070;
    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1070).size(), 1U);

    now = 1100;
    reportSuccesses(aggregator, "m1", 3);
    aggregator.report(failedSignal("m1", HealthSeverity::NeedsAttention));
    const std::vector<HealthEvent> events = aggregator.collect(1100);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].kind, HealthEventKind::Recovery);
    EXPECT_EQ(events[0].severity, HealthSeverity::Transient);
}

// 闲置上限为 0 的来源永远跟踪下去
TEST(HealthAggregatorTest, ZeroStaleLimitKeepsSubjectsForever)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.staleSubjectSeconds = 0;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    aggregator.report(okSignal("m1"));
    EXPECT_TRUE(aggregator.collect(1000 + 365 * 86400).empty());
    EXPECT_TRUE(aggregator.hasSubject("model", "m1"));
}

// “不再跟踪”的事件：只有临时故障挂着时写临时故障，两类都挂着时写需要处理，只出一条
TEST(HealthAggregatorTest, RetiredEventDescribesWhatWasAlerting)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.staleSubjectSeconds = 3600;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "both", HealthSeverity::Transient, 8);
    reportFailures(aggregator, "both", HealthSeverity::NeedsAttention, 3);
    reportFailures(aggregator, "transient", HealthSeverity::Transient, 8);
    ASSERT_EQ(aggregator.collect(1100).size(), 3U);

    const std::vector<HealthEvent> events = aggregator.collect(4700);
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].kind, HealthEventKind::Retired);
    EXPECT_EQ(events[0].sourceId, "model");
    EXPECT_EQ(events[0].subject, "both");
    EXPECT_EQ(events[0].displayName, "模型");
    EXPECT_EQ(events[0].severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(events[0].collectedAt, 4700);
    EXPECT_EQ(events[0].outageSeconds, 3700);
    EXPECT_EQ(events[1].kind, HealthEventKind::Retired);
    EXPECT_EQ(events[1].subject, "transient");
    EXPECT_EQ(events[1].severity, HealthSeverity::Transient);
    EXPECT_EQ(aggregator.trackedSubjectCount(), 0U);
}

// 闲置到期时只要有一类能恢复，就先报那一类的恢复；另一类留到下一轮再说“不再跟踪”
TEST(HealthAggregatorTest, StaleSubjectRecoversOneClassBeforeRetiringTheOther)
{
    for (const HealthSeverity recovering : {HealthSeverity::NeedsAttention, HealthSeverity::Transient})
    {
        const HealthSeverity stillBroken = recovering == HealthSeverity::NeedsAttention
                                               ? HealthSeverity::Transient
                                               : HealthSeverity::NeedsAttention;
        HealthProfileRegistry registry;
        HealthProfile profile = makeProfile();
        profile.staleSubjectSeconds = 3600;
        registry.registerProfile(profile);
        std::int64_t now = 1000;
        HealthAggregator aggregator(registry, [&now] { return now; });

        reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 8);
        reportFailures(aggregator, "m1", HealthSeverity::Transient, 8);
        ASSERT_EQ(aggregator.collect(1060).size(), 2U);
        now = 1100;
        reportSuccesses(aggregator, "m1", 3);
        aggregator.report(failedSignal("m1", stillBroken));

        const std::vector<HealthEvent> recovered = aggregator.collect(4700);
        ASSERT_EQ(recovered.size(), 1U);
        EXPECT_EQ(recovered[0].kind, HealthEventKind::Recovery);
        EXPECT_EQ(recovered[0].severity, recovering);

        const std::vector<HealthEvent> retired = aggregator.collect(4701);
        ASSERT_EQ(retired.size(), 1U);
        EXPECT_EQ(retired[0].kind, HealthEventKind::Retired);
        EXPECT_EQ(retired[0].severity, stillBroken);
    }
}

// 连续成功够数但安静期还没到，不算“能恢复”：闲置到期照样不再跟踪
TEST(HealthAggregatorTest, StaleSubjectInsideQuietPeriodIsRetired)
{
    HealthProfileRegistry registry;
    HealthProfile profile = makeProfile();
    profile.staleSubjectSeconds = 100;
    profile.recoveryQuietSeconds = 1000;
    registry.registerProfile(profile);
    std::int64_t now = 1000;
    HealthAggregator aggregator(registry, [&now] { return now; });

    reportFailures(aggregator, "m1", HealthSeverity::NeedsAttention, 3);
    ASSERT_EQ(aggregator.collect(1000).size(), 1U);
    reportSuccesses(aggregator, "m1", 3);
    const std::vector<HealthEvent> events = aggregator.collect(1100);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].kind, HealthEventKind::Retired);
}
