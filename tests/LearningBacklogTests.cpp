#include <gtest/gtest.h>

#include "Persistence/LearningBacklog.h"
#include "TestTempPath.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// 学习积压（ADR-037）：换过的模型都没成的请求原样存一份；10 分钟重试一次、至多 3 次；用完等模型恢复（任何
// 一次学习调用成功）后全部马上补；存满 7 天丢弃；#重置上下文 只删那个人的；重启不丢

namespace
{
constexpr std::int64_t kRetry = LearningBacklogRules::kRetryIntervalSeconds;
constexpr std::int64_t kStart = 1'800'000'000;

class TempDatabase
{
public:
    TempDatabase()
        : dir(testTempPath("learning-backlog-" + std::to_string(reinterpret_cast<std::uintptr_t>(this))))
    {
        std::filesystem::create_directories(dir);
    }
    ~TempDatabase()
    {
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
    std::string path() const { return (dir / "conversation.db").string(); }

private:
    std::filesystem::path dir;
};
} // namespace

TEST(LearningBacklogTest, StoresTheRequestVerbatimRetriesThreeTimesThenWaitsForRecovery)
{
    TempDatabase database;
    std::int64_t now = kStart;
    LearningBacklog backlog(database.path(), [&now] { return now; });
    ASSERT_TRUE(backlog.open());

    const std::string system = "你是长期记忆提取器。";
    const std::string user = "用户ID仅用于隔离，不要写入记忆：10\n待分析对话：[{\"user\":\"我在学吉他\"}]";
    const std::int64_t id = backlog.store("memory", 10, system, user, R"({"source_start_id":1,"source_end_id":2})");
    ASSERT_NE(id, 0);
    const std::vector<LearningBacklogEntry> stored = backlog.list("memory").value();
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_EQ(stored.front().systemPrompt, system);
    EXPECT_EQ(stored.front().userPrompt, user) << "原样存，不改一个字";
    EXPECT_EQ(stored.front().contextJson, R"({"source_start_id":1,"source_end_id":2})");
    EXPECT_EQ(stored.front().owner, 10u);
    EXPECT_EQ(stored.front().failures, 1);
    EXPECT_EQ(stored.front().retryAfter, now + kRetry);

    for (int retry = 1; retry <= LearningBacklogRules::kMaxRetries; ++retry)
    {
        now += kRetry - 1;
        EXPECT_FALSE(backlog.hasDue("memory")) << "第 " << retry << " 次重试还没到点";
        now += 1;
        const std::optional<LearningBacklogEntry> due = backlog.due("memory");
        ASSERT_TRUE(due.has_value()) << "第 " << retry << " 次重试到点";
        EXPECT_EQ(due->userPrompt, user);
        const LearningBacklogEntry after = backlog.failedAgain(due->id);
        EXPECT_EQ(after.failures, retry + 1);
        EXPECT_EQ(after.retryAfter, retry < LearningBacklogRules::kMaxRetries ? now + kRetry : 0);
    }
    // 3 次重试用完：不再自己试，数据还在
    now += 6 * 3600;
    EXPECT_FALSE(backlog.hasDue("memory"));
    ASSERT_EQ(backlog.list("memory").value().size(), 1u);

    // 模型恢复了：马上到点，次数从头算；补上就删
    EXPECT_EQ(backlog.recovered(), 1u);
    const std::optional<LearningBacklogEntry> due = backlog.due("memory");
    ASSERT_TRUE(due.has_value());
    EXPECT_EQ(due->failures, 0);
    backlog.done(due->id);
    EXPECT_TRUE(backlog.list("memory").value().empty());
    EXPECT_EQ(backlog.failedAgain(due->id).id, 0) << "已不在";
}

TEST(LearningBacklogTest, RecoveryBringsBackEverythingOfEveryKind)
{
    TempDatabase database;
    std::int64_t now = kStart;
    LearningBacklog backlog(database.path(), [&now] { return now; });

    const std::int64_t waiting = backlog.store("memory", 10, "s", "等第 1 次重试的", "{}");
    const std::int64_t exhausted = backlog.store("reflection", 100000001, "s", "重试用完的", "{}");
    for (int round = 0; round < LearningBacklogRules::kMaxRetries; ++round)
    {
        now += kRetry;
        backlog.failedAgain(exhausted);
    }
    now += kRetry;
    backlog.failedAgain(waiting); // 第 1 次重试也没成，排在 10 分钟后
    EXPECT_FALSE(backlog.hasDue("memory"));
    EXPECT_FALSE(backlog.hasDue("reflection"));

    // 任何一次学习调用成功：两种积压都马上补
    EXPECT_EQ(backlog.recovered(), 2u);
    EXPECT_TRUE(backlog.hasDue("memory"));
    ASSERT_TRUE(backlog.due("reflection").has_value());
    EXPECT_EQ(backlog.due("reflection")->owner, 100000001u);
    EXPECT_EQ(backlog.due("reflection")->userPrompt, "重试用完的");
    EXPECT_EQ(backlog.recovered(), 0u) << "已经到点的不重复计";
}

TEST(LearningBacklogTest, KeepsSevenDaysAndResetClearsOnlyThatPerson)
{
    TempDatabase database;
    std::int64_t now = kStart;
    LearningBacklog backlog(database.path(), [&now] { return now; });

    backlog.store("memory", 10, "s", "第一天", "{}");
    now += 3 * 24 * 3600;
    backlog.store("memory", 10, "s", "第四天", "{}");
    backlog.store("memory", 11, "s", "别人的", "{}");
    backlog.store("reflection", 10, "s", "号码相同的群", "{}");
    now = kStart + LearningBacklogRules::kMaxKeepSeconds;
    EXPECT_EQ(backlog.expire(), 0u) << "正好 7 天，还不丢";
    now += 1;
    EXPECT_EQ(backlog.expire(), 1u);
    ASSERT_EQ(backlog.list("memory").value().size(), 2u);
    EXPECT_EQ(backlog.list("memory").value().front().userPrompt, "第四天");

    // #重置上下文：只删这个人的私聊积压
    EXPECT_EQ(backlog.clearOwner("memory", 10), 1u);
    EXPECT_EQ(backlog.clearOwner("memory", 10), 0u) << "本来就没有";
    ASSERT_EQ(backlog.list("memory").value().size(), 1u);
    EXPECT_EQ(backlog.list("memory").value().front().owner, 11u);
    EXPECT_EQ(backlog.list("reflection").value().size(), 1u);
}

TEST(LearningBacklogTest, FailedDeletesSaySoAndTheContextCanBeReplaced)
{
    TempDatabase database;
    std::int64_t now = kStart;
    LearningBacklog backlog(database.path(), [&now] { return now; });
    const std::int64_t id = backlog.store("reflection", 7, "s", "u", "{}");
    EXPECT_TRUE(backlog.updateContext(id, R"({"answer":"a"})"));
    EXPECT_EQ(backlog.list("reflection").value().front().contextJson, R"({"answer":"a"})");

    sqlite3 *other = nullptr;
    ASSERT_EQ(sqlite3_open(database.path().c_str(), &other), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(other,
                           "CREATE TRIGGER no_delete BEFORE DELETE ON learning_backlog"
                           " BEGIN SELECT RAISE(ABORT, 'blocked'); END;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    EXPECT_FALSE(backlog.clearOwner("reflection", 7).has_value());
    EXPECT_FALSE(backlog.done(id));
    EXPECT_EQ(backlog.list("reflection").value().size(), 1u);
    sqlite3_close(other);
}

TEST(LearningBacklogTest, SurvivesARestart)
{
    TempDatabase database;
    std::int64_t now = kStart;
    {
        LearningBacklog backlog(database.path(), [&now] { return now; });
        backlog.store("reflection", 100000001, "系统", "重启前存的", R"({"experiences":2})");
    }
    LearningBacklog reopened(database.path(), [&now] { return now; });
    now += kRetry;
    const std::optional<LearningBacklogEntry> due = reopened.due("reflection");
    ASSERT_TRUE(due.has_value());
    EXPECT_EQ(due->userPrompt, "重启前存的");
    EXPECT_EQ(due->contextJson, R"({"experiences":2})");
}
