// 学习页的统计（Affect/LearningReport）：每条口径一个测试。账本与执行记录都经真正的写入口写，
// 只有早期留下的、现在写不出来的行直接种进表里
#include <gtest/gtest.h>

#include "Affect/DecisionStore.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/LearningReport.h"
#include "Persistence/SchemaUpgrade.h"
#include "Persistence/SqliteConnection.h"
#include "Persistence/SqliteStatement.h"
#include "Port/RecallTrace.h"
#include "utils/LocalDate.h"

#include "LegacyKnowledgeSeed.h"
#include "TestTempPath.h"

#include <filesystem>
#include <string>
#include <vector>

namespace
{
constexpr std::int64_t kDay = 24 * 3600;

class LearningReportTest : public ::testing::Test
{
protected:
    LearningReportTest()
    {
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
    }
    ~LearningReportTest() override { std::filesystem::remove_all(directory); }

    void openStores()
    {
        ASSERT_TRUE(ledger.open());
        ASSERT_TRUE(decisions.open());
    }

    std::int64_t write(const affect::KnowledgeChange &change, const std::string &origin)
    {
        affect::KnowledgeRunContext context;
        context.origin = origin;
        context.evidenceExists = [](const std::string &) { return true; };
        const affect::KnowledgeRunResult result = ledger.apply({change}, context);
        EXPECT_EQ(result.written.size(), 1u) << (result.rejected.empty() ? result.error : result.rejected[0].reason);
        lastRun = result.runId;
        return result.written.empty() ? 0 : result.written[0];
    }
    std::int64_t learn(const std::string &scene, const std::string &origin = "reflection")
    {
        affect::KnowledgeChange change;
        change.op = "add";
        change.kind = "habit";
        change.key = scene;
        change.text = "当" + scene + "时，我先听完。";
        change.searchText = scene;
        change.evidence = {"decision:d1"};
        return write(change, origin);
    }
    void change(std::int64_t id, const std::string &op, const std::string &origin = "reflection",
                const std::string &text = "")
    {
        affect::KnowledgeChange change;
        change.op = op;
        change.targetId = id;
        change.text = text;
        change.evidence = {"decision:d1"};
        write(change, origin);
    }
    void respond(const std::vector<std::int64_t> &given, const std::string &status,
                 const std::vector<std::int64_t> &lookedUp = {})
    {
        RecallTrace before;
        before.knowledge = given;
        RecallTrace tools;
        tools.knowledge = lookedUp;
        affect::ExecutionRecord record;
        record.executionId = "exe" + std::to_string(++responses);
        record.decisionId = "dec1";
        record.createdAt = now;
        record.status = status;
        record.recallJson = recallJson(before, tools);
        ASSERT_TRUE(decisions.appendExecution(record));
    }
    void sql(const std::string &statement)
    {
        executeSql(SqliteConnection::openExisting(path), statement);
    }

    affect::LearningSummary summary(int days = 7)
    {
        const auto result = report.summary(static_cast<std::time_t>(today), days);
        EXPECT_TRUE(result.has_value());
        return result.value_or(affect::LearningSummary{});
    }
    affect::LearnedPractice practice(std::int64_t id)
    {
        for (const affect::LearnedPractice &each : summary().practices)
            if (each.id == id)
                return each;
        ADD_FAILURE() << "没有列出 #" << id;
        return {};
    }
    // 有变化的那几天，写成“几天前:新增/改写/放下”
    std::string changedDays(int days)
    {
        std::string text;
        const affect::LearningSummary result = summary(days);
        EXPECT_EQ(result.days.size(), static_cast<std::size_t>(days));
        for (std::size_t index = 0; index < result.days.size(); ++index)
        {
            const affect::LearningDay &day = result.days[index];
            const int daysAgo = days - 1 - static_cast<int>(index);
            EXPECT_EQ(day.date, localDateBefore(static_cast<std::time_t>(today), daysAgo));
            if (day.added + day.rewritten + day.dropped > 0)
                text += std::to_string(daysAgo) + ":" + std::to_string(day.added) + "/" +
                        std::to_string(day.rewritten) + "/" + std::to_string(day.dropped) + " ";
        }
        return text;
    }

    // 某一天的正午，离零点远，日期不会数错
    const std::int64_t today = static_cast<std::int64_t>(localDayStart(1763600000)) + kDay / 2;
    std::int64_t now = today;
    const std::filesystem::path directory = testTempPath("learning-report");
    const std::string path = (directory / "affect.db").string();
    affect::KnowledgeLedger ledger{path, [this] { return now; }};
    affect::DecisionStore decisions{path};
    affect::LearningReport report{path};
    std::string lastRun;
    int responses = 0;
};
} // namespace

TEST_F(LearningReportTest, NothingIsRecordedBeforeTheLedgerExists)
{
    SqliteConnection::openOrCreate(path); // 别的模块建的库，里面没有学习的表
    EXPECT_FALSE(summary().recorded);
    EXPECT_TRUE(report.changesOf(1).value().empty());

    openStores();
    EXPECT_FALSE(summary().recorded) << "表在，一条做法都没有";
    learn("有人分享好消息");
    EXPECT_TRUE(summary().recorded);
}

TEST_F(LearningReportTest, ReadingNeitherCreatesTablesNorWrites)
{
    SqliteConnection db = SqliteConnection::openOrCreate(path);
    const auto dataVersion = [&db]
    {
        SqliteStatement statement(db, "PRAGMA data_version;");
        return statement.next() ? statement.integer(0) : -1;
    };
    const std::int64_t before = dataVersion();
    summary();
    report.changesOf(1);
    EXPECT_EQ(dataVersion(), before);
    EXPECT_FALSE(hasColumn(db, "affect_knowledge", "id"));
}

TEST_F(LearningReportTest, UnreadableRecordsAreNotReportedAsZero)
{
    EXPECT_FALSE(report.summary(static_cast<std::time_t>(today), 7)) << "库文件不在";
    EXPECT_FALSE(report.changesOf(1));
    EXPECT_FALSE(std::filesystem::exists(path)) << "查一下不该把库建出来";

    openStores();
    const std::int64_t id = learn("有人分享好消息");
    sql("DROP TABLE affect_knowledge_history;");
    EXPECT_FALSE(report.summary(static_cast<std::time_t>(today), 7));
    EXPECT_FALSE(report.changesOf(id));
}

TEST_F(LearningReportTest, OnlyGlobalPracticesAreListedAndCounted)
{
    openStores();
    const std::int64_t habit = learn("有人分享好消息");
    const std::int64_t style = seedLegacyKnowledge(path, "style", 0, 0, "s", "当起哄时，我说“好耶”。", now);
    std::vector<std::int64_t> facts;
    facts.push_back(seedLegacyKnowledge(path, "group", 800000002, 0, "g", "这个群常玩桌游", now));
    facts.push_back(seedLegacyKnowledge(path, "person", 0, 20002, "p", "他喜欢猫", now));
    facts.push_back(seedLegacyKnowledge(path, "habit", 800000002, 0, "h", "在这里少说话", now));
    facts.push_back(seedLegacyKnowledge(path, "habit", 0, 20002, "u", "和他说话短一点", now));
    facts.push_back(seedLegacyKnowledge(path, "episode", 0, 0, "e", "那天大家一起看了流星", now));
    respond({habit, facts[0], facts[1], facts[2], facts[3], facts[4]}, "sent");

    const affect::LearningSummary result = summary();
    ASSERT_EQ(result.practices.size(), 2u);
    EXPECT_EQ(result.practices[0].id, habit);
    EXPECT_EQ(result.practices[1].id, style);
    EXPECT_EQ(result.learnedLately, 2);
    EXPECT_EQ(result.usedLately(), 1u);
    EXPECT_EQ(changedDays(7), "0:2/0/0 ");
    for (const std::int64_t id : facts)
        EXPECT_TRUE(report.changesOf(id).value().empty());
}

TEST_F(LearningReportTest, DailyChangesAreOnlyTheOnesSheReflectedOn)
{
    openStores();
    now = today - 3 * kDay;
    const std::int64_t first = learn("有人分享好消息");
    const std::int64_t second = learn("话题冷下来");
    const std::int64_t third = learn("有人抱怨");
    EXPECT_EQ(changedDays(7), "3:3/0/0 ");

    now = today - 2 * kDay;
    change(first, "modify", "reflection", "当有人分享好消息时，我先接一句。");
    change(third, "retire");
    EXPECT_EQ(changedDays(7), "3:3/0/0 2:0/1/1 ");

    // 教导：新教一条、改写一条、撤回一条
    now = today - kDay;
    const std::int64_t taught = learn("深夜有人说话", "teaching");
    change(taught, "modify", "teaching", "当深夜有人说话时，我说短一点。");
    change(taught, "withdraw", "teaching");
    // 整理：两条并成一条，再把这次整理撤回
    affect::KnowledgeChange merge;
    merge.op = "merge";
    merge.kind = "habit";
    merge.key = "merged";
    merge.text = "当有人开口时，我先听完再接。";
    merge.searchText = "开口";
    merge.mergeFrom = {first, second};
    write(merge, "consolidation");
    ASSERT_TRUE(ledger.undoRun(lastRun).ok);
    // 检验也不是新增、改写或放下
    change(first, "confirm");
    EXPECT_EQ(changedDays(7), "3:3/0/0 2:0/1/1 ");
    EXPECT_EQ(summary().learnedLately, 3);
}

// ADR-040 之前没有 retire，她放下一条记的是 withdraw；减弱到头的 weaken 与淡掉的 fade 不是她放下的
TEST_F(LearningReportTest, EarlyWithdrawalsOfHerOwnCountAsDropped)
{
    openStores();
    const std::int64_t id = learn("有人分享好消息");
    const std::string row = "INSERT INTO affect_knowledge_history (knowledge_id, version, text, strength, status, change,"
                            " origin, created_at) VALUES (" + std::to_string(id) + ", 2, '旧', 0.1, ";
    sql(row + "'faded', 'weaken', 'reflection', " + std::to_string(now) + ");" +
        row + "'faded', 'fade', 'decay', " + std::to_string(now) + ");");
    EXPECT_EQ(changedDays(7), "0:1/0/0 ");
    sql(row + "'withdrawn', 'withdraw', 'reflection', " + std::to_string(now) + ");");
    EXPECT_EQ(changedDays(7), "0:1/0/1 ");
}

TEST_F(LearningReportTest, ADayEndsAtLocalMidnight)
{
    openStores();
    const std::int64_t midnight = static_cast<std::int64_t>(localDayStart(static_cast<std::time_t>(today)));
    now = midnight - 1;
    learn("有人分享好消息");
    now = midnight;
    learn("话题冷下来");
    EXPECT_EQ(changedDays(7), "1:1/0/0 0:1/0/0 ");
    EXPECT_EQ(changedDays(1), "0:1/0/0 ");
}

TEST_F(LearningReportTest, LearnedLatelyCoversSevenDaysWhateverTheChartShows)
{
    openStores();
    const std::int64_t firstDay = static_cast<std::int64_t>(localDayStart(static_cast<std::time_t>(today - 6 * kDay)));
    now = firstDay - 1;
    learn("有人分享好消息");
    now = firstDay;
    learn("话题冷下来");
    EXPECT_EQ(summary(1).learnedLately, 1);
    EXPECT_EQ(summary(90).learnedLately, 1);
    EXPECT_EQ(changedDays(90), "7:1/0/0 6:1/0/0 ");
}

TEST_F(LearningReportTest, ChecksOfTheLastThirtyDaysIncludeDroppedPractices)
{
    openStores();
    now = today - 60 * kDay;
    const std::int64_t kept = learn("有人分享好消息");
    const std::int64_t dropped = learn("话题冷下来");
    EXPECT_EQ(summary().heldLately + summary().failedLately, 0) << "还没有检验";

    now = static_cast<std::int64_t>(localDayStart(static_cast<std::time_t>(today - 29 * kDay))) - 1;
    change(kept, "confirm");
    change(kept, "contradict");
    EXPECT_EQ(summary().heldLately + summary().failedLately, 0) << "三十天之前的";
    now += 1;
    change(kept, "confirm");
    change(kept, "confirm");
    change(dropped, "contradict");
    change(dropped, "retire");

    const affect::LearningSummary result = summary();
    EXPECT_EQ(result.heldLately, 2);
    EXPECT_EQ(result.failedLately, 1);
    ASSERT_EQ(result.practices.size(), 1u) << "放下的不再列出";
    // 单条的次数从它立起来算，不限三十天
    EXPECT_EQ(result.practices[0].held, 3);
    EXPECT_EQ(result.practices[0].failed, 1);
}

TEST_F(LearningReportTest, EarlyStrengtheningIsNotACheck)
{
    openStores();
    const std::int64_t id = learn("有人分享好消息");
    for (const std::string early : {"strengthen", "weaken"})
        sql("INSERT INTO affect_knowledge_history (knowledge_id, version, text, strength, status, change, origin,"
            " created_at) VALUES (" + std::to_string(id) + ", 2, '旧', 0.5, 'active', '" + early +
            "', 'reflection', " + std::to_string(now) + ");");
    const affect::LearningSummary result = summary();
    EXPECT_EQ(result.heldLately + result.failedLately, 0);
    EXPECT_EQ(practice(id).held + practice(id).failed, 0);
}

TEST_F(LearningReportTest, UsesAreResponsesThatWereReallySentWithIt)
{
    openStores();
    const std::int64_t used = learn("有人分享好消息");
    const std::int64_t unused = learn("话题冷下来");
    const std::int64_t dropped = learn("有人抱怨");
    respond({used, dropped}, "sent");
    respond({used}, "sent");
    // 没说、没送到、只走到一半、不知道送到没有
    for (const char *status : {"skipped", "failed", "queued", "unknown"})
        respond({used, unused}, status);
    respond({}, "sent", {unused}); // 她自己用工具查到的
    change(dropped, "retire");

    EXPECT_EQ(practice(used).used, 2);
    EXPECT_EQ(practice(unused).used, 0);
    EXPECT_EQ(summary().usedLately(), 1u) << "放下的不算在用";
    EXPECT_EQ(summary().practices.size(), 2u);
}

TEST_F(LearningReportTest, OneResponseCountsAPracticeOnceAndBrokenRecordsAreSkipped)
{
    openStores();
    const std::int64_t id = learn("有人分享好消息");
    respond({id, id}, "sent");
    for (const std::string broken : {"不是 JSON", "[]", "{\"before\":[1]}", "{\"before\":{\"knowledge\":\"1\"}}", ""})
    {
        respond({id}, "sent");
        sql("UPDATE affect_executions SET recall_json='" + broken + "' WHERE execution_id='exe" +
            std::to_string(responses) + "';");
    }
    EXPECT_EQ(practice(id).used, 1);
}

TEST_F(LearningReportTest, UsesCoverFourteenDays)
{
    openStores();
    const std::int64_t id = learn("有人分享好消息");
    now = static_cast<std::int64_t>(localDayStart(static_cast<std::time_t>(today - 13 * kDay))) - 1;
    respond({id}, "sent");
    EXPECT_EQ(practice(id).used, 0);
    now += 1;
    respond({id}, "sent");
    EXPECT_EQ(practice(id).used, 1);
}

// 决策库没打开过，或是很早的库还没有 recall_json 这一列：做法照样列得出来，只是没有带过的记录
TEST_F(LearningReportTest, PracticesAreListedWithoutResponseRecords)
{
    ASSERT_TRUE(ledger.open());
    const std::int64_t id = learn("有人分享好消息");
    EXPECT_EQ(practice(id).used, 0);
    sql("CREATE TABLE affect_executions (execution_id TEXT PRIMARY KEY, created_at INTEGER, status TEXT);");
    EXPECT_EQ(practice(id).used, 0);
}

TEST_F(LearningReportTest, EachPracticeSaysWhenItWasLearnedAndWhetherItWasTaught)
{
    openStores();
    now = today - 20 * kDay;
    const std::int64_t own = learn("有人分享好消息");
    const std::int64_t taught = learn("话题冷下来", "teaching");
    now = today;
    change(own, "modify", "reflection", "当有人分享好消息时，我先接一句。");
    EXPECT_EQ(practice(own).learnedOn, localDateBefore(static_cast<std::time_t>(today), 20));
    EXPECT_EQ(practice(own).text, "当有人分享好消息时，我先接一句。");
    EXPECT_FALSE(practice(own).taught);
    EXPECT_TRUE(practice(taught).taught);

    // 教的改了一次又撤回那次改动：还是教的
    change(taught, "modify", "teaching", "当话题冷下来时，我换个话题。");
    ASSERT_TRUE(ledger.undoRun(lastRun).ok);
    EXPECT_EQ(report.changesOf(taught).value().at(0).origin, "rollback");
    EXPECT_TRUE(practice(taught).taught);
}

TEST_F(LearningReportTest, TheHistoryOfOnePracticeKeepsEveryChange)
{
    openStores();
    now = today - 2 * kDay;
    const std::int64_t id = learn("有人分享好消息");
    now = today - kDay;
    change(id, "confirm");
    change(id, "modify", "teaching", "当有人分享好消息时，我先接一句。");
    now = today;
    change(id, "withdraw", "teaching");

    const std::vector<affect::PracticeChange> changes = report.changesOf(id).value();
    std::vector<std::string> lines;
    for (const affect::PracticeChange &each : changes)
        lines.push_back(each.date + " " + each.origin + "/" + each.change + " " + each.text);
    const auto date = [this](int daysAgo) { return localDateBefore(static_cast<std::time_t>(today), daysAgo); };
    EXPECT_EQ(lines, (std::vector<std::string>{
                         date(0) + " teaching/withdraw 当有人分享好消息时，我先接一句。",
                         date(1) + " teaching/modify 当有人分享好消息时，我先接一句。",
                         date(1) + " reflection/confirm 当有人分享好消息时，我先听完。",
                         date(2) + " reflection/add 当有人分享好消息时，我先听完。"}));
}

// 护栏立起来之前写下的正文可能带着号码
TEST_F(LearningReportTest, TextWithALongNumberIsNotShown)
{
    openStores();
    const std::int64_t id = seedLegacyKnowledge(path, "habit", 0, 0, "n", "在 800000002 里少说话", now);
    EXPECT_EQ(practice(id).text.find("800000002"), std::string::npos);
    EXPECT_NE(practice(id).text, "");
    EXPECT_EQ(report.changesOf(id).value().at(0).text.find("800000002"), std::string::npos);
}

TEST_F(LearningReportTest, RecentResponsesAreFoundByTime)
{
    openStores();
    const SqliteConnection db = SqliteConnection::openExisting(path);
    SqliteStatement plan(db, "EXPLAIN QUERY PLAN SELECT recall_json FROM affect_executions"
                             " WHERE created_at>=1 AND status='sent';");
    ASSERT_TRUE(plan.next());
    EXPECT_NE(plan.text(3).find("idx_affect_executions_time (created_at>"), std::string::npos) << plan.text(3);
}
