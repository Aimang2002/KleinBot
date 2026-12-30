#include <gtest/gtest.h>

#include "Library/nlohmann/json.hpp"
#include "utils/StepGuard.h"

#include <chrono>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

// 受保护地跑一步（utils/StepGuard）：异常不穿出去、按步骤限频记日志、恢复时交代结尾。
// 时钟与记日志都换成假的，不等真实时间、不写日志文件

namespace
{
using namespace std::chrono_literals;

struct Harness
{
    struct Line
    {
        StepGuard::Severity severity;
        std::string text;
    };
    StepGuard::TimePoint now{};
    std::vector<Line> lines;
    StepGuard guard{"测试线程", [this] { return now; },
                    [this](StepGuard::Severity severity, const std::string &text) {
                        lines.push_back({severity, text});
                    }};

    bool fail(const std::string &name, const std::string &reason = "坏了")
    {
        return guard.run(name, [&] { throw std::runtime_error(reason); });
    }
    bool succeed(const std::string &name)
    {
        return guard.run(name, [] {});
    }
};
} // namespace

static_assert(!std::is_copy_constructible_v<StepGuard>, "每条线程一份，不拷贝");

TEST(StepGuardTest, NormalStepRunsOnceReturnsTrueAndLogsNothing)
{
    Harness harness;
    int runs = 0;
    EXPECT_TRUE(harness.guard.run("一步", [&] { ++runs; }));
    EXPECT_EQ(runs, 1);
    EXPECT_TRUE(harness.lines.empty());
}

TEST(StepGuardTest, StandardExceptionIsReportedWithOwnerStepAndReason)
{
    Harness harness;
    EXPECT_FALSE(harness.fail("群列表刷新", "群名是空值"));
    ASSERT_EQ(harness.lines.size(), 1U);
    EXPECT_EQ(harness.lines[0].severity, StepGuard::Severity::Error);
    EXPECT_EQ(harness.lines[0].text, "测试线程：群列表刷新 出异常，这一步跳过：群名是空值");
}

// 传输线程的步骤会解析收到的消息：JSON 异常自带一段输入，不能跟着进日志（#46）
TEST(StepGuardTest, JsonExceptionIsReportedWithoutTheInput)
{
    Harness harness;
    EXPECT_FALSE(harness.guard.run("一步", [] { const nlohmann::json document = nlohmann::json::parse("[\"薄荷\" 茉莉]"); }));
    ASSERT_EQ(harness.lines.size(), 1U);
    EXPECT_NE(harness.lines[0].text.find("parse_error"), std::string::npos) << harness.lines[0].text;
    EXPECT_EQ(harness.lines[0].text.find("薄荷"), std::string::npos) << harness.lines[0].text;
    EXPECT_EQ(harness.lines[0].text.find("茉"), std::string::npos) << harness.lines[0].text;
}

TEST(StepGuardTest, AnyOtherExceptionTypeIsCaughtToo)
{
    Harness harness;
    EXPECT_FALSE(harness.guard.run("一步", [] { throw 42; }));
    ASSERT_EQ(harness.lines.size(), 1U);
    EXPECT_EQ(harness.lines[0].severity, StepGuard::Severity::Error);
    EXPECT_NE(harness.lines[0].text.find("未知类型的异常"), std::string::npos);
}

TEST(StepGuardTest, LaterStepsStillRunAfterAFailedOne)
{
    Harness harness;
    std::vector<std::string> ran;
    harness.guard.run("一", [&] { ran.push_back("一"); });
    harness.guard.run("二", [&] {
        ran.push_back("二");
        throw std::runtime_error("坏了");
    });
    harness.guard.run("三", [&] { ran.push_back("三"); });
    EXPECT_EQ(ran, (std::vector<std::string>{"一", "二", "三"}));
}

// 每 3 秒失败一次：首次记，5 分钟之内只计数，满 5 分钟再记一条并带上期间的次数
TEST(StepGuardTest, RepeatedFailuresAreCountedAndReportedOncePerPeriod)
{
    Harness harness;
    for (int round = 0; round < 100; ++round, harness.now += 3s)
        harness.fail("一步");
    ASSERT_EQ(harness.lines.size(), 1U) << "0 到 297 秒只有第一条";

    harness.fail("一步"); // 第 300 秒
    ASSERT_EQ(harness.lines.size(), 2U);
    EXPECT_EQ(harness.lines[1].severity, StepGuard::Severity::Error);
    EXPECT_NE(harness.lines[1].text.find("（期间另有 99 次）"), std::string::npos) << harness.lines[1].text;

    // 新的一段重新计数
    harness.now += 3s;
    harness.fail("一步");
    EXPECT_EQ(harness.lines.size(), 2U);
    harness.now += StepGuard::kQuietPeriod;
    harness.fail("一步");
    ASSERT_EQ(harness.lines.size(), 3U);
    EXPECT_NE(harness.lines[2].text.find("（期间另有 1 次）"), std::string::npos) << harness.lines[2].text;
}

TEST(StepGuardTest, StepsAreLimitedIndependently)
{
    Harness harness;
    harness.fail("一");
    harness.fail("二");
    harness.fail("一");
    ASSERT_EQ(harness.lines.size(), 2U);
    EXPECT_NE(harness.lines[0].text.find("一 出异常"), std::string::npos);
    EXPECT_NE(harness.lines[1].text.find("二 出异常"), std::string::npos);
}

TEST(StepGuardTest, RecoveryIsReportedOnceWithTheTotalAndClearsTheCount)
{
    Harness harness;
    for (int round = 0; round < 3; ++round)
        harness.fail("一步");
    harness.now += StepGuard::kQuietPeriod;
    EXPECT_TRUE(harness.succeed("别的步骤"));
    ASSERT_EQ(harness.lines.size(), 1U) << "别的步骤成功不算它恢复";

    EXPECT_TRUE(harness.succeed("一步"));
    ASSERT_EQ(harness.lines.size(), 2U);
    EXPECT_EQ(harness.lines[1].severity, StepGuard::Severity::Warning);
    EXPECT_EQ(harness.lines[1].text, "测试线程：一步 已恢复，期间失败 3 次");
    harness.succeed("一步");
    EXPECT_EQ(harness.lines.size(), 2U) << "恢复只说一次";

    // 计数清掉了：再失败又是第一次
    harness.fail("一步");
    ASSERT_EQ(harness.lines.size(), 3U);
    EXPECT_EQ(harness.lines[2].severity, StepGuard::Severity::Error);
    EXPECT_EQ(harness.lines[2].text.find("期间另有"), std::string::npos);
}

// 步骤内部有失败冷却（群列表 60 秒）：失败之后的十几轮什么都没做就正常返回。
// 那不是恢复，也不能让下一次失败又算第一次
TEST(StepGuardTest, IdleRoundsBetweenFailuresAreNotARecovery)
{
    Harness harness;
    for (int second = 0; second < 300; second += 3, harness.now += 3s)
    {
        if (second % 60 == 0)
            harness.fail("群列表刷新");
        else
            harness.succeed("群列表刷新");
    }
    EXPECT_EQ(harness.lines.size(), 1U) << "没有误报恢复，也没有逐次记";
    harness.fail("群列表刷新");
    ASSERT_EQ(harness.lines.size(), 2U);
    EXPECT_NE(harness.lines[1].text.find("（期间另有 4 次）"), std::string::npos) << harness.lines[1].text;
}

// 步骤名带编号时种类没有上限：记着的失败步骤满了丢掉最久没再失败的，其余的限频不受影响
TEST(StepGuardTest, TrackedStepsAreBounded)
{
    Harness harness;
    for (std::size_t index = 0; index <= StepGuard::kMaxTrackedSteps; ++index, harness.now += 1ms)
        harness.fail("提醒 " + std::to_string(index));
    const std::size_t reported = harness.lines.size();
    EXPECT_EQ(reported, StepGuard::kMaxTrackedSteps + 1);
    harness.fail("提醒 1");
    EXPECT_EQ(harness.lines.size(), reported) << "还记着，限频照旧";
    harness.fail("提醒 0");
    EXPECT_EQ(harness.lines.size(), reported + 1) << "最早的那个被挤掉了，重新算第一次";
}

// 记日志自己抛异常也不能穿出去
TEST(StepGuardTest, FailingReporterDoesNotEscape)
{
    StepGuard guard("测试线程", {}, [](StepGuard::Severity, const std::string &) {
        throw std::runtime_error("日志写不了");
    });
    EXPECT_FALSE(guard.run("一步", [] { throw std::runtime_error("坏了"); }));
    EXPECT_TRUE(guard.run("另一步", [] {}));
}
