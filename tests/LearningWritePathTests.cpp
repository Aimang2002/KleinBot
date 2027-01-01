#include <gtest/gtest.h>

#include "Affect/DecisionRecorder.h"
#include "Affect/DecisionStore.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/KnowledgeRecall.h"
#include "Affect/Reflection.h"
#include "Perception/GroupContextStore.h"
#include "Perception/ReflectionService.h"
#include "Persistence/LearningBacklog.h"
#include "Port/RecallTrace.h"
#include "utils/LocalDate.h"

#include "GroupCardFixture.h"
#include "GroupReflectionFixture.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <thread>
#include <vector>

// 学习的写入路从头走到尾：群里的经历 → 回想 → 账本 → 历史与依据 → 下一轮取用 → 重启之后。
// 库都是临时目录里的真文件；restart() 把所有对象析构再重新打开，等于进程重启
namespace
{
constexpr std::uint64_t kGroup = 800000002;
constexpr std::uint64_t kBot = 987654321;
constexpr std::uint64_t kAqing = 20002;
constexpr std::uint64_t kLaoyu = 30003;
constexpr std::int64_t kMinute = 60;
constexpr std::int64_t kHour = 3600;

const char *const kComfort = "当别人说加班累时，我先接一句体谅";
const char *const kJoke = "当别人心情不好时，我讲个笑话";
const char *const kAdvice = "当别人抱怨工作时，我给建议";

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-learning-XXXXXX";
        pattern.push_back('\0');
        char *created = mkdtemp(pattern.data());
        if (created != nullptr)
            directory = created;
    }
    ~TemporaryDirectory()
    {
        if (!directory.empty())
            std::filesystem::remove_all(directory);
    }
    std::string file(const std::string &name) const { return directory + "/" + name; }

private:
    std::string directory;
};

// 另开一条连接，建触发器让某一种写入失败。触发器在库里，重启之后还在
class WriteBlocker
{
public:
    explicit WriteBlocker(const std::string &path) { EXPECT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK); }
    ~WriteBlocker() { sqlite3_close(db); }
    WriteBlocker(const WriteBlocker &) = delete;
    WriteBlocker &operator=(const WriteBlocker &) = delete;

    // action 如 "INSERT ON affect_feedback"；when 为空 = 每一行都拦
    void block(const std::string &name, const std::string &action, const std::string &when = {})
    {
        run("CREATE TRIGGER " + name + " BEFORE " + action + (when.empty() ? "" : " WHEN " + when) +
            " BEGIN SELECT RAISE(ABORT, 'blocked'); END;");
    }
    void unblock(const std::string &name) { run("DROP TRIGGER " + name + ";"); }

private:
    void run(const std::string &sql)
    {
        EXPECT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(db);
    }
    sqlite3 *db = nullptr;
};

// 一次进程的生命：同一个目录上的全部学习对象
struct Process
{
    Process(const TemporaryDirectory &directory, const std::int64_t &now, const std::string &reply,
            std::vector<std::string> &prompts)
        : store(directory.file("conversation.db")), recorder(store, affect, [&now] { return now; }),
          ledger(directory.file("conversation.db"), [&now] { return now; }),
          groups(directory.file("conversation.db")), backlog(directory.file("backlog.db"), [&now] { return now; }),
          cards(directory.file("memory.db")),
          service(store, recorder, ledger, &groups, affect, identity,
                  [&reply, &prompts](std::uint64_t) -> affect::ReflectionService::Target
                  {
                      return {[&reply, &prompts](const std::string &, const std::string &user, const std::string &)
                              {
                                  prompts.push_back(user);
                                  return affect::ReflectionService::Answer{reply, ""};
                              },
                              "fake-reflect"};
                  },
                  [&now] { return now; })
    {
        EXPECT_TRUE(recorder.enabled()); // 打开决策库
        service.setBacklog(&backlog);
        service.setGroupCards(&cards.cards);
    }

    Live<AffectOptions> affect{AffectOptions{true, "judge", false, ""}};
    Live<BotIdentity> identity{BotIdentity{kBot, 10001, "Klein"}};
    affect::DecisionStore store;
    affect::DecisionRecorder recorder;
    affect::KnowledgeLedger ledger;
    GroupContextStore groups;
    LearningBacklog backlog;
    GroupCardFixture cards;
    GroupReflectionService service;
};

struct LearningHarness
{
    TemporaryDirectory directory;
    std::int64_t now = static_cast<std::int64_t>(localDayStart(1'800'000'000)) + 10 * kHour;
    std::string reply; // 模型回什么；空 = 没返回
    std::vector<std::string> prompts;
    std::unique_ptr<Process> process = start();
    WriteBlocker ledgerDb{directory.file("conversation.db")}; // 决策库与账本是同一个文件
    WriteBlocker cardDb{directory.file("memory.db")};
    WriteBlocker backlogDb{directory.file("backlog.db")};

    std::unique_ptr<Process> start() { return std::make_unique<Process>(directory, now, reply, prompts); }
    void restart()
    {
        process.reset();
        process = start();
    }

    affect::KnowledgeLedger &ledger()
    {
        EXPECT_TRUE(process->ledger.open());
        return process->ledger;
    }

    void say(std::uint64_t userId, const std::string &nickname, const std::string &text, std::int64_t at)
    {
        GroupMessageRecord record;
        record.groupId = kGroup;
        record.userId = userId;
        record.nickname = nickname;
        record.text = text;
        record.timestamp = at;
        process->groups.append(record);
    }

    // 一次经历：有人说话，她带着此刻取用得到的认识回了一句，别人接着说。返回决策号
    std::string experience(std::int64_t at)
    {
        say(kAqing, "阿青", "今天又加班到十点", at - kMinute);
        const affect::KnowledgeCard carried = nextTurn();
        affect::DecisionRecord decision;
        decision.source = "engagement_turn";
        decision.groupId = kGroup;
        decision.createdAt = at;
        decision.plan.action = "group_say";
        decision.stateJson = nlohmann::json{{"knowledge_ids", carried.judgeIds}}.dump();
        const std::string id = process->recorder.recordDecision(decision);
        EXPECT_FALSE(id.empty());
        affect::ExecutionRecord execution;
        execution.executionId = affect::DecisionRecorder::newExecutionId();
        execution.decisionId = id;
        execution.createdAt = at;
        execution.status = "sent";
        execution.actualText = "辛苦了";
        RecallTrace before;
        before.knowledge = carried.replyIds;
        execution.recallJson = recallJson(before, RecallTrace{});
        EXPECT_TRUE(process->recorder.recordExecution(execution));
        say(kLaoyu, "老余", "大家都不容易", at + kMinute);
        return id;
    }

    // 下一轮群聊会带上的认识：两条群聊路径共用的那个装配点
    affect::KnowledgeCard nextTurn()
    {
        return affect::knowledgeCardFor(true, &process->ledger, {kGroup, {kAqing, kLaoyu}, {}, "turn"});
    }

    // 让她从一次经历里学会几条做法，返回编号（与 texts 同序）
    std::vector<std::int64_t> learn(const std::vector<std::string> &texts)
    {
        const std::string id = experience(now - kHour);
        nlohmann::json changes = nlohmann::json::array();
        for (const std::string &text : texts)
            changes.push_back(added(text, id));
        reply = nlohmann::json{{"changes", changes}}.dump();
        EXPECT_EQ(process->service.runNow(kGroup, false).written, texts.size());
        std::vector<std::int64_t> ids;
        for (const std::string &text : texts)
            ids.push_back(idOf(text));
        now += kHour;
        return ids;
    }

    std::int64_t idOf(const std::string &text)
    {
        for (const affect::KnowledgeEntry &entry : ledger().query({}))
            if (entry.text == text)
                return entry.id;
        ADD_FAILURE() << "账本里没有：" << text;
        return 0;
    }

    double strengthOf(std::int64_t id) { return ledger().find(id).value_or(affect::KnowledgeEntry{}).strength; }

    std::size_t readingsOf(const std::string &decisionId)
    {
        std::size_t count = 0;
        for (const affect::FeedbackRecord &feedback : process->store.feedbackFor(decisionId))
            count += feedback.source == "self_reflection" ? 1 : 0;
        return count;
    }

    // 历史里某一种变化的行数
    std::size_t rowsOf(std::int64_t id, const std::string &change)
    {
        const std::vector<affect::KnowledgeHistoryRow> rows = ledger().history(id);
        return static_cast<std::size_t>(std::count_if(rows.begin(), rows.end(), [&change](const auto &row)
                                                      { return row.change == change; }));
    }

    std::size_t waiting() { return process->backlog.list(affect::ReflectionService::kBacklogKind).value().size(); }

    static nlohmann::json added(const std::string &text, const std::string &decisionId)
    {
        return {{"op", "add"}, {"text", text}, {"search_text", "词"}, {"evidence", {"decision:" + decisionId}}};
    }
    static nlohmann::json checked(std::int64_t id, const std::string &decisionId, const std::string &result)
    {
        return {{"id", id}, {"decision_id", decisionId}, {"result", result}};
    }
    static nlohmann::json read(const std::string &decisionId)
    {
        return {{"decision_id", decisionId}, {"reading", "这次接住了"}, {"polarity", "good"}, {"confidence", 0.8}};
    }
};

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}
} // namespace

// 走真的调度与工作线程：一次回想里检验、新增、改写、放下都写成，历史说得出是哪次运行、凭哪次经历，
// 下一轮带上的就是改过之后的样子；重启之后一样，而且不会把这次经历再回想一遍
TEST(LearningWritePathTest, FromExperienceToTheNextTurnAndAcrossARestart)
{
    LearningHarness harness;
    const std::vector<std::int64_t> ids = harness.learn({kComfort, kJoke, kAdvice});
    const std::int64_t comfort = ids[0], joke = ids[1], advice = ids[2];
    EXPECT_EQ(harness.nextTurn().replyIds, ids) << "学到的下一轮就带上";

    const std::string rewritten = "当熟人心情不好且气氛轻松时，我讲个笑话";
    const std::string fresh = "当有人报喜时，我先恭喜再问细节";
    const std::string id = harness.experience(harness.now);
    harness.reply = nlohmann::json{
        {"readings", {LearningHarness::read(id)}},
        {"checks",
         {LearningHarness::checked(comfort, id, "held"), LearningHarness::checked(joke, id, "failed"),
          LearningHarness::checked(advice, id, "failed")}},
        {"changes",
         {LearningHarness::added(fresh, id),
          {{"op", "modify"}, {"id", joke}, {"text", rewritten}, {"evidence", {"decision:" + id}}, {"why", "场合太宽"}},
          {{"op", "retire"}, {"id", advice}, {"evidence", {"decision:" + id}}}}}}
                        .dump();

    // 等满最长等待时间，由 pump 排队、工作线程去跑
    harness.now += affect::ReflectionRules::kMaxWaitSeconds;
    harness.process->service.start();
    harness.process->service.pump(harness.now);
    for (int tries = 0; tries < 1000 && harness.process->service.progressOf(kGroup).lastRun != harness.now; ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    harness.process->service.shutdown();
    ASSERT_EQ(harness.process->service.progressOf(kGroup).lastRun, harness.now) << "自动调度没有跑完";
    const std::int64_t added = harness.idOf(fresh);

    const auto expectLearned = [&]
    {
        EXPECT_NEAR(harness.strengthOf(comfort), 0.7, 1e-9);
        EXPECT_NEAR(harness.strengthOf(joke), 0.4, 1e-9) << "改写不把强度抬回去";
        EXPECT_NEAR(harness.strengthOf(added), affect::KnowledgeRules::kReflectionStrength, 1e-9);
        EXPECT_EQ(harness.ledger().find(joke)->text, rewritten);
        EXPECT_EQ(harness.ledger().find(advice)->status, "retired");

        // 每一处改动都查得到：同一个运行号，依据是这次经历，而且这次经历在决策库里真有
        std::string runId;
        const std::vector<std::pair<std::int64_t, std::string>> latest = {
            {comfort, "confirm"}, {joke, "modify"}, {advice, "retire"}, {added, "add"}};
        for (const auto &[entryId, change] : latest)
        {
            const affect::KnowledgeHistoryRow row = harness.ledger().history(entryId).front();
            const affect::KnowledgeEntry entry = harness.ledger().find(entryId).value();
            EXPECT_EQ(row.change, change);
            EXPECT_EQ(row.origin, "reflection");
            EXPECT_EQ(row.version, entry.version);
            EXPECT_EQ(row.text, entry.text);
            EXPECT_EQ(row.status, entry.status);
            EXPECT_DOUBLE_EQ(row.strength, entry.strength);
            EXPECT_EQ(nlohmann::json::parse(row.evidenceJson)["ids"], nlohmann::json({"decision:" + id}));
            runId = runId.empty() ? row.runId : runId;
            EXPECT_EQ(row.runId, runId);
        }
        EXPECT_FALSE(runId.empty());
        EXPECT_EQ(harness.rowsOf(joke, "contradict"), 1u);
        EXPECT_EQ(harness.rowsOf(advice, "contradict"), 1u);
        EXPECT_TRUE(harness.process->store.findDecision(id).has_value());
        EXPECT_EQ(harness.readingsOf(id), 1u);

        const affect::KnowledgeCard card = harness.nextTurn();
        EXPECT_EQ(card.replySection, std::string("[你的认识]\n") + kComfort + "\n" + rewritten + "\n" + fresh);
        EXPECT_EQ(card.replyIds, (std::vector<std::int64_t>{comfort, joke, added}));
        EXPECT_EQ(card.judgeIds, card.replyIds);
    };
    expectLearned();

    harness.restart();
    expectLearned();
    const std::size_t asked = harness.prompts.size();
    EXPECT_EQ(harness.process->service.runNow(kGroup, true).skipped, "没有待回想的经历");
    EXPECT_EQ(harness.prompts.size(), asked);

    // 重启后的下一次回想看得到检验记录
    harness.experience(harness.now);
    harness.now += kHour;
    harness.reply = "{\"readings\":[]}";
    ASSERT_TRUE(harness.process->service.runNow(kGroup, false).ran);
    EXPECT_TRUE(contains(harness.prompts.back(), "成立 1 次、不成立 0 次：" + std::string(kComfort)));
    EXPECT_TRUE(contains(harness.prompts.back(), "成立 0 次、不成立 1 次：" + rewritten));
}

// 四段输出里各坏一条（还有根本不是对象的），坏的不拖累同一段、也不拖累别的段
TEST(LearningWritePathTest, ABadItemInEveryPartLeavesTheRestWritten)
{
    LearningHarness harness;
    const std::int64_t comfort = harness.learn({kComfort}).front();
    const std::string id = harness.experience(harness.now - kHour);
    harness.reply = nlohmann::json{
        {"readings", {"不是对象", LearningHarness::read("dec_nope"), LearningHarness::read(id)}},
        {"checks",
         {42, LearningHarness::checked(999, id, "held"), LearningHarness::checked(comfort, id, "maybe"),
          LearningHarness::checked(comfort, id, "held")}},
        {"changes",
         {nullptr,
          {{"op", "modify"}, {"id", 999}, {"text", "当没有这一条时，我改不了"}},
          {{"op", "add"}, {"text", 12}, {"search_text", "词"}},
          LearningHarness::added("当依据是编的时，我不收", "dec_nope"),
          LearningHarness::added(kJoke, id)}},
        {"group_card",
         {"不是对象", {{"attribute", "群号"}, {"value", "1234567"}}, {{"attribute", "常聊的话题"}, {"value", "加班"}}}}}
                        .dump();
    const affect::ReflectionReport report = harness.process->service.runNow(kGroup, false);
    EXPECT_TRUE(report.skipped.empty()) << report.skipped;
    EXPECT_EQ(report.readings, 1u);
    EXPECT_EQ(report.checked, 1u);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(report.cardWritten, 1u);
    EXPECT_EQ(report.rejected, 7u);
    EXPECT_NEAR(harness.strengthOf(comfort), 0.7, 1e-9);
    EXPECT_EQ(harness.ledger().query({}).size(), 2u);
    EXPECT_EQ(harness.waiting(), 0u) << "不合格的不算没写成，不进积压";
}

// 账本写到一半失败：已经写下的检验一起撤销，不留半截；没写成的连同回答存着，重启之后补写，恰好一次
TEST(LearningWritePathTest, AHalfWrittenRunIsUndoneAndLandsExactlyOnceAfterARestart)
{
    LearningHarness harness;
    const std::int64_t comfort = harness.learn({kComfort}).front();
    const std::string id = harness.experience(harness.now - kHour);
    harness.reply = nlohmann::json{{"readings", {LearningHarness::read(id)}},
                                   {"checks", {LearningHarness::checked(comfort, id, "held")}},
                                   {"changes", {LearningHarness::added(kJoke, id)}}}
                        .dump();
    harness.ledgerDb.block("no_add_row", "INSERT ON affect_knowledge_history", "NEW.change='add'");
    const affect::ReflectionReport failed = harness.process->service.runNow(kGroup, false);
    EXPECT_EQ(failed.skipped, "结果没写进去");
    EXPECT_EQ(failed.checked, 0u);
    EXPECT_NEAR(harness.strengthOf(comfort), 0.6, 1e-9) << "检验和新增在同一个事务里";
    EXPECT_EQ(harness.rowsOf(comfort, "confirm"), 0u);
    EXPECT_EQ(harness.ledger().query({}).size(), 1u);
    EXPECT_EQ(harness.waiting(), 1u);
    const std::size_t asked = harness.prompts.size();

    harness.ledgerDb.unblock("no_add_row");
    harness.restart();
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    const affect::ReflectionReport landed = harness.process->service.replayDue();
    EXPECT_TRUE(landed.skipped.empty()) << landed.skipped;
    EXPECT_EQ(landed.checked, 1u);
    EXPECT_EQ(landed.written, 1u);
    EXPECT_NEAR(harness.strengthOf(comfort), 0.7, 1e-9);
    EXPECT_EQ(harness.readingsOf(id), 1u) << "当时就写成了的读法不重写";
    EXPECT_EQ(harness.waiting(), 0u);
    EXPECT_EQ(harness.process->service.replayDue().skipped, "没有到点的积压");
    EXPECT_EQ(harness.prompts.size(), asked) << "补写不再问模型";
}

// 只有读法没写成：账本那份照常写，补写时不再动账本
TEST(LearningWritePathTest, OnlyTheReadingThatFailedIsWrittenLater)
{
    LearningHarness harness;
    const std::int64_t comfort = harness.learn({kComfort}).front();
    const std::string id = harness.experience(harness.now - kHour);
    harness.reply = nlohmann::json{{"readings", {LearningHarness::read(id)}},
                                   {"checks", {LearningHarness::checked(comfort, id, "held")}}}
                        .dump();
    harness.ledgerDb.block("no_reading", "INSERT ON affect_feedback");
    const affect::ReflectionReport failed = harness.process->service.runNow(kGroup, false);
    EXPECT_EQ(failed.skipped, "结果没写进去");
    EXPECT_EQ(failed.checked, 1u);
    EXPECT_EQ(harness.readingsOf(id), 0u);

    harness.ledgerDb.unblock("no_reading");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    const affect::ReflectionReport landed = harness.process->service.replayDue();
    EXPECT_TRUE(landed.skipped.empty()) << landed.skipped;
    EXPECT_EQ(landed.readings, 1u);
    EXPECT_EQ(harness.readingsOf(id), 1u);
    EXPECT_EQ(harness.rowsOf(comfort, "confirm"), 1u);
    EXPECT_NEAR(harness.strengthOf(comfort), 0.7, 1e-9);
}

// 一次经历有两条读法、只写成了一条：补写时写上剩下的那条，已经写成的不再记一份
TEST(LearningWritePathTest, TheSecondReadingOfAnExperienceIsNotLostWhenOnlyTheFirstWasWritten)
{
    LearningHarness harness;
    const std::string id = harness.experience(harness.now - kHour);
    nlohmann::json second = LearningHarness::read(id);
    second["reading"] = "后来话题就散了";
    harness.reply = nlohmann::json{{"readings", {LearningHarness::read(id), second}}}.dump();
    harness.ledgerDb.block("no_second", "INSERT ON affect_feedback", "instr(NEW.evidence_json, '话题就散了') > 0");
    const affect::ReflectionReport failed = harness.process->service.runNow(kGroup, false);
    EXPECT_EQ(failed.skipped, "结果没写进去");
    EXPECT_EQ(failed.readings, 1u);

    harness.ledgerDb.unblock("no_second");
    harness.restart();
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    const affect::ReflectionReport landed = harness.process->service.replayDue();
    EXPECT_TRUE(landed.skipped.empty()) << landed.skipped;
    EXPECT_EQ(landed.readings, 1u);
    EXPECT_EQ(harness.readingsOf(id), 2u);
    EXPECT_EQ(harness.waiting(), 0u);
}

// 两条都没写成，补写时先写成一条、连积压也没更新就重启了：下次拿到的还是两条，只补没写成的那条
TEST(LearningWritePathTest, AReadingWrittenDuringAnInterruptedRetryIsNotWrittenAgain)
{
    LearningHarness harness;
    const std::string id = harness.experience(harness.now - kHour);
    nlohmann::json second = LearningHarness::read(id);
    second["reading"] = "后来话题就散了";
    harness.reply = nlohmann::json{{"readings", {LearningHarness::read(id), second}}}.dump();
    harness.ledgerDb.block("no_reading", "INSERT ON affect_feedback");
    EXPECT_EQ(harness.process->service.runNow(kGroup, false).skipped, "结果没写进去");

    harness.ledgerDb.unblock("no_reading");
    harness.ledgerDb.block("no_second", "INSERT ON affect_feedback", "instr(NEW.evidence_json, '话题就散了') > 0");
    harness.backlogDb.block("no_update", "UPDATE OF context_json ON learning_backlog");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    EXPECT_EQ(harness.process->service.replayDue().readings, 1u);

    harness.ledgerDb.unblock("no_second");
    harness.backlogDb.unblock("no_update");
    harness.restart();
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    EXPECT_EQ(harness.process->service.replayDue().readings, 1u);
    EXPECT_EQ(harness.readingsOf(id), 2u);
}

// 早先存下的请求：上下文里没有“当时用着的认识”与说话人，回答里还写着旧的 withdraw。重启之后补上，
// 改写、放下、新增都写得进去；只有核对不了的检验不收
TEST(LearningWritePathTest, AnOldStoredRequestIsStillWrittenAfterARestart)
{
    LearningHarness harness;
    const std::vector<std::int64_t> ids = harness.learn({kComfort, kJoke});
    const std::string id = harness.experience(harness.now - kHour);
    const nlohmann::json oldContext{{"decision_ids", {id}},
                                    {"material", {"今天又加班到十点", "大家都不容易"}},
                                    {"nicknames", {"阿青", "老余"}},
                                    {"present_users", {kAqing, kLaoyu}},
                                    {"experiences", 1}};
    ASSERT_NE(harness.process->backlog.store(affect::ReflectionService::kBacklogKind, kGroup, "旧的 system", "旧的 user",
                                             oldContext.dump()),
              0);
    harness.restart();
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = nlohmann::json{
        {"readings", {LearningHarness::read(id)}},
        {"checks", {LearningHarness::checked(ids[0], id, "held")}},
        {"changes",
         {{{"op", "modify"}, {"id", ids[0]}, {"text", "当熟人说加班累时，我先接一句体谅"}},
          {{"op", "withdraw"}, {"id", ids[1]}},
          LearningHarness::added(kAdvice, id)}}}
                        .dump();
    const affect::ReflectionReport replayed = harness.process->service.replayDue();
    EXPECT_TRUE(replayed.skipped.empty()) << replayed.skipped;
    EXPECT_EQ(harness.prompts.back(), "旧的 user");
    EXPECT_EQ(replayed.readings, 1u);
    EXPECT_EQ(replayed.checked, 0u);
    EXPECT_EQ(replayed.rejected, 1u);
    EXPECT_EQ(replayed.written, 3u);
    EXPECT_EQ(harness.ledger().find(ids[1])->status, "retired");
    EXPECT_EQ(nlohmann::json::parse(harness.ledger().history(ids[0]).front().evidenceJson)["ids"],
              nlohmann::json({"decision:" + id}));
    EXPECT_EQ(harness.waiting(), 0u);
    EXPECT_EQ(harness.nextTurn().replySection,
              std::string("[你的认识]\n当熟人说加班累时，我先接一句体谅\n") + kAdvice);
}

// 群卡没写进去、积压也存不进：游标不动，过一阵同一批经历整个再回想一遍。已经记过的检验与读法不再记一次，
// 不然一次经历会把强度改两遍
TEST(LearningWritePathTest, ReflectingOnTheSameExperienceAgainDoesNotCountItTwice)
{
    LearningHarness harness;
    const std::vector<std::int64_t> ids = harness.learn({kComfort, kJoke});
    const std::string id = harness.experience(harness.now - kHour);
    harness.reply = nlohmann::json{
        {"readings", {LearningHarness::read(id)}},
        {"checks", {LearningHarness::checked(ids[0], id, "held"), LearningHarness::checked(ids[1], id, "failed")}},
        {"group_card", {{{"attribute", "常聊的话题"}, {"value", "加班"}}}}}
                        .dump();
    harness.cardDb.block("no_card", "INSERT ON memory_current_facts");
    harness.backlogDb.block("no_store", "INSERT ON learning_backlog");
    EXPECT_EQ(harness.process->service.runNow(kGroup, false).skipped, "结果没写进去");
    EXPECT_NEAR(harness.strengthOf(ids[0]), 0.7, 1e-9);

    harness.cardDb.unblock("no_card");
    harness.backlogDb.unblock("no_store");
    harness.now += affect::ReflectionRules::kRetrySeconds;
    const affect::ReflectionReport again = harness.process->service.runNow(kGroup, false);
    EXPECT_TRUE(again.skipped.empty()) << again.skipped;
    EXPECT_EQ(again.cardWritten, 1u) << "上次没写成的这次写成";
    EXPECT_EQ(again.checked, 0u);
    EXPECT_EQ(again.readings, 0u);
    EXPECT_NEAR(harness.strengthOf(ids[0]), 0.7, 1e-9);
    EXPECT_NEAR(harness.strengthOf(ids[1]), 0.4, 1e-9);
    EXPECT_EQ(harness.rowsOf(ids[0], "confirm"), 1u);
    EXPECT_EQ(harness.rowsOf(ids[1], "contradict"), 1u);
    EXPECT_EQ(harness.readingsOf(id), 1u);
}

// 同一批经历重新问了一遍模型，这次换了个说法：一次经历已经有读法了，不再记一份
TEST(LearningWritePathTest, AskingAgainWithOtherWordsDoesNotAddAnotherReading)
{
    LearningHarness harness;
    harness.learn({kComfort});
    const std::string id = harness.experience(harness.now - kHour);
    nlohmann::json answer{{"readings", {LearningHarness::read(id)}}};
    harness.reply = answer.dump();
    harness.ledgerDb.block("no_progress", "UPDATE ON perception_meta");
    EXPECT_EQ(harness.process->service.runNow(kGroup, false).readings, 1u);
    harness.ledgerDb.unblock("no_progress");
    harness.restart();

    answer["readings"][0]["reading"] = "大家顺着聊下去了";
    harness.reply = answer.dump();
    const affect::ReflectionReport again = harness.process->service.runNow(kGroup, false);
    ASSERT_TRUE(again.ran) << "进度没存下，会再看一遍";
    EXPECT_EQ(again.readings, 0u);
    EXPECT_EQ(harness.readingsOf(id), 1u);
}

// 结果写成了、进度没写进去，这时进程重启：游标还在老地方，同一批经历会再看一遍，同样不能记两次
TEST(LearningWritePathTest, ALostCursorAcrossARestartDoesNotCountTheSameCheckTwice)
{
    LearningHarness harness;
    const std::int64_t comfort = harness.learn({kComfort}).front();
    const std::string id = harness.experience(harness.now - kHour);
    harness.reply = nlohmann::json{{"readings", {LearningHarness::read(id)}},
                                   {"checks", {LearningHarness::checked(comfort, id, "held")}}}
                        .dump();
    harness.ledgerDb.block("no_progress", "UPDATE ON perception_meta");
    EXPECT_EQ(harness.process->service.runNow(kGroup, false).checked, 1u);
    harness.ledgerDb.unblock("no_progress");
    harness.restart();

    // 第二次模型改了主意也一样：这次经历已经给这一条下过结论
    nlohmann::json changedMind = nlohmann::json::parse(harness.reply);
    changedMind["checks"][0]["result"] = "failed";
    harness.reply = changedMind.dump();
    ASSERT_TRUE(harness.process->service.runNow(kGroup, false).ran) << "进度没存下，会再看一遍";
    EXPECT_EQ(harness.ledger().history(comfort).size(), 2u);
    EXPECT_NEAR(harness.strengthOf(comfort), 0.7, 1e-9);
    EXPECT_EQ(harness.readingsOf(id), 1u);

    // 别的经历照常检验
    const std::string later = harness.experience(harness.now);
    harness.now += kHour;
    harness.reply = nlohmann::json{{"checks", {LearningHarness::checked(comfort, later, "held")}}}.dump();
    EXPECT_EQ(harness.process->service.runNow(kGroup, false).checked, 1u);
    EXPECT_NEAR(harness.strengthOf(comfort), 0.8, 1e-9);
}
