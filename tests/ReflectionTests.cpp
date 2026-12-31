#include <gtest/gtest.h>

#include "Action/ConsolidateAction.h"
#include "Action/KnowledgeAction.h"
#include "Action/ReflectAction.h"
#include "Affect/BehaviorPlan.h"
#include "Affect/Consolidation.h"
#include "Affect/DecisionRecord.h"
#include "Affect/DecisionRecorder.h"
#include "Affect/DecisionStore.h"
#include "Affect/KnowledgeGuard.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/Reflection.h"
#include "Perception/GroupContextStore.h"
#include "Perception/ReflectionService.h"
#include "utils/LocalDate.h"
#include "Persistence/LearningBacklog.h"
#include "Port/RecallTrace.h"
#include "utils/ForgetGate.h"

#include "GroupCardFixture.h"
#include "LegacyKnowledgeSeed.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <map>
#include <string>
#include <thread>
#include <vector>

// 经历层 E3（ADR-030）：回想——材料装配、模型输出的校验与落账、调度、手动触发
namespace
{
constexpr std::uint64_t kGroup = 800000002;
constexpr std::uint64_t kBot = 987654321;
constexpr std::uint64_t kManager = 10001;
constexpr std::uint64_t kAqing = 20002;
constexpr std::uint64_t kLaoyu = 30003;
constexpr std::int64_t kMinute = 60;
constexpr std::int64_t kHour = 3600;

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-reflection-XXXXXX";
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
    const std::string &path() const { return directory; }

private:
    std::string directory;
};

struct Harness
{
    TemporaryDirectory directory;
    GroupCardFixture groupFacts{directory.path() + "/memory.db"}; // 群卡（ADR-036）：默认不接，测试按需 setGroupCards
    Live<AffectOptions> affect{AffectOptions{true, "judge", false, ""}};
    Live<BotIdentity> identity{BotIdentity{kBot, kManager, "Klein"}};
    // 当天 10:00 起（本地日历日内，当日帽不跨零点）
    std::int64_t now = static_cast<std::int64_t>(localDayStart(1'800'000'000)) + 10 * kHour;
    affect::DecisionStore store{directory.path() + "/conversation.db"};
    affect::DecisionRecorder recorder{store, affect, [this] { return now; }};
    affect::KnowledgeLedger ledger{directory.path() + "/conversation.db", [this] { return now; }};
    GroupContextStore groups{directory.path() + "/conversation.db"};
    std::vector<std::string> systems;
    std::vector<std::string> users;
    std::vector<std::string> purposes;
    std::vector<std::uint64_t> resolvedFor; // 每次解析调用目标时给的群号
    std::string reply; // 模型回什么
    bool workerAvailable = true;
    std::string answeredBy; // 实际回答的模型（按顺序换模型，ADR-037）；空 = 就是首选
    std::function<void()> duringCall; // 模型调用期间做什么（测试“正在回想”用；空 = 立即返回）
    affect::ReflectionService service{store,
                                      recorder,
                                      ledger,
                                      &groups,
                                      affect,
                                      identity,
                                      [this](std::uint64_t groupId) -> affect::ReflectionService::Target
                                      {
                                          resolvedFor.push_back(groupId);
                                          if (!workerAvailable)
                                              return {};
                                          return {[this](const std::string &system, const std::string &user,
                                                         const std::string &purpose)
                                                  {
                                                      if (duringCall)
                                                          duringCall();
                                                      systems.push_back(system);
                                                      users.push_back(user);
                                                      purposes.push_back(purpose);
                                                      return affect::ReflectionService::Answer{reply, answeredBy};
                                                  },
                                                  "fake-reflect"};
                                      },
                                      [this] { return now; }};

    Harness()
    {
        EXPECT_TRUE(recorder.enabled()); // 打开决策库
        EXPECT_TRUE(ledger.open());
        // 评测期冻结（ADR-042）默认开着。被冻住的逻辑（检验改强度、增改写账本、执行整理）恢复时还要原样
        // 可用，所以这里解冻、让既有的回归测试照旧跑；冻结本身由名字带 Frozen 的几项单独测
        service.setLearningFrozen(false);
        service.setSoulSource([] { return std::string("她话不多，接话先接情绪。"); });
        service.setFactsSource([] { return std::string("她住在上海。"); });
    }

    void say(std::uint64_t userId, const std::string &nickname, const std::string &text,
             std::int64_t at, const std::string &messageId = {})
    {
        GroupMessageRecord record;
        record.groupId = kGroup;
        record.userId = userId;
        record.nickname = nickname;
        record.text = text;
        record.timestamp = at;
        record.messageId = messageId;
        groups.append(record);
    }

    // 她在会话轮里说了一句：决策（计划 v2）+ 执行 + 群缓冲里的自消息；返回决策 id
    std::string speak(const std::string &text, std::int64_t at, const std::string &occasion = "大家在聊加班",
                      const std::string &status = "sent")
    {
        affect::DecisionRecord decision;
        decision.source = "engagement_turn";
        decision.groupId = kGroup;
        decision.createdAt = at;
        decision.plan.schemaVersion = affect::BehaviorPlan::kSchemaVersionV2;
        decision.plan.action = "group_say";
        decision.plan.move = "comfort";
        decision.plan.length = "one";
        decision.plan.occasion = occasion;
        decision.plan.why = "test";
        decision.policyVersion = "judge_v2";
        decision.planVersion = "judge_plan_v2";
        const std::string id = recorder.recordDecision(decision);
        EXPECT_FALSE(id.empty());
        affect::ExecutionRecord execution;
        execution.executionId = affect::DecisionRecorder::newExecutionId();
        execution.decisionId = id;
        execution.createdAt = at;
        execution.status = status;
        execution.actualText = status == "skipped" ? std::string() : text;
        EXPECT_TRUE(recorder.recordExecution(execution));
        if (status != "skipped")
        {
            GroupMessageRecord self;
            self.groupId = kGroup;
            self.userId = kBot;
            self.nickname = "Klein";
            self.text = text;
            self.timestamp = at;
            self.isSelf = true;
            groups.append(self);
        }
        return id;
    }

    std::string inTheMoment(const std::string &decisionId, const std::string &reading, std::int64_t at)
    {
        affect::FeedbackRecord feedback;
        feedback.decisionId = decisionId;
        feedback.createdAt = at;
        feedback.source = "in_the_moment";
        feedback.status = "known";
        feedback.evidenceJson = nlohmann::json{{"reading", reading}, {"observed_in", "dec_x"}}.dump();
        EXPECT_TRUE(recorder.recordFeedback(feedback));
        return feedback.feedbackId;
    }

    std::int64_t teach(const std::string &text)
    {
        affect::KnowledgeChange change;
        change.op = "add";
        change.kind = "habit";
        change.key = "t_test";
        change.text = text;
        change.searchText = text;
        affect::KnowledgeRunContext context;
        context.origin = "teaching";
        context.evidenceExists = [](const std::string &) { return true; };
        const affect::KnowledgeRunResult result = ledger.apply({change}, context);
        EXPECT_TRUE(result.ok);
        EXPECT_EQ(result.written.size(), 1u);
        return result.written.empty() ? 0 : result.written.front();
    }

    // 她自己在回想里学到的一条（作者是回想，可以被检验）
    std::int64_t learn(const std::string &text)
    {
        affect::KnowledgeChange change;
        change.op = "add";
        change.kind = "habit";
        change.key = affect::reflectionKey(text);
        change.text = text;
        change.searchText = text;
        change.evidence = {"decision:seed"};
        affect::KnowledgeRunContext context;
        context.origin = "reflection";
        context.groupId = kGroup;
        context.evidenceExists = [](const std::string &) { return true; };
        const affect::KnowledgeRunResult result = ledger.apply({change}, context);
        EXPECT_EQ(result.written.size(), 1u);
        return result.written.empty() ? 0 : result.written.front();
    }

    // 她自己在回想里学到的一条说话方式（kind=style，ADR-044）
    std::int64_t learnStyle(const std::string &text)
    {
        affect::KnowledgeChange change;
        change.op = "add";
        change.kind = "style";
        change.key = affect::reflectionKey(text);
        change.text = text;
        change.searchText = text;
        change.evidence = {"decision:seed"};
        affect::KnowledgeRunContext context;
        context.origin = "reflection";
        context.groupId = kGroup;
        context.evidenceExists = [](const std::string &) { return true; };
        // 说话方式要有多人证据：每个标记都由两个群友在三条消息里用过
        std::vector<affect::KnowledgeUtterance> heard;
        for (const std::string &marker : affect::KnowledgeGuard::styleMarkers(text, affect::KnowledgeGuard::MarkerSpan::BeforeExample))
            for (const std::uint64_t speaker : {kAqing, kLaoyu, kAqing})
                heard.push_back({"seed" + std::to_string(heard.size()), speaker, "用过" + marker});
        context.utterances = heard;
        const affect::KnowledgeRunResult result = ledger.apply({change}, context);
        EXPECT_EQ(result.written.size(), 1u);
        return result.written.empty() ? 0 : result.written.front();
    }

    // 一次带着认识的经历（ADR-040）：判定器读到的记在决策的 state_json，表达时拿到的记在执行的 recall_json
    std::string speakUsing(const std::string &text, std::int64_t at, const std::vector<std::int64_t> &judgeIds,
                           const std::vector<std::int64_t> &replyIds, const std::string &status = "sent")
    {
        affect::DecisionRecord decision;
        decision.source = "engagement_turn";
        decision.groupId = kGroup;
        decision.createdAt = at;
        decision.plan.schemaVersion = affect::BehaviorPlan::kSchemaVersionV2;
        decision.plan.action = "group_say";
        decision.plan.move = "comfort";
        decision.plan.length = "one";
        decision.plan.occasion = "大家在聊加班";
        decision.plan.why = "test";
        decision.policyVersion = "judge_v2";
        decision.planVersion = "judge_plan_v2";
        if (!judgeIds.empty())
            decision.stateJson = nlohmann::json{{"knowledge_ids", judgeIds}}.dump();
        const std::string id = recorder.recordDecision(decision);
        EXPECT_FALSE(id.empty());
        affect::ExecutionRecord execution;
        execution.executionId = affect::DecisionRecorder::newExecutionId();
        execution.decisionId = id;
        execution.createdAt = at;
        execution.status = status;
        execution.actualText = status == "skipped" ? std::string() : text;
        RecallTrace before;
        before.knowledge = replyIds;
        execution.recallJson = recallJson(before, RecallTrace{});
        EXPECT_TRUE(recorder.recordExecution(execution));
        if (status != "skipped")
        {
            GroupMessageRecord self;
            self.groupId = kGroup;
            self.userId = kBot;
            self.nickname = "Klein";
            self.text = text;
            self.timestamp = at;
            self.isSelf = true;
            groups.append(self);
        }
        return id;
    }

    // 群友再聊几句（阿青、老余轮着说，都在经历的现场里）：说话形态要有足够的文字材料才写（ADR-044）
    void chatter(std::size_t count)
    {
        for (std::size_t index = 0; index < count; ++index)
            say(index % 2 == 0 ? kAqing : kLaoyu, index % 2 == 0 ? "阿青" : "老余",
                "闲聊第 " + std::to_string(index) + " 句", now - 40 * kMinute + static_cast<std::int64_t>(index));
    }

    // 一次典型的经历：她 10:00 说了一句，之后两人接话，10:05 判定器写了当场察觉；现在是 11:00
    std::string typicalExperience()
    {
        say(kAqing, "阿青", "今天又加班到十点", now - kHour);
        const std::string id = speak("辛苦了，先吃口热的", now - kHour + kMinute);
        say(kLaoyu, "老余", "加班狗抱团取暖才是正经事", now - kHour + 2 * kMinute);
        say(kAqing, "阿青", "热的都凉了", now - kHour + 3 * kMinute);
        inTheMoment(id, "她接了一句体谅，阿青接着说下去了", now - kHour + 5 * kMinute);
        return id;
    }
};

std::string okOutput(const std::string &decisionId)
{
    return nlohmann::json{
        {"readings",
         {{{"decision_id", decisionId},
           {"reading", "我接了句体谅，两个人都接着聊，算接住了"},
           {"polarity", "good"},
           {"confidence", 0.8}}}},
        {"changes",
         {{{"op", "add"},
           {"text", "当别人说加班累时，我先接一句体谅，不急着出主意"},
           {"search_text", "加班 累 体谅"},
           {"evidence", {"decision:" + decisionId}},
           {"why", "两次都接住了"}}}}}
        .dump();
}
} // namespace

TEST(ReflectionTest, PromptCarriesExperienceAftermathKnowledgeAndPeople)
{
    Harness harness;
    const std::int64_t taught = harness.teach("当有人聊政治时，我不接话");
    const std::int64_t style = harness.learnStyle("当群友在玩笑句尾带一个孤立的“（”时，我也在句尾补一个“（”");
    const std::string id = harness.typicalExperience();
    harness.say(kManager, "阿芒", "克莱茵今天状态不错", harness.now - 30 * kMinute);
    harness.reply = okOutput(id);

    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);
    EXPECT_EQ(harness.purposes, (std::vector<std::string>{"回想"}));
    EXPECT_EQ(harness.resolvedFor, (std::vector<std::uint64_t>{kGroup}));
    EXPECT_EQ(report.experiences, 1u);
    ASSERT_EQ(harness.users.size(), 1u);
    const std::string &prompt = harness.users.front();
    // 人格、事实、此刻、群号、部署者昵称
    EXPECT_NE(prompt.find("她话不多，接话先接情绪。"), std::string::npos);
    EXPECT_NE(prompt.find("她住在上海。"), std::string::npos);
    EXPECT_NE(prompt.find("此刻：现在是"), std::string::npos);
    EXPECT_NE(prompt.find("群号：" + std::to_string(kGroup)), std::string::npos);
    EXPECT_NE(prompt.find("部署者在这个群里的昵称是“阿芒”"), std::string::npos);
    // 她的认识带编号与“教导”标记
    EXPECT_NE(prompt.find("#" + std::to_string(taught) + "｜到处都算｜教导：当有人聊政治时，我不接话"), std::string::npos);
    // 说话方式标“说话方式”，让她看得出已经记过
    EXPECT_NE(prompt.find("#" + std::to_string(style) + "｜说话方式：当群友在玩笑句尾带一个孤立的“（”时，我也在句尾补一个“（”"),
              std::string::npos);
    // 没接群卡：那一段写“还没有”
    EXPECT_NE(prompt.find("这个群的群卡（关于这个群的事实；说同一件事沿用已有的项）：\n（还没有）\n"), std::string::npos);
    // 经历：编号、场合、做法、她的话、之后的现场、已有读法
    EXPECT_NE(prompt.find("经历 decision:" + id), std::string::npos);
    EXPECT_NE(prompt.find("当时的场合：大家在聊加班"), std::string::npos);
    EXPECT_NE(prompt.find("她的打算：group_say / comfort"), std::string::npos);
    EXPECT_NE(prompt.find("她说的：辛苦了，先吃口热的"), std::string::npos);
    EXPECT_NE(prompt.find("老余: 加班狗抱团取暖"), std::string::npos);
    EXPECT_NE(prompt.find("已有的读法 feedback:"), std::string::npos);
    EXPECT_NE(prompt.find("她接了一句体谅，阿青接着说下去了"), std::string::npos);
    // 她那句之前的现场不在“之后的现场”里
    EXPECT_EQ(prompt.find("今天又加班到十点"), std::string::npos);
    // 在场的人（不含她自己）
    EXPECT_NE(prompt.find("阿青（QQ " + std::to_string(kAqing) + "）"), std::string::npos);
    EXPECT_NE(prompt.find("老余（QQ " + std::to_string(kLaoyu) + "）"), std::string::npos);
    EXPECT_EQ(prompt.find("Klein（QQ"), std::string::npos);
    // 她没参与的群聊：经历现场之后的那句
    EXPECT_NE(prompt.find("她没参与的一段群聊：\n"), std::string::npos);
    EXPECT_NE(prompt.find("阿芒（部署者）: 克莱茵今天状态不错"), std::string::npos);
    // system 只讲机制：新写的认识写成模板、不挂群和人，关于群的事实写进群卡（ADR-035 / ADR-036）
    const std::string &system = harness.systems.front();
    EXPECT_NE(system.find("只输出一个 JSON 对象"), std::string::npos);
    EXPECT_NE(system.find("“当<一类情况>时，我<怎么做>。”"), std::string::npos);
    EXPECT_NE(system.find("\"group_card\":[{\"attribute\""), std::string::npos);
    EXPECT_EQ(system.find("\"kind\":\"habit|group|person\""), std::string::npos) << "不再让她选作用域";
    EXPECT_NE(system.find("\"op\":\"add|modify|retire\",\"kind\":\"habit|style\""), std::string::npos);
    EXPECT_NE(system.find("- 回想时另外做一件事：把现场里群友的话只按“形式”再扫一遍"), std::string::npos);
    EXPECT_NE(system.find("kind 写 style：“当<一类情况>时，我<怎么说>。”"), std::string::npos);
    EXPECT_NE(system.find("evidence 写看到这种形式时离得最近的那次经历的编号。"), std::string::npos);
    EXPECT_NE(system.find("只有一个人这么说的不写；"), std::string::npos);
    EXPECT_NE(system.find("一次回想至多写一条这样的认识（多写的不收），它算在 changes 至多 8 条之内，"
                          "但不要因此少写上面那些“说什么”的认识。"),
              std::string::npos);
    EXPECT_NE(system.find("并用引号“”括起，引号里不超过 7 个字（这不算照抄现场原文）"), std::string::npos);
    EXPECT_NE(system.find("值里提到具体的词或符号时用引号“”括起，而且得是几个人都在用的；"), std::string::npos);
    // 说话形态那一条整条核对：场合是在干什么、什么气氛，不是话题；材料太少就不写。旧的那一条不在
    EXPECT_NE(system.find(
                  "\n- 群卡里专门记这个群的“说话形态”：这个群的人整体怎么说话——一句话大概多长、句尾加不加标点、是不是同一个人常把话拆成几条连着发、客气还是随意、玩笑和尺度开到哪、大家怎么起哄接话。说话形态跟着场合变，所以按场合分开记，一种场合一项，attribute 写成“说话形态（<什么场合>）”。场合指的是大家当时在干什么、是什么气氛（比如平时闲聊、起哄玩梗、认真讨论、商量办事、有人遇到难事），不是聊的话题：话题换了、气氛和说话的样子没变，就还是同一个场合。“这个群的群卡”里已经有的场合，名字照用；这次看到的场合，说话的样子和已有的某一种差不多就归进那一种，确实是另一种样子（比如平时闲聊是短句连发，认真讨论时句子变长、变完整）才起新名字。内容写这个群在这种场合通常怎么说话，照现场里看得见的写，但不是记这一段发生了什么；这一段消息太少、太冷清，看不出大家通常怎么说话时，就不写这一项。已有的内容不给你看，免得照着旧的写；这次现场里没出现的场合不要动，不要输出那一项。值里提到具体的词或符号时用引号“”括起，而且得是几个人都在用的；写的是对这个群的描述，不是她的做法；每项一行、不超过 40 个字。\n"),
              std::string::npos);
    EXPECT_EQ(system.find("说话形态是跟着场合变的，所以按场合分开记"), std::string::npos);
    EXPECT_EQ(system.find("例如平时闲聊、说正事、有人遇到难事；这次现场里看到几种场合就写几种"), std::string::npos);
    EXPECT_EQ(system.find("内容照这次现场重新写（已有的内容不给你看，免得照着旧的写）"), std::string::npos);
    EXPECT_LT(system.find("- 先看“这个群的群卡”里已有的项"), system.find("- 群卡里专门记这个群的“说话形态”："));
}

TEST(ReflectionTest, WritesReadingsAsFeedbackAndChangesIntoLedgerThenAdvancesCursor)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    harness.reply = okOutput(id);

    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(report.ran);
    EXPECT_EQ(report.readings, 1u);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(report.rejected, 0u);
    EXPECT_EQ(report.modelLabel, "fake-reflect");
    EXPECT_FALSE(report.runId.empty());

    // 读法成了那次决策的反馈（source=self_reflection），evidence 带读法、极性、运行号
    const std::vector<affect::FeedbackRecord> feedback = harness.store.feedbackFor(id);
    ASSERT_EQ(feedback.size(), 2u);
    EXPECT_EQ(feedback.back().source, "self_reflection");
    EXPECT_EQ(feedback.back().status, "known");
    EXPECT_DOUBLE_EQ(feedback.back().confidence, 0.8);
    const nlohmann::json evidence = nlohmann::json::parse(feedback.back().evidenceJson);
    EXPECT_EQ(evidence.value("polarity", ""), "good");
    EXPECT_EQ(evidence.value("run_id", ""), report.runId);
    EXPECT_NE(evidence.value("reading", "").find("接住了"), std::string::npos);

    // 认识进了账本：作者回想、强度 0.6、全局习惯、key 由正文哈希生成
    const std::vector<affect::KnowledgeEntry> entries = harness.ledger.query({});
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries.front().kind, "habit");
    EXPECT_EQ(entries.front().scopeGroup, 0u);
    EXPECT_DOUBLE_EQ(entries.front().strength, affect::KnowledgeRules::kReflectionStrength);
    EXPECT_EQ(entries.front().key, affect::reflectionKey(entries.front().text));
    EXPECT_EQ(harness.ledger.authorOf(entries.front().id), "reflection");
    const std::vector<affect::KnowledgeHistoryRow> history = harness.ledger.history(entries.front().id);
    ASSERT_EQ(history.size(), 1u);
    EXPECT_EQ(history.front().runId, report.runId);
    EXPECT_EQ(history.front().origin, "reflection");

    // 游标前移：再跑一次没有经历，不再调模型
    const affect::ReflectionProgress progress = harness.service.progressOf(kGroup);
    EXPECT_EQ(progress.cursor, harness.now - kHour + kMinute);
    EXPECT_EQ(progress.lastRun, harness.now);
    const affect::ReflectionReport again = harness.service.runNow(kGroup, true);
    EXPECT_FALSE(again.ran);
    EXPECT_EQ(again.skipped, "没有待回想的经历");
    EXPECT_EQ(harness.users.size(), 1u);
}

// 一次回想的输出：只写一条说话方式
std::string styleOutput(const std::string &decisionId)
{
    return nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"changes",
         {{{"op", "add"},
           {"kind", "style"},
           {"text", "当群友在玩笑句尾带一个孤立的“（”时，我也在句尾补一个“（”"},
           {"search_text", "括号 句尾 自嘲"},
           {"evidence", {"decision:" + decisionId}}}}}}
        .dump();
}

// 回想能从群友的话里写一条 kind=style 的说话方式（ADR-044）：两个群友、三条消息用过那个标记
TEST(ReflectionTest, ReflectionAddsStyleKnowledgeWithKind)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    harness.say(kAqing, "阿青", "我的厨艺全凭运气（", harness.now - kHour + 4 * kMinute);
    harness.say(kLaoyu, "老余", "又迟到了（", harness.now - kHour + 6 * kMinute);
    harness.say(kAqing, "阿青", "这次真不怪我（", harness.now - kHour + 7 * kMinute);
    harness.reply = styleOutput(id);
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(report.rejected, 0u);
    const std::vector<affect::KnowledgeEntry> entries = harness.ledger.query({});
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries.front().kind, "style");
    EXPECT_EQ(entries.front().scopeGroup, 0U);
    EXPECT_EQ(entries.front().scopeUser, 0U);
    EXPECT_DOUBLE_EQ(entries.front().strength, affect::KnowledgeRules::kReflectionStrength);
}

// 证据到哪一层记到哪一层（ADR-044）：只有一个人每句都这样说，不是群里的说话方式，不收
TEST(ReflectionTest, StyleUsedByOnlyOnePersonIsNotLearned)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    for (int index = 0; index < 5; ++index)
        harness.say(kAqing, "阿青", "第 " + std::to_string(index) + " 句（", harness.now - kHour + (4 + index) * kMinute);
    harness.reply = styleOutput(id);
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);
    EXPECT_EQ(report.written, 0u);
    EXPECT_EQ(report.rejected, 1u);
    EXPECT_TRUE(harness.ledger.query({}).empty());
}

// ADR-044 之前存下的学习积压没有说话人：重发时说话方式核对不了、不收，同一次的其余改动照旧
TEST(ReflectionTest, ReplayedBacklogWithoutSpeakersRejectsStyleButKeepsTheRest)
{
    Harness harness;
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    const std::string id = harness.typicalExperience();
    const nlohmann::json oldContext{{"decision_ids", {id}},
                                    {"material", {"我的厨艺全凭运气（", "又迟到了（", "这次真不怪我（"}},
                                    {"nicknames", {"阿青", "老余"}},
                                    {"present_users", {kAqing, kLaoyu}},
                                    {"experiences", 1},
                                    {"used", nlohmann::json::object()}};
    ASSERT_NE(backlog.store(affect::ReflectionService::kBacklogKind, kGroup, "system", "user", oldContext.dump()), 0);
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    nlohmann::json output = nlohmann::json::parse(styleOutput(id));
    output["changes"].push_back({{"op", "add"},
                                 {"text", "当别人说加班累时，我先接一句体谅"},
                                 {"search_text", "加班 累"},
                                 {"evidence", {"decision:" + id}}});
    harness.reply = output.dump();
    const affect::ReflectionReport replayed = harness.service.replayDue();
    ASSERT_TRUE(replayed.ran) << replayed.skipped;
    EXPECT_EQ(replayed.written, 1u);
    EXPECT_EQ(replayed.rejected, 1u);
    const std::vector<affect::KnowledgeEntry> entries = harness.ledger.query({});
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries.front().kind, "habit");
}

// 说话方式的证据随学习积压一起存下：重发时照样核对
TEST(ReflectionTest, ReplayedBacklogKeepsTheSpeakers)
{
    Harness harness;
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    const std::string id = harness.typicalExperience();
    harness.say(kAqing, "阿青", "我的厨艺全凭运气（", harness.now - kHour + 4 * kMinute);
    harness.say(kLaoyu, "老余", "又迟到了（", harness.now - kHour + 6 * kMinute);
    harness.say(kAqing, "阿青", "这次真不怪我（", harness.now - kHour + 7 * kMinute);
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = styleOutput(id);
    const affect::ReflectionReport replayed = harness.service.replayDue();
    EXPECT_EQ(replayed.written, 1u);
    EXPECT_EQ(replayed.rejected, 0u);
}

// 一次回想至多新增 kMaxStyleAddsPerRun 条说话方式（ADR-044）：多出的丢弃、计入挡掉；habit 照收
TEST(ReflectionTest, StyleAddsBeyondTheBudgetAreDropped)
{
    EXPECT_EQ(affect::ReflectionRules::kMaxStyleAddsPerRun, 1u);
    Harness harness;
    const std::string id = harness.typicalExperience();
    harness.say(kAqing, "阿青", "我的厨艺全凭运气（服了", harness.now - kHour + 4 * kMinute);
    harness.say(kLaoyu, "老余", "又迟到了（服了", harness.now - kHour + 6 * kMinute);
    harness.say(kAqing, "阿青", "这次真不怪我（服了", harness.now - kHour + 7 * kMinute);
    nlohmann::json output = nlohmann::json::parse(styleOutput(id));
    output["changes"].push_back({{"op", "add"},
                                 {"kind", "style"},
                                 {"text", "当群友抱怨倒霉时，我在句尾补一句“服了”"},
                                 {"search_text", "倒霉 服了"},
                                 {"evidence", {"decision:" + id}}});
    output["changes"].push_back({{"op", "add"},
                                 {"text", "当别人说加班累时，我先接一句体谅"},
                                 {"search_text", "加班 累"},
                                 {"evidence", {"decision:" + id}}});
    harness.reply = output.dump();
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);
    EXPECT_EQ(report.written, 2u) << "第一条说话方式与 habit";
    EXPECT_EQ(report.rejected, 1u) << "第二条说话方式超出预算";
    std::size_t styles = 0;
    for (const affect::KnowledgeEntry &entry : harness.ledger.query({}))
        styles += entry.kind == "style" ? 1 : 0;
    EXPECT_EQ(styles, 1u);
}

// 原则二也管群卡的说话形态（ADR-044）：值里用引号括起的词或符号要有多人证据，一个人的口癖进不了；
// 几个人都在用的可以；没有标记的照常写
TEST(ReflectionTest, SpeechShapeQuotedWordsNeedSeveralPeople)
{
    const nlohmann::json card = {{{"attribute", "说话形态（平时闲聊）"}, {"value", "句子短，常带“喵~”收尾"}},
                                 {{"attribute", "说话形态（说正事）"}, {"value", "句子长一点，带句号"}}};
    {
        Harness harness;
        harness.service.setGroupCards(&harness.groupFacts.cards);
        const std::string id = harness.typicalExperience();
        for (int index = 0; index < 5; ++index)
            harness.say(kAqing, "阿青", "第 " + std::to_string(index) + " 句喵~", harness.now - kHour + (4 + index) * kMinute);
        harness.chatter(10);
        harness.reply = nlohmann::json{{"readings", nlohmann::json::array()}, {"group_card", card}}.dump();
        const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
        ASSERT_TRUE(report.ran);
        EXPECT_EQ(report.cardWritten, 1u);
        EXPECT_EQ(report.rejected, 1u);
        EXPECT_EQ(GroupCards::render(harness.groupFacts.cards.load(kGroup)), "说话形态（说正事）：句子长一点，带句号")
            << "一个人的口癖整项不写，也不替它删词改写";
        (void)id;
    }
    {
        Harness harness;
        harness.service.setGroupCards(&harness.groupFacts.cards);
        harness.typicalExperience();
        harness.say(kAqing, "阿青", "好耶喵~", harness.now - kHour + 4 * kMinute);
        harness.say(kLaoyu, "老余", "下班了喵~", harness.now - kHour + 6 * kMinute);
        harness.say(kAqing, "阿青", "吃饭去喵~", harness.now - kHour + 7 * kMinute);
        harness.chatter(10);
        harness.reply = nlohmann::json{{"readings", nlohmann::json::array()}, {"group_card", card}}.dump();
        const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
        EXPECT_EQ(report.cardWritten, 2u);
        EXPECT_EQ(report.rejected, 0u);
    }
    {
        // 值里“例：”之后的标记同样要核对（群卡的值整段都看）：只有一个人说的，整项不写
        Harness harness;
        harness.service.setGroupCards(&harness.groupFacts.cards);
        harness.typicalExperience();
        for (int index = 0; index < 3; ++index)
            harness.say(kAqing, "阿青", "第 " + std::to_string(index) + " 句嗷呜", harness.now - kHour + (4 + index) * kMinute);
        harness.chatter(10);
        harness.reply = nlohmann::json{{"readings", nlohmann::json::array()},
                                       {"group_card",
                                        {{{"attribute", "说话形态（平时闲聊）"}, {"value", "句子短。例：“嗷呜”"}}}}}
                            .dump();
        const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
        EXPECT_EQ(report.cardWritten, 0u);
        EXPECT_EQ(report.rejected, 1u);
        EXPECT_TRUE(harness.groupFacts.cards.load(kGroup).empty());
    }
}

// ADR-044 之前存下的积压没有说话人：数不出群友说了几句、也核对不了标记，说话形态项一律不写；普通事实项照写
TEST(ReflectionTest, ReplayedBacklogWithoutSpeakersSkipsSpeechShape)
{
    Harness harness;
    harness.service.setGroupCards(&harness.groupFacts.cards);
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    const std::string id = harness.typicalExperience();
    const nlohmann::json oldContext{{"decision_ids", {id}},
                                    {"material", {"好耶喵~", "下班了喵~", "吃饭去喵~"}},
                                    {"nicknames", {"阿青", "老余"}},
                                    {"present_users", {kAqing, kLaoyu}},
                                    {"experiences", 1},
                                    {"used", nlohmann::json::object()}};
    ASSERT_NE(backlog.store(affect::ReflectionService::kBacklogKind, kGroup, "system", "user", oldContext.dump()), 0);
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"group_card",
         {{{"attribute", "说话形态（平时闲聊）"}, {"value", "句子短，常带“喵~”收尾"}},
          {{"attribute", "说话形态（说正事）"}, {"value", "句子长一点，带句号"}},
          {{"attribute", "常聊的话题"}, {"value", "加班"}}}}}
                        .dump();
    const affect::ReflectionReport replayed = harness.service.replayDue();
    ASSERT_TRUE(replayed.ran) << replayed.skipped;
    EXPECT_EQ(replayed.cardWritten, 1u);
    EXPECT_EQ(replayed.rejected, 2u);
    EXPECT_EQ(GroupCards::render(harness.groupFacts.cards.load(kGroup)), "常聊的话题：加班");
}

// 证据到哪一层记到哪一层的另一面（ADR-044）：群友的文字消息不足 kMinShapeEvidenceTexts 条时，看不出大家通常
// 怎么说话，这次回想不改写说话形态、已有的值不动；够 10 条就照写。普通事实项与认识不受影响，冻结与否都一样
TEST(ReflectionTest, SpeechShapeNeedsEnoughTextFromTheGroup)
{
    EXPECT_EQ(affect::ReflectionRules::kMinShapeEvidenceTexts, 10u);
    for (const bool frozen : {false, true})
        for (const std::size_t texts : {std::size_t{9}, std::size_t{10}})
        {
            SCOPED_TRACE(std::to_string(texts) + (frozen ? " 条，冻结" : " 条"));
            Harness harness;
            harness.service.setLearningFrozen(frozen);
            harness.service.setGroupCards(&harness.groupFacts.cards);
            ASSERT_TRUE(harness.groupFacts.cards.write(kGroup, "说话形态（平时闲聊）", "短句，句尾不加句号").ok);
            const std::string id = harness.typicalExperience(); // 她那句之后群友有 2 条文字
            harness.chatter(texts - 2);
            nlohmann::json output = nlohmann::json::parse(okOutput(id));
            output["group_card"] = {{{"attribute", "说话形态（平时闲聊）"}, {"value", "消息稀疏，没人接话"}},
                                    {{"attribute", "说话形态（认真讨论）"}, {"value", "句子长一点，带句号"}},
                                    {{"attribute", "常聊的话题"}, {"value", "加班"}}};
            harness.reply = output.dump();
            const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
            ASSERT_TRUE(report.ran);
            EXPECT_EQ(report.readings, 1u);
            EXPECT_EQ(report.written, frozen ? 0u : 1u) << "认识不受门槛影响";
            EXPECT_EQ(report.cardWritten, texts < 10 ? 1u : 3u);
            EXPECT_EQ(report.rejected, texts < 10 ? 2u : 0u) << "没写的说话形态逐项计入挡掉";
            EXPECT_EQ(GroupCards::render(harness.groupFacts.cards.load(kGroup)),
                      texts < 10 ? "常聊的话题：加班\n说话形态（平时闲聊）：短句，句尾不加句号"
                                 : "常聊的话题：加班\n说话形态（平时闲聊）：消息稀疏，没人接话\n"
                                   "说话形态（认真讨论）：句子长一点，带句号");
        }
}

// 数的是群友的文字消息：她自己的话、只有图片表情卡片这类占位的消息不算；同一条被几次经历的现场装进来只算一条
TEST(ReflectionTest, SpeechShapeEvidenceCountsDistinctTextsFromOthers)
{
    for (const bool enough : {false, true})
    {
        SCOPED_TRACE(enough ? "10 条" : "9 条");
        Harness harness;
        harness.service.setGroupCards(&harness.groupFacts.cards);
        harness.typicalExperience();
        harness.speak("那早点睡", harness.now - kHour + 90); // 第二次经历：后面的现场两次都装
        harness.chatter(7);
        const std::vector<std::string> labels{"[图片]", "[image asset_id=gimg_1 source=inbound | 截图：[公告 几行字]",
                                              "[表情 狗头] [表情 face:14]", "[卡片 [小程序]一个视频]", "[语音]",
                                              "[视频]", "[文件 a[1].png]", "[合并转发]", "[非文本消息]", "[@Klein]"};
        for (std::size_t index = 0; index < labels.size(); ++index)
            harness.say(kLaoyu, "老余", labels[index], harness.now - 38 * kMinute + static_cast<std::int64_t>(index));
        if (enough)
            harness.say(kLaoyu, "老余", "看这个 [图片]", harness.now - 37 * kMinute);
        harness.reply = nlohmann::json{
            {"readings", nlohmann::json::array()},
            {"group_card", {{{"attribute", "说话形态（平时闲聊）"}, {"value", "短句，句尾不加句号"}}}}}
                            .dump();
        const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
        ASSERT_TRUE(report.ran);
        EXPECT_EQ(report.experiences, 2u);
        EXPECT_EQ(report.cardWritten, enough ? 1u : 0u);
        EXPECT_EQ(report.rejected, enough ? 0u : 1u);
    }
}

// 一个人的说法不算群的：值里没有引号标记时，10 条文字全出自一个人也不写；两个人合计 10 条就写
TEST(ReflectionTest, SpeechShapeNeedsMoreThanOneSpeaker)
{
    for (const bool several : {false, true})
    {
        SCOPED_TRACE(several ? "两个人" : "一个人");
        Harness harness;
        harness.service.setGroupCards(&harness.groupFacts.cards);
        harness.speak("辛苦了", harness.now - kHour);
        for (int index = 0; index < 9; ++index)
            harness.say(kAqing, "阿青", "第 " + std::to_string(index) + " 句", harness.now - 50 * kMinute + index);
        harness.say(several ? kLaoyu : kAqing, several ? "老余" : "阿青", "最后一句", harness.now - 49 * kMinute);
        harness.say(kLaoyu, "老余", "[图片]", harness.now - 48 * kMinute); // 只发了图的人不算在说
        harness.reply = nlohmann::json{
            {"readings", nlohmann::json::array()},
            {"group_card", {{{"attribute", "说话形态（平时闲聊）"}, {"value", "短句，句尾不加句号"}}}}}
                            .dump();
        const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
        ASSERT_TRUE(report.ran);
        EXPECT_EQ(report.cardWritten, several ? 1u : 0u);
        EXPECT_EQ(report.rejected, several ? 0u : 1u);
    }
}

// 说话人随学习积压一起存下：存下时材料够（两个人、10 条文字），重发时说话形态照常写入
TEST(ReflectionTest, ReplayedBacklogWithEnoughTextWritesSpeechShape)
{
    Harness harness;
    harness.service.setGroupCards(&harness.groupFacts.cards);
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    harness.typicalExperience();
    harness.chatter(8);
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"group_card", {{{"attribute", "说话形态（平时闲聊）"}, {"value", "短句，句尾不加句号"}}}}}
                        .dump();
    const affect::ReflectionReport replayed = harness.service.replayDue();
    ASSERT_TRUE(replayed.ran) << replayed.skipped;
    EXPECT_EQ(replayed.cardWritten, 1u);
    EXPECT_EQ(replayed.rejected, 0u);
    EXPECT_EQ(GroupCards::render(harness.groupFacts.cards.load(kGroup)), "说话形态（平时闲聊）：短句，句尾不加句号");
}

// 两步证据的先后与原因：没有说话人、材料太少、只有一个人在说、标记只有一个人用
TEST(ReflectionTest, SpeechShapeHeardSaysWhy)
{
    std::string reason;
    EXPECT_FALSE(affect::speechShapeHeard("短句", std::nullopt, reason));
    EXPECT_EQ(reason, "不知道材料里的话是谁说的，说话形态核对不了");

    std::vector<affect::KnowledgeUtterance> heard;
    for (int index = 0; index < 9; ++index)
        heard.push_back({"seq:" + std::to_string(index), index % 2 == 0 ? kAqing : kLaoyu, "好耶"});
    heard.push_back(heard.back()); // 同一条
    heard.push_back({"seq:unknown", 0, "好耶"}); // 不知道是谁说的：不计条数
    reason.clear();
    EXPECT_FALSE(affect::speechShapeHeard("常说“好耶”", heard, reason));
    EXPECT_EQ(reason, "材料里群友的文字消息只有 9 条，不足 10 条，看不出大家通常怎么说话");

    heard.push_back({"seq:9", kAqing, "收工喵~"});
    reason.clear();
    EXPECT_TRUE(affect::speechShapeHeard("常说“好耶”", heard, reason)) << reason;
    EXPECT_TRUE(reason.empty());
    EXPECT_FALSE(affect::speechShapeHeard("常带“喵~”收尾", heard, reason));
    EXPECT_NE(reason.find("“喵~”只有一个人说"), std::string::npos);

    for (affect::KnowledgeUtterance &utterance : heard)
        if (utterance.speaker != 0) // 不知道是谁说的那条也不计人
            utterance.speaker = kAqing;
    EXPECT_FALSE(affect::speechShapeHeard("短句", heard, reason));
    EXPECT_EQ(reason, "材料里的文字消息只有 1 个群友在说，不足 2 个，不算这个群的说话形态");
}

TEST(ReflectionTest, DropsInvalidReadingsAndChangesButKeepsTheRest)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    harness.reply = nlohmann::json{
        {"readings",
         {{{"decision_id", "dec_nope"}, {"reading", "不存在的经历"}, {"polarity", "good"}},
          {{"decision_id", id}, {"reading", "极性不对"}, {"polarity", "great"}},
          {{"decision_id", id}, {"reading", "老余说加班狗抱团取暖才是正经事，我"}, {"polarity", "good"}}, // 照抄原文
          {{"decision_id", id}, {"reading", "这次接住了"}, {"polarity", "good"}, {"confidence", 2.0}}}},
        {"changes",
         {{{"op", "add"}, {"kind", "person"}, {"scope_user", kLaoyu}, {"text", "当老余接梗时，我接他的话"},
           {"search_text", "接梗"}},                                                              // 挂人
          {{"op", "add"}, {"text", "别的群的认识"}, {"search_text", "别的群"}},                       // 不是模板
          {{"op", "add"}, {"text", "当阿青说累了时，我先接一句体谅"}, {"search_text", "累 体谅"}},    // 写了在场的人
          {{"op", "add"}, {"text", "当有人说加班累时，我先接一句体谅"}},                             // 没写检索词
          {{"op", "add"}, {"text", "当有人爱接梗时，我接他的话"}, {"search_text", "接梗 玩笑"}}}}} // 合格
        .dump();

    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_EQ(report.readings, 1u);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(report.rejected, 7u);
    const std::vector<affect::FeedbackRecord> feedback = harness.store.feedbackFor(id);
    ASSERT_EQ(feedback.size(), 2u);
    EXPECT_DOUBLE_EQ(feedback.back().confidence, 1.0); // 夹到 0–1
    const std::vector<affect::KnowledgeEntry> entries = harness.ledger.query({});
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries.front().kind, "habit");
    EXPECT_EQ(entries.front().scopeGroup, 0u);
    EXPECT_EQ(entries.front().scopeUser, 0u);
    EXPECT_EQ(entries.front().text, "当有人爱接梗时，我接他的话");
    EXPECT_EQ(entries.front().searchText, "接梗 玩笑");
    // 没写依据的改动按这次的经历算
    const std::vector<affect::KnowledgeHistoryRow> history = harness.ledger.history(entries.front().id);
    ASSERT_EQ(history.size(), 1u);
    const nlohmann::json evidence = nlohmann::json::parse(history.front().evidenceJson);
    ASSERT_TRUE(evidence.contains("ids"));
    EXPECT_EQ(evidence["ids"].size(), 1u);
    EXPECT_EQ(evidence["ids"][0], "decision:" + id);
    EXPECT_EQ(evidence.value("model", ""), "fake-reflect");
}

TEST(ReflectionTest, TeachingIsNotTouchedByReflection)
{
    Harness harness;
    const std::int64_t taught = harness.teach("当有人聊政治时，我不接话");
    const std::string id = harness.typicalExperience();
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"changes",
         {{{"op", "withdraw"}, {"id", taught}, {"evidence", {"decision:" + id}}},
          {{"op", "modify"}, {"id", taught}, {"text", "当有人聊政治时，我也聊"}, {"evidence", {"decision:" + id}}}}}}
        .dump();
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_EQ(report.written, 0u);
    EXPECT_EQ(report.rejected, 2u);
    const std::optional<affect::KnowledgeEntry> entry = harness.ledger.find(taught);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->status, "active");
    EXPECT_EQ(entry->text, "当有人聊政治时，我不接话");
}

// 纠错闭环（S4，ADR-040）：经历带着当时用着的认识；回想给出检验，代码按步长改强度并记历史
TEST(ReflectionTest, ChecksMoveStrengthByFixedStepsAndLeaveHistory)
{
    Harness harness;
    const std::int64_t habit = harness.learn("当别人说加班累时，我先接一句体谅");
    const std::int64_t other = harness.learn("当有人晒吃的时，我夸一句");
    const std::int64_t taught = harness.teach("当有人聊政治时，我不接话");
    // 第一次：判定器读到；第二次：表达时拿到（连同一条教导）
    const std::string first = harness.speakUsing("辛苦了", harness.now - 2 * kHour, {habit}, {});
    const std::string second = harness.speakUsing("先歇会儿", harness.now - kHour, {}, {habit, taught});
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"checks",
         {{{"id", habit}, {"decision_id", first}, {"result", "held"}},
          {{"id", habit}, {"decision_id", first}, {"result", "held"}},   // 重复：只算一次
          {{"id", habit}, {"decision_id", second}, {"result", "failed"}},
          {{"id", other}, {"decision_id", first}, {"result", "held"}},   // 那次没用着：不收
          {{"id", taught}, {"decision_id", second}, {"result", "failed"}}, // 教导的不检验：账本挡
          {{"id", habit}, {"decision_id", second}, {"result", "n/a"}}}},  // 已经算过；n/a 本来也不记
        {"changes", nlohmann::json::array()}}
        .dump();

    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);
    const std::string &prompt = harness.users.front();
    EXPECT_NE(prompt.find("经历 decision:" + first), std::string::npos);
    EXPECT_NE(prompt.find("  当时用着的认识：#" + std::to_string(habit) + "\n"), std::string::npos);
    EXPECT_NE(prompt.find("  当时用着的认识：#" + std::to_string(habit) + " #" + std::to_string(taught) + "\n"),
              std::string::npos);
    EXPECT_EQ(prompt.find("成立 "), std::string::npos) << "还没检验过的不写次数";
    EXPECT_EQ(prompt.find("要处理的认识"), std::string::npos);
    EXPECT_NE(harness.systems.front().find("\"checks\":[{\"id\":0"), std::string::npos);
    EXPECT_NE(harness.systems.front().find("\"op\":\"add|modify|retire\""), std::string::npos);

    EXPECT_EQ(report.checked, 2u);
    EXPECT_EQ(report.written, 0u);
    EXPECT_EQ(report.rejected, 2u) << "没用着的一条 + 教导的一条";
    EXPECT_NEAR(harness.ledger.find(habit)->strength, 0.5, 1e-9) << "0.6 + 0.1 − 0.2";
    EXPECT_DOUBLE_EQ(harness.ledger.find(other)->strength, affect::KnowledgeRules::kReflectionStrength);
    EXPECT_DOUBLE_EQ(harness.ledger.find(taught)->strength, 1.0);
    const std::vector<affect::KnowledgeHistoryRow> history = harness.ledger.history(habit);
    ASSERT_EQ(history.size(), 3u);
    EXPECT_EQ(history[0].change, "contradict");
    EXPECT_NE(history[0].evidenceJson.find("decision:" + second), std::string::npos);
    EXPECT_EQ(history[1].change, "confirm");
    EXPECT_NE(history[1].evidenceJson.find("decision:" + first), std::string::npos);
    EXPECT_EQ(history[0].runId, report.runId);

    // 下一次回想：认识带着检验记录
    harness.now += kHour;
    harness.speakUsing("慢慢来", harness.now - 30 * kMinute, {habit}, {});
    harness.reply = "{\"readings\":[]}";
    ASSERT_TRUE(harness.service.runNow(kGroup, true).ran);
    EXPECT_NE(harness.users.back().find("#" + std::to_string(habit) + "｜到处都算｜成立 1 次、不成立 1 次：当别人说加班累时"),
              std::string::npos);
}

// 多次不成立的认识单独列出来要她处理；怎么处理由她定（这里是放下），放下后记 retired、不再列出
TEST(ReflectionTest, RepeatedlyFailedKnowledgeIsListedForReviewAndSheCanRetireIt)
{
    Harness harness;
    const std::int64_t habit = harness.learn("当别人说加班累时，我讲个笑话");
    const std::string first = harness.speakUsing("讲个笑话", harness.now - 2 * kHour, {habit}, {});
    const std::string second = harness.speakUsing("再讲一个", harness.now - kHour, {habit}, {});
    harness.reply = nlohmann::json{{"checks",
                                    {{{"id", habit}, {"decision_id", first}, {"result", "failed"}},
                                     {{"id", habit}, {"decision_id", second}, {"result", "failed"}}}}}
                        .dump();
    EXPECT_EQ(harness.service.runNow(kGroup, true).checked, 2u);
    EXPECT_NEAR(harness.ledger.find(habit)->strength, 0.2, 1e-9);
    EXPECT_EQ(harness.ledger.find(habit)->status, "active") << "不成立不自动改状态";

    harness.now += kHour;
    const std::string third = harness.speakUsing("嗯", harness.now - 30 * kMinute, {}, {});
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"changes", {{{"op", "retire"}, {"id", habit}, {"evidence", {"decision:" + first}}, {"why", "两次都冷场"}}}}}
        .dump();
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_NE(harness.users.back().find("要处理的认识（已经多次不成立；这一次在 changes 里收窄、改写或放下）：#" +
                                        std::to_string(habit) + "\n"),
              std::string::npos);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(harness.ledger.find(habit)->status, "retired");
    EXPECT_EQ(harness.ledger.history(habit).front().change, "retire");
    EXPECT_TRUE(harness.ledger.recallPool(kGroup).empty()) << "放下的不再取用";

    harness.now += kHour;
    harness.speakUsing("好", harness.now - 30 * kMinute, {habit}, {});
    harness.reply = "{\"readings\":[]}";
    ASSERT_TRUE(harness.service.runNow(kGroup, true).ran);
    EXPECT_EQ(harness.users.back().find("要处理的认识"), std::string::npos);
    EXPECT_EQ(harness.users.back().find("当时用着的认识"), std::string::npos) << "已经放下的列不出正文，不再摆出来";
    (void)third;
}

// 同一次回想里既检验不成立、又改写：先记检验，改写是最后的状态
TEST(ReflectionTest, AFailedCheckAndARewriteInOneRunEndWithTheRewrite)
{
    Harness harness;
    const std::int64_t habit = harness.learn("当别人说加班累时，我讲个笑话");
    const std::string id = harness.speakUsing("讲个笑话", harness.now - kHour, {habit}, {});
    harness.reply = nlohmann::json{
        {"checks", {{{"id", habit}, {"decision_id", id}, {"result", "failed"}}}},
        {"changes",
         {{{"op", "modify"},
           {"id", habit},
           {"text", "当熟人说加班累且气氛轻松时，我讲个笑话"},
           {"evidence", {"decision:" + id}}}}}}
        .dump();
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_EQ(report.checked, 1u);
    EXPECT_EQ(report.written, 1u);
    const std::vector<affect::KnowledgeHistoryRow> history = harness.ledger.history(habit);
    ASSERT_EQ(history.size(), 3u);
    EXPECT_EQ(history[0].change, "modify");
    EXPECT_EQ(history[1].change, "contradict");
    EXPECT_EQ(harness.ledger.find(habit)->text, "当熟人说加班累且气氛轻松时，我讲个笑话");
    // 改写不把强度抬回初始值：刚记下的那次不成立还算数（ADR-042）
    EXPECT_NEAR(harness.ledger.find(habit)->strength,
                affect::KnowledgeRules::kReflectionStrength - affect::KnowledgeRules::kContradictStep, 1e-9);
}

// 沉默的代价：她没开口的经历，标出之后 20 分钟里有几条消息是冲着她来的；只标事实
TEST(ReflectionTest, SilentExperiencesCarryWhetherSheWasCalledAfterwards)
{
    Harness harness;
    const auto called = [&harness](const std::string &text, std::int64_t at, bool mentions, const std::string &replyTo)
    {
        GroupMessageRecord record;
        record.groupId = kGroup;
        record.userId = kAqing;
        record.nickname = "阿青";
        record.text = text;
        record.timestamp = at;
        record.mentionsBot = mentions;
        record.replyToMessageId = replyTo;
        harness.groups.append(record);
    };
    GroupMessageRecord earlier; // 她更早说过的一句，带消息号：之后有人引用它
    earlier.groupId = kGroup;
    earlier.userId = kBot;
    earlier.nickname = "Klein";
    earlier.text = "早";
    earlier.timestamp = harness.now - 4 * kHour;
    earlier.isSelf = true;
    earlier.messageId = "m_self";
    harness.groups.append(earlier);

    const std::string ignored = harness.speakUsing("", harness.now - 3 * kHour, {}, {}, "skipped");
    called("Klein 你怎么看", harness.now - 3 * kHour + kMinute, true, "");
    called("刚才那句什么意思", harness.now - 3 * kHour + 2 * kMinute, false, "m_self");
    called("随便聊聊", harness.now - 3 * kHour + 3 * kMinute, false, "");
    const std::string quiet = harness.speakUsing("", harness.now - 2 * kHour, {}, {}, "skipped");
    called("Klein 在吗", harness.now - 2 * kHour + 25 * kMinute, true, ""); // 窗口之外
    const std::string spoke = harness.speakUsing("在", harness.now - kHour, {}, {});
    called("Klein 好", harness.now - kHour + kMinute, true, "");
    harness.reply = "{\"readings\":[]}";

    ASSERT_TRUE(harness.service.runNow(kGroup, true).ran);
    const std::string &prompt = harness.users.front();
    const std::size_t a = prompt.find("经历 decision:" + ignored);
    const std::size_t b = prompt.find("经历 decision:" + quiet);
    const std::size_t c = prompt.find("经历 decision:" + spoke);
    ASSERT_TRUE(a != std::string::npos && b != std::string::npos && c != std::string::npos);
    EXPECT_NE(prompt.substr(a, b - a).find("之后 20 分钟里：有 2 条消息 @ 她、提到她的名字或引用她的话"), std::string::npos);
    EXPECT_NE(prompt.substr(b, c - b).find("之后 20 分钟里：没有人 @ 她、提到她的名字或引用她的话"), std::string::npos);
    EXPECT_EQ(prompt.substr(c).find("之后 20 分钟里"), std::string::npos) << "开了口的经历不标";
}

// 现场滚出缓冲之后：缓冲不空、但最早一条已经晚于这次经历，窗口其实不在了——不能写“没有人找她”
TEST(ReflectionTest, SilentExperienceWhoseWindowRolledOutIsNotCountedAsUncalled)
{
    Harness harness;
    const std::string quiet = harness.speakUsing("", harness.now - 3 * kHour, {}, {}, "skipped");
    harness.say(kAqing, "阿青", "晚上吃什么", harness.now - 10 * kMinute); // 缓冲里只剩很久之后的这一条
    harness.reply = "{\"readings\":[]}";

    ASSERT_TRUE(harness.service.runNow(kGroup, true).ran);
    const std::string &prompt = harness.users.front();
    ASSERT_NE(prompt.find("经历 decision:" + quiet), std::string::npos);
    EXPECT_EQ(prompt.find("之后 20 分钟里"), std::string::npos) << "数不了的不标，免得把缺失读成没人找她";
}

// ---------- 评测期冻结（ADR-042）：回想照常跑、照常写读法与群卡，账本不动 ----------

TEST(ReflectionTest, FrozenLearningKeepsReadingsAndGroupCardButLeavesTheLedgerAlone)
{
    EXPECT_TRUE(affect::ReflectionRules::kLearningFrozen) << "评测期内默认冻结；恢复自学时连同 ADR-042 一起改";
    Harness harness;
    harness.service.setLearningFrozen(true);
    harness.service.setGroupCards(&harness.groupFacts.cards);
    const std::int64_t habit = harness.learn("当别人说加班累时，我先接一句体谅");
    const std::int64_t other = harness.learn("当有人晒吃的时，我夸一句");
    harness.say(kAqing, "阿青", "今天又加班到十点", harness.now - kHour);
    const std::string id = harness.speakUsing("辛苦了，先吃口热的", harness.now - kHour + kMinute, {habit}, {});
    harness.say(kLaoyu, "老余", "加班狗抱团取暖才是正经事", harness.now - kHour + 2 * kMinute);
    harness.chatter(9);
    const std::size_t entriesBefore = harness.ledger.query({}).size();
    const std::size_t historyBefore = harness.ledger.history(habit).size();
    const std::size_t feedbackBefore = harness.store.feedbackFor(id).size();

    harness.reply = nlohmann::json{
        {"readings",
         {{{"decision_id", id}, {"reading", "我接了句体谅，有人接着聊"}, {"polarity", "good"}, {"confidence", 0.8}}}},
        {"checks", {{{"id", habit}, {"decision_id", id}, {"result", "failed"}}}},
        {"changes",
         {{{"op", "add"}, {"text", "当有人抱怨天气时，我顺着说一句"}, {"search_text", "天气"}, {"evidence", {"decision:" + id}}},
          {{"op", "add"}, {"kind", "style"}, {"text", "当群友句尾带“（”时，我也带一个“（”"},
           {"search_text", "括号"}, {"evidence", {"decision:" + id}}},
          {{"op", "modify"}, {"id", habit}, {"text", "当熟人说加班累时，我先接一句体谅"}, {"evidence", {"decision:" + id}}},
          {{"op", "retire"}, {"id", other}, {"evidence", {"decision:" + id}}}}},
        {"group_card",
         {{{"attribute", "常聊的话题"}, {"value", "加班"}},
          {{"attribute", "说话形态（平时闲聊）"}, {"value", "短句，句尾不加句号"}}}}}
        .dump();
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);

    // 提示词一个字不改：照旧让她检验、照旧摆出她的认识
    EXPECT_NE(harness.users.front().find("当时用着的认识"), std::string::npos);
    // 读法与群卡照常
    EXPECT_EQ(report.readings, 1u);
    EXPECT_EQ(harness.store.feedbackFor(id).size(), feedbackBefore + 1);
    // 冻结不管群卡：说话形态照常写；说话方式（style）的 add 与其余增改一起丢弃
    EXPECT_EQ(report.cardWritten, 2u);
    EXPECT_EQ(GroupCards::render(harness.groupFacts.cards.load(kGroup)),
              "常聊的话题：加班\n说话形态（平时闲聊）：短句，句尾不加句号");
    // 账本：条目数、正文、状态、强度、历史行数都没变
    EXPECT_EQ(report.checked, 0u);
    EXPECT_EQ(report.written, 0u);
    EXPECT_EQ(report.frozenChecks, 1u);
    EXPECT_EQ(report.frozenChanges, 4u);
    EXPECT_EQ(report.rejected, 0u) << "丢弃的不算挡掉";
    EXPECT_EQ(harness.ledger.query({}).size(), entriesBefore);
    EXPECT_EQ(harness.ledger.find(habit)->text, "当别人说加班累时，我先接一句体谅");
    EXPECT_DOUBLE_EQ(harness.ledger.find(habit)->strength, affect::KnowledgeRules::kReflectionStrength);
    EXPECT_EQ(harness.ledger.history(habit).size(), historyBefore);
    EXPECT_EQ(harness.ledger.find(other)->status, "active");
    // 游标照常前移：这几次经历算看过了
    EXPECT_FALSE(harness.service.runNow(kGroup, true).ran);
}

// 学习积压里重发的旧请求同样不落账本
TEST(ReflectionTest, FrozenLearningAlsoCoversReplayedBacklog)
{
    Harness harness;
    harness.service.setLearningFrozen(true);
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    const std::int64_t habit = harness.learn("当别人说加班累时，我先接一句体谅");
    const std::string id = harness.speakUsing("辛苦了", harness.now - kHour, {habit}, {});
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);

    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"checks", {{{"id", habit}, {"decision_id", id}, {"result", "failed"}}}},
        {"changes", {{{"op", "retire"}, {"id", habit}, {"evidence", {"decision:" + id}}}}}}
        .dump();
    const affect::ReflectionReport replayed = harness.service.replayDue();
    ASSERT_TRUE(replayed.ran);
    EXPECT_EQ(replayed.frozenChecks, 1u);
    EXPECT_EQ(replayed.frozenChanges, 1u);
    EXPECT_EQ(harness.ledger.find(habit)->status, "active");
    EXPECT_DOUBLE_EQ(harness.ledger.find(habit)->strength, affect::KnowledgeRules::kReflectionStrength);
    EXPECT_EQ(harness.ledger.history(habit).size(), 1u);
}

// 学习积压里原样重发的那一次，检验照样只能针对当时用着的认识（上下文随请求一起存下）
TEST(ReflectionTest, ReplayedBacklogKeepsWhichKnowledgeWasInUse)
{
    Harness harness;
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    const std::int64_t habit = harness.learn("当别人说加班累时，我先接一句体谅");
    const std::int64_t other = harness.learn("当有人晒吃的时，我夸一句");
    const std::string id = harness.speakUsing("辛苦了", harness.now - kHour, {habit}, {});
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);

    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = nlohmann::json{{"checks",
                                    {{{"id", habit}, {"decision_id", id}, {"result", "held"}},
                                     {{"id", other}, {"decision_id", id}, {"result", "held"}}}}}
                        .dump();
    const affect::ReflectionReport replayed = harness.service.replayDue();
    EXPECT_EQ(replayed.checked, 1u);
    EXPECT_EQ(replayed.rejected, 1u);
    EXPECT_NEAR(harness.ledger.find(habit)->strength, 0.7, 1e-9);
}

// ---------- 整理（S5，ADR-041）----------

// 先出方案：把做法类的条目（全局的与挂在某个群上的 habit）连同检验记录交给她，她给出合并、改写与放下；
// 方案只存着，账本不动。部署者看过、隔了一轮之后才能执行；执行完还能把这一次整理撤回
TEST(ConsolidationTest, ProposesFirstAndAppliesOnlyAfterTheDeployerHasSeenIt)
{
    Harness harness;
    const std::string path = harness.directory.path() + "/conversation.db";
    const std::int64_t a = seedLegacyKnowledge(path, "habit", kGroup, 0, "a", "我在群里发长段分析时多半没人接", harness.now, 0.8);
    const std::int64_t b = seedLegacyKnowledge(path, "habit", 0, 0, "b", "抛出的分析多数没人接，说完放着就行", harness.now);
    const std::int64_t c = seedLegacyKnowledge(path, "habit", kGroup, 0, "c", "退场时留不留话结果都一样", harness.now);
    const std::int64_t d = seedLegacyKnowledge(path, "habit", 0, 0, "d", "这条说不清是什么做法", harness.now);
    const std::int64_t fact = seedLegacyKnowledge(path, "group", kGroup, 0, "f", "这个群主要是闲聊", harness.now);
    const std::int64_t person = seedLegacyKnowledge(path, "person", kGroup, kAqing, "p", "阿青说话直", harness.now);
    const std::int64_t taught = harness.teach("当有人聊政治时，我不接话");
    const std::int64_t fine = harness.learn("当别人说加班累时，我先接一句体谅");
    const std::int64_t style =
        harness.learnStyle("当群友在玩笑句尾带一个孤立的“（”时，我也在句尾补一个“（”");
    harness.speak("在", harness.now - 2 * kMinute);              // 这个群有过决策：整理会看它的缓冲里有谁
    harness.say(kAqing, "阿青", "在吗", harness.now - kMinute); // 群缓冲里出现过的昵称：合并出的正文里不许写

    harness.reply = nlohmann::json{
        {"merges",
         {{{"from", {a, b}}, {"text", "当我想发长段分析时，我先说短的一句"}, {"search_text", "长段 分析 没人接"}, {"why", "说的是一件事"}},
          {{"from", {c}}, {"text", "当我要离场时，我安静走开"}, {"search_text", "离场 退场"}},
          {{"from", {fact}}, {"text", "当群里在闲聊时，我也闲聊"}, {"search_text", "闲聊"}},          // 关于群的：不动
          {{"from", {fine}}, {"text", "当阿青说加班累时，我先接一句体谅"}, {"search_text", "加班"}}}}, // 写了在场的人
        {"retires", {{{"id", d}, {"why", "说不清"}}, {{"id", taught}}}}} // 教导的放不下
        .dump();

    EXPECT_EQ(harness.service.showProposal(1).state, affect::ProposalView::State::None);
    const affect::ConsolidationReport proposed = harness.service.proposeNow();
    ASSERT_TRUE(proposed.ran) << proposed.skipped;
    EXPECT_EQ(harness.purposes, (std::vector<std::string>{"整理"}));
    EXPECT_EQ(harness.resolvedFor, (std::vector<std::uint64_t>{0})) << "整理不属于哪个群";
    EXPECT_EQ(proposed.entries, 5u) << "a b c d 与 fine；关于群、人的、教导的和说话方式不在待整理的里面";
    EXPECT_EQ(proposed.merged, 2u);
    EXPECT_EQ(proposed.retired, 4u) << "a b c 并入新的，d 放下";
    EXPECT_EQ(proposed.rejected, 3u);
    // 账本一条都没动
    for (const std::int64_t id : {a, b, c, d, fine})
        EXPECT_EQ(harness.ledger.find(id)->status, "active");
    EXPECT_EQ(harness.ledger.recallPool(kGroup).size(), 9u);
    EXPECT_EQ(harness.ledger.find(style)->status, "active");

    // prompt：待整理的带编号、范围与检验记录；教导的单列、只供对照；关于群和人的不出现
    const std::string &prompt = harness.users.back();
    EXPECT_NE(prompt.find("#" + std::to_string(a) + "｜只在某个群：我在群里发长段分析时多半没人接"), std::string::npos);
    EXPECT_NE(prompt.find("#" + std::to_string(b) + "｜到处都算：抛出的分析多数没人接"), std::string::npos);
    EXPECT_NE(prompt.find("#" + std::to_string(taught) + "：当有人聊政治时，我不接话"), std::string::npos);
    EXPECT_EQ(prompt.find("这个群主要是闲聊"), std::string::npos);
    EXPECT_EQ(prompt.find("阿青说话直"), std::string::npos);
    EXPECT_EQ(prompt.find("当群友在玩笑句尾带一个孤立的“（”时"), std::string::npos)
        << "说话方式不进整理";
    EXPECT_NE(harness.systems.back().find("\"merges\":[{\"from\":[0]"), std::string::npos);

    // 没给部署者看过：不能执行
    EXPECT_EQ(harness.service.applyProposal(7).skipped, "方案还没给部署者看过");
    // 给他看：原样的方案（编号、原文、新的正文），由代码排版
    const affect::ProposalView view = harness.service.showProposal(7);
    ASSERT_EQ(view.state, affect::ProposalView::State::Ready);
    EXPECT_NE(view.text.find("共 3 处（合并 1、改写 1、放下 1）"), std::string::npos);
    EXPECT_NE(view.text.find("合并 #" + std::to_string(a) + " #" + std::to_string(b) + " → 当我想发长段分析时，我先说短的一句"),
              std::string::npos);
    EXPECT_NE(view.text.find("#" + std::to_string(a) + "：我在群里发长段分析时多半没人接"), std::string::npos);
    EXPECT_NE(view.text.find("改写 #" + std::to_string(c) + " → 当我要离场时，我安静走开"), std::string::npos);
    EXPECT_NE(view.text.find("放下 #" + std::to_string(d) + "：这条说不清是什么做法（说不清）"), std::string::npos);
    EXPECT_EQ(view.text.find("闲聊"), std::string::npos) << "没收的不在方案里";
    // 同一轮里看完就执行：不行，要等部署者回话
    EXPECT_EQ(harness.service.applyProposal(7).skipped, "方案是这一轮才给部署者看的");
    EXPECT_EQ(harness.service.applyProposal(0).skipped, "方案是这一轮才给部署者看的") << "认不出是哪一轮也不执行";
    EXPECT_EQ(harness.ledger.find(a)->status, "active");

    // 下一轮：执行
    harness.now += kMinute;
    const affect::ConsolidationReport applied = harness.service.applyProposal(8);
    EXPECT_TRUE(applied.skipped.empty()) << applied.skipped;
    EXPECT_EQ(applied.merged, 2u);
    EXPECT_EQ(applied.retired, 4u);
    EXPECT_EQ(applied.rejected, 0u);
    EXPECT_FALSE(applied.runId.empty());
    std::vector<std::string> active;
    for (const affect::RecalledKnowledge &item : harness.ledger.recallPool(kGroup))
        active.push_back(item.entry.text);
    std::sort(active.begin(), active.end());
    std::vector<std::string> expected{"当我想发长段分析时，我先说短的一句", "当我要离场时，我安静走开", "这个群主要是闲聊",
                                      "阿青说话直", "当有人聊政治时，我不接话", "当别人说加班累时，我先接一句体谅",
                                      "当群友在玩笑句尾带一个孤立的“（”时，我也在句尾补一个“（”"};
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(active, expected);
    for (const std::int64_t id : {a, b, c, d})
        EXPECT_EQ(harness.ledger.find(id)->status, "retired");
    EXPECT_EQ(harness.ledger.history(a).front().runId, applied.runId);
    // 方案用掉了
    EXPECT_EQ(harness.service.applyProposal(9).skipped, "没有整理方案");
    EXPECT_EQ(harness.service.showProposal(9).state, affect::ProposalView::State::None);

    // 撤回上一次整理：只动那一次碰过的条目；只能撤一次
    const std::int64_t later = harness.learn("当有人问好时，我回一句");
    const affect::ConsolidationUndo undone = harness.service.undoLastConsolidation();
    EXPECT_TRUE(undone.found);
    EXPECT_EQ(undone.changed, 6u) << "四条旧的回来，两条新的撤回";
    for (const std::int64_t id : {a, b, c, d})
        EXPECT_EQ(harness.ledger.find(id)->status, "active");
    EXPECT_EQ(harness.ledger.find(later)->status, "active");
    EXPECT_FALSE(harness.service.undoLastConsolidation().found) << "已经撤过了";
    (void)person;
}

// 出了方案之后账本变了（她在回想里放下了其中一条）：执行时那一处不收，其余照常
// 评测期冻结（ADR-042）：出方案、看方案照常，执行一律不做；方案留着，解冻后还能执行
TEST(ConsolidationTest, FrozenLearningShowsTheProposalButDoesNotApplyIt)
{
    Harness harness;
    harness.service.setLearningFrozen(true);
    const std::string path = harness.directory.path() + "/conversation.db";
    const std::int64_t a = seedLegacyKnowledge(path, "habit", kGroup, 0, "a", "我在群里发长段分析时多半没人接", harness.now, 0.8);
    const std::int64_t b = seedLegacyKnowledge(path, "habit", 0, 0, "b", "抛出的分析多数没人接，说完放着就行", harness.now);
    harness.reply = nlohmann::json{
        {"merges", {{{"from", {a, b}}, {"text", "当我想发长段分析时，我先说短的一句"}, {"search_text", "长段 分析"}}}},
        {"retires", nlohmann::json::array()}}
        .dump();
    ASSERT_TRUE(harness.service.proposeNow().ran);
    ASSERT_EQ(harness.service.showProposal(7).state, affect::ProposalView::State::Ready);
    const std::size_t historyBefore = harness.ledger.history(a).size();

    const affect::ConsolidationReport frozen = harness.service.applyProposal(8);
    EXPECT_EQ(frozen.skipped, "评测期内不执行整理");
    EXPECT_TRUE(frozen.runId.empty());
    EXPECT_EQ(harness.ledger.find(a)->status, "active");
    EXPECT_EQ(harness.ledger.find(b)->status, "active");
    EXPECT_EQ(harness.ledger.history(a).size(), historyBefore);
    EXPECT_EQ(harness.service.showProposal(9).state, affect::ProposalView::State::Ready) << "方案原样留着";

    harness.service.setLearningFrozen(false);
    EXPECT_TRUE(harness.service.applyProposal(10).skipped.empty());
    EXPECT_NE(harness.ledger.find(a)->status, "active");
}

TEST(ConsolidationTest, StaleItemsAreDroppedAtApplyAndProposalsCanBeDiscardedOrExpire)
{
    Harness harness;
    const std::int64_t a = harness.learn("当别人说加班累时，我先接一句体谅");
    const std::int64_t b = harness.learn("当有人喊累时，我先体谅一句");
    const std::int64_t c = harness.learn("当有人晒吃的时，我夸一句");
    const std::string reply = nlohmann::json{
        {"merges", {{{"from", {a, b}}, {"text", "当有人喊累时，我先接一句体谅"}, {"search_text", "累 加班 体谅"}}}},
        {"retires", {{{"id", c}, {"why", "用不上"}}}}}
        .dump();
    harness.reply = reply;
    ASSERT_TRUE(harness.service.proposeNow().skipped.empty());
    ASSERT_EQ(harness.service.showProposal(1).state, affect::ProposalView::State::Ready);
    // 作废：账本不动，方案没了
    EXPECT_TRUE(harness.service.discardProposal());
    EXPECT_FALSE(harness.service.discardProposal());
    EXPECT_EQ(harness.service.applyProposal(2).skipped, "没有整理方案");

    // 再出一份；其间 b 被放下了
    ASSERT_TRUE(harness.service.proposeNow().skipped.empty());
    ASSERT_EQ(harness.service.showProposal(3).state, affect::ProposalView::State::Ready);
    affect::KnowledgeChange retire;
    retire.op = "retire";
    retire.targetId = b;
    retire.evidence = {"decision:seed"};
    affect::KnowledgeRunContext context;
    context.origin = "reflection";
    context.groupId = kGroup;
    context.evidenceExists = [](const std::string &) { return true; };
    ASSERT_EQ(harness.ledger.apply({retire}, context).written.size(), 1u);
    const affect::ConsolidationReport applied = harness.service.applyProposal(4);
    EXPECT_EQ(applied.merged, 0u);
    EXPECT_EQ(applied.retired, 1u) << "c 照常放下";
    EXPECT_EQ(applied.rejected, 1u) << "合并里有一条已经不在用了";
    EXPECT_EQ(harness.ledger.find(a)->status, "active");
    EXPECT_EQ(harness.ledger.find(c)->status, "retired");

    // 放了一天的方案作废：账本可能早就变了
    harness.reply = nlohmann::json{{"retires", {{{"id", a}}}}}.dump();
    ASSERT_TRUE(harness.service.proposeNow().skipped.empty());
    ASSERT_EQ(harness.service.showProposal(5).state, affect::ProposalView::State::Ready);
    harness.now += 25 * kHour;
    EXPECT_EQ(harness.service.applyProposal(6).skipped, "没有整理方案");
    EXPECT_EQ(harness.ledger.find(a)->status, "active");
}

TEST(ConsolidationTest, NothingToTidyOrModelSilenceLeavesNoProposal)
{
    Harness harness;
    EXPECT_EQ(harness.service.proposeNow().skipped, "没有可整理的条目");
    EXPECT_TRUE(harness.users.empty()) << "没有条目时不调模型";

    const std::int64_t habit = harness.learn("当别人说加班累时，我先接一句体谅");
    harness.reply.clear();
    const affect::ConsolidationReport silent = harness.service.proposeNow();
    EXPECT_TRUE(silent.ran);
    EXPECT_EQ(silent.skipped, "模型没有返回");
    const affect::ProposalView failed = harness.service.showProposal(1);
    EXPECT_EQ(failed.state, affect::ProposalView::State::Failed);
    EXPECT_EQ(failed.text, "模型没有返回");
    harness.reply = "好的，我整理过了";
    EXPECT_EQ(harness.service.proposeNow().skipped, "输出不可用");
    harness.reply = "{\"merges\":[],\"retires\":[]}";
    EXPECT_EQ(harness.service.proposeNow().skipped, "没有要动的") << "她看过觉得不用动：不留方案";
    EXPECT_EQ(harness.service.applyProposal(2).skipped, "没有整理方案");
    EXPECT_EQ(harness.ledger.history(habit).size(), 1u);

    harness.affect.set(AffectOptions{false, "judge", false, ""});
    EXPECT_EQ(harness.service.proposeNow().skipped, "affect 关着");
}

TEST(ConsolidationTest, ToolWalksProposeShowApplyUndoOnlyInManagerPrivate)
{
    Harness harness;
    ConsolidateAction action(harness.affect);
    EXPECT_FALSE(action.available()); // 未 bind
    action.bind(&harness.service);
    EXPECT_TRUE(action.available());
    EXPECT_TRUE(action.managerPrivateOnly());
    EXPECT_TRUE(action.descriptor().requires_admin);
    EXPECT_EQ(action.descriptor().name, "tidy_guidance");

    ActionContext context;
    context.user_id = kManager;
    context.user_message_id = 10;
    const auto run = [&action, &context](const char *step)
    { return action.execute(nlohmann::json{{"step", step}}, context); };
    EXPECT_EQ(action.execute(nlohmann::json::object(), context).content, "整理眼下用不了，这次没安排。")
        << "工作线程没起；不填 step 就是出方案";
    EXPECT_EQ(run("show").content, "现在没有整理方案。");
    EXPECT_EQ(run("apply").content, "现在没有整理方案，没有执行。");
    EXPECT_EQ(run("discard").content, "现在没有整理方案。");
    EXPECT_EQ(run("undo").content, "没有可以撤回的整理。");
    EXPECT_EQ(run("别的").content, "step 只能是 propose / show / apply / discard / undo。");

    const std::int64_t a = harness.learn("当别人说加班累时，我先接一句体谅");
    const std::int64_t b = harness.learn("当有人喊累时，我先体谅一句");
    harness.reply = nlohmann::json{
        {"merges", {{{"from", {a, b}}, {"text", "当有人喊累时，我先接一句体谅"}, {"search_text", "累 加班 体谅"}}}}}
        .dump();
    harness.service.start();
    const ActionResult scheduled = run("propose");
    EXPECT_NE(scheduled.content.find("安排了一次整理"), std::string::npos);
    EXPECT_FALSE(scheduled.terminal);
    for (int waited = 0; waited < 200 && harness.service.showProposal(0).state != affect::ProposalView::State::Ready; ++waited)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    harness.service.shutdown();
    EXPECT_EQ(harness.ledger.find(a)->status, "active") << "出方案不动账本";

    // 看方案：原样发给部署者（terminal），不经她转述
    context.user_message_id = 11;
    const ActionResult shown = run("show");
    EXPECT_TRUE(shown.terminal);
    EXPECT_NE(shown.content.find("合并 #" + std::to_string(a) + " #" + std::to_string(b)), std::string::npos);
    EXPECT_NE(shown.content.find("还没有执行"), std::string::npos);
    // 同一轮里接着执行：挡下
    const ActionResult early = run("apply");
    EXPECT_EQ(early.content, "方案是这一轮才给部署者看的，要等他看过、回了话才能执行。这次没有执行。");
    EXPECT_FALSE(early.terminal);
    EXPECT_EQ(harness.ledger.find(a)->status, "active");
    // 下一轮：执行
    context.user_message_id = 12;
    EXPECT_EQ(run("apply").content, "执行了：合并或改写出 1 条，放下旧的 2 条，没收 0 处。");
    EXPECT_EQ(harness.ledger.find(a)->status, "retired");
    EXPECT_EQ(harness.ledger.find(b)->status, "retired");
    // 撤回
    context.user_message_id = 13;
    EXPECT_EQ(run("undo").content, "上一次整理撤回了，3 条恢复成整理之前的样子。");
    EXPECT_EQ(harness.ledger.find(a)->status, "active");
    EXPECT_EQ(run("undo").content, "没有可以撤回的整理。");

    harness.affect.set(AffectOptions{false, "judge", false, ""});
    EXPECT_FALSE(action.available());
    EXPECT_EQ(run("show").content, "功能未开启");
}

TEST(ConsolidationParseTest, ReadsMergesAndRetiresAndDropsTheExcess)
{
    std::string error;
    const std::optional<affect::ConsolidationOutput> parsed = affect::parseConsolidation(
        "```json\n{\"merges\":[{\"from\":[3,\"15\"],\"text\":\"当甲时，我做甲\",\"search_text\":\"甲\",\"why\":\"w\"}],"
        "\"retires\":[{\"id\":7,\"why\":\"x\"},{\"id\":0}]}\n```",
        error);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->merges.size(), 1u);
    EXPECT_EQ(parsed->merges.front().from, (std::vector<std::int64_t>{3, 15}));
    EXPECT_EQ(parsed->merges.front().text, "当甲时，我做甲");
    EXPECT_EQ(parsed->merges.front().searchText, "甲");
    ASSERT_EQ(parsed->retires.size(), 1u) << "编号不对的丢掉";
    EXPECT_EQ(parsed->retires.front().id, 7);

    EXPECT_FALSE(affect::parseConsolidation("整理好了", error).has_value());
    EXPECT_FALSE(affect::parseConsolidation("{\"foo\":1}", error).has_value());
    EXPECT_EQ(error, "no_fields");
    EXPECT_TRUE(affect::parseConsolidation("{\"merges\":[]}", error).has_value()) << "什么都不用动也是合法的回答";

    nlohmann::json many = {{"merges", nlohmann::json::array()}, {"retires", nlohmann::json::array()}};
    for (int index = 1; index <= 200; ++index)
    {
        many["merges"].push_back({{"from", {index}}, {"text", "t"}});
        many["retires"].push_back({{"id", index}});
    }
    const std::optional<affect::ConsolidationOutput> capped = affect::parseConsolidation(many.dump(), error);
    ASSERT_TRUE(capped.has_value());
    EXPECT_EQ(capped->merges.size(), affect::ConsolidationRules::kMaxMerges);
    EXPECT_EQ(capped->retires.size(), affect::ConsolidationRules::kMaxRetires);
}

// 群卡（ADR-036）：回想时看这个群现在的群卡，关于群的事实写进群卡——同一项新的值取代旧的；
// 形状护栏（数字、长度、项数）在群卡里，回想这边多挡照抄现场与写了在场的人
TEST(ReflectionTest, GroupCardIsShownAndWrittenThroughTheSameGuards)
{
    Harness harness;
    harness.service.setGroupCards(&harness.groupFacts.cards);
    ASSERT_TRUE(harness.groupFacts.cards.write(kGroup, "常玩的游戏", "原神").ok);
    const std::string id = harness.typicalExperience();
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"changes", nlohmann::json::array()},
        {"group_card",
         {{{"attribute", "常玩的游戏"}, {"value", "崩坏：星穹铁道"}},             // 取代原神
          {{"attribute", "常聊的话题"}, {"value", "加班"}},                       // 新的一项
          {{"attribute", "阿青的口头禅"}, {"value", "热的都凉了"}},              // 写了在场的人
          {{"attribute", "名言"}, {"value", "加班狗抱团取暖才是正经事"}},         // 照抄现场
          {{"attribute", "群号"}, {"value", std::to_string(kGroup)}}}}}          // 第 5 项：超过一次 4 项，丢弃
        .dump();

    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);
    EXPECT_EQ(report.cardWritten, 2u);
    EXPECT_EQ(report.rejected, 2u);
    EXPECT_EQ(GroupCards::render(harness.groupFacts.cards.load(kGroup)),
              "常玩的游戏：崩坏：星穹铁道\n常聊的话题：加班");

    // 她看到的是回想之前的群卡
    ASSERT_EQ(harness.users.size(), 1u);
    EXPECT_NE(harness.users.front().find("这个群的群卡（关于这个群的事实；说同一件事沿用已有的项）：\n常玩的游戏：原神\n"),
              std::string::npos);
    (void)id;
}

// 说话形态（ADR-044）：回想里只给名字、不给旧值（观察和更新分开）；值为空的不收（观察不到 ≠ 否定）；
// 其余群卡项照旧连值一起给
TEST(ReflectionTest, SpeechShapeItemsShowOnlyTheirNamesAndEmptyValuesAreIgnored)
{
    Harness harness;
    harness.service.setGroupCards(&harness.groupFacts.cards);
    ASSERT_TRUE(harness.groupFacts.cards.write(kGroup, "常玩的游戏", "原神").ok);
    ASSERT_TRUE(harness.groupFacts.cards.write(kGroup, "说话形态（平时闲聊）", "短句，句尾不加句号").ok);
    harness.typicalExperience();
    harness.chatter(8);
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"group_card",
         {{{"attribute", "说话形态（平时闲聊）"}, {"value", ""}},
          {{"attribute", "说话形态（有人遇到难事）"}, {"value", "先安慰，句子放慢，带句号"}}}}}
        .dump();
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);
    ASSERT_EQ(harness.users.size(), 1u);
    const std::string &prompt = harness.users.front();
    EXPECT_NE(prompt.find("常玩的游戏：原神\n"), std::string::npos);
    EXPECT_NE(prompt.find("说话形态（平时闲聊）：（已记过；照这次现场重新写）\n"), std::string::npos);
    EXPECT_EQ(prompt.find("短句，句尾不加句号"), std::string::npos) << "旧值不给她看";
    EXPECT_EQ(report.cardWritten, 1u);
    EXPECT_EQ(report.rejected, 0u) << "忽略的不算挡掉";
    EXPECT_EQ(GroupCards::render(harness.groupFacts.cards.load(kGroup)),
              "常玩的游戏：原神\n说话形态（平时闲聊）：短句，句尾不加句号\n说话形态（有人遇到难事）：先安慰，句子放慢，带句号");
}

// 没接群卡：模型给了 group_card 也不写，不算挡掉；读法与认识照常
TEST(ReflectionTest, GroupCardIsIgnoredWhenNotWired)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    nlohmann::json output = nlohmann::json::parse(okOutput(id));
    output["group_card"] = {{{"attribute", "常玩的游戏"}, {"value", "原神"}}};
    harness.reply = output.dump();
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(report.cardWritten, 0u);
    EXPECT_EQ(report.rejected, 0u);
    EXPECT_TRUE(harness.groupFacts.cards.load(kGroup).empty());

    // 接了群卡但长期记忆关着：同样不写、不算挡掉
    Harness off;
    off.groupFacts.on = false;
    off.service.setGroupCards(&off.groupFacts.cards);
    const std::string offId = off.typicalExperience();
    nlohmann::json offOutput = nlohmann::json::parse(okOutput(offId));
    offOutput["group_card"] = {{{"attribute", "常玩的游戏"}, {"value", "原神"}}};
    off.reply = offOutput.dump();
    const affect::ReflectionReport offReport = off.service.runNow(kGroup, true);
    EXPECT_EQ(offReport.cardWritten, 0u);
    EXPECT_EQ(offReport.rejected, 0u);
    off.groupFacts.on = true;
    EXPECT_TRUE(off.groupFacts.cards.load(kGroup).empty());
}

TEST(ReflectionTest, ModelSilenceLeavesCursorAloneAndGarbageAdvancesIt)
{
    Harness harness;
    harness.typicalExperience();
    harness.reply.clear();
    const affect::ReflectionReport silent = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(silent.ran);
    EXPECT_EQ(silent.skipped, "模型没有返回");
    // 游标只落到 24 小时地板，经历还在；自动回想退避 30 分钟，手动照常
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor,
              harness.now - affect::ReflectionRules::kLookbackSeconds);
    EXPECT_EQ(harness.service.progressOf(kGroup).retryAfter,
              harness.now + affect::ReflectionRules::kRetrySeconds);
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty()) << "退避中不自动试";
    // 退避过了，但只有一次经历、才等了一个多小时：按积压调度，还不到期；等满 6 小时到期
    EXPECT_TRUE(harness.service.dueGroups(harness.now + affect::ReflectionRules::kRetrySeconds).empty());
    EXPECT_TRUE(
        harness.service.dueGroups(harness.now - kHour + kMinute + affect::ReflectionRules::kMaxWaitSeconds - 1)
            .empty());
    EXPECT_EQ(harness.service.dueGroups(harness.now - kHour + kMinute + affect::ReflectionRules::kMaxWaitSeconds),
              std::vector<std::uint64_t>{kGroup});
    EXPECT_EQ(harness.service.requestNow(kGroup).scheduled, 1u) << "手动不受退避限制";

    harness.reply = "这不是 JSON";
    const affect::ReflectionReport garbage = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(garbage.ran);
    EXPECT_TRUE(garbage.skipped.empty());
    EXPECT_EQ(garbage.readings, 0u);
    EXPECT_EQ(garbage.written, 0u);
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, harness.now - kHour + kMinute);
    EXPECT_EQ(harness.store.feedbackFor(harness.store.recentDecisions(1).front().decisionId).size(), 1u);
}

// 沉默也是经历（2026-11-21 部署者定规：她的每个动作都该回想）；影子期标出判定器的打算没有生效
TEST(ReflectionTest, SilenceAndLeavingAreExperiencesToo)
{
    Harness harness;
    const std::string silent = harness.speak("", harness.now - kHour, "大家在聊加班", "skipped");
    harness.say(kAqing, "阿青", "没人理我吗", harness.now - kHour + kMinute);
    harness.reply = okOutput(silent);
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(report.ran);
    EXPECT_EQ(report.experiences, 1u);
    ASSERT_EQ(harness.users.size(), 1u);
    EXPECT_NE(harness.users.front().find("她的打算：group_say / comfort"), std::string::npos);
    EXPECT_NE(harness.users.front().find("她做的：没开口"), std::string::npos);
    EXPECT_EQ(harness.users.front().find("她说的："), std::string::npos);
    EXPECT_NE(harness.users.front().find("阿青: 没人理我吗"), std::string::npos);
    EXPECT_EQ(report.readings, 1u);
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, harness.now - kHour);
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty());

    // 影子期：执行记录的 deviation 是 shadow，prompt 里标出“没有生效”
    const std::string shadow = harness.speak("基线说的", harness.now - 30 * kMinute, "大家在聊加班");
    affect::ExecutionRecord deviated;
    deviated.executionId = affect::DecisionRecorder::newExecutionId();
    deviated.decisionId = shadow;
    deviated.createdAt = harness.now - 30 * kMinute;
    deviated.status = "sent";
    deviated.actualText = "基线说的";
    deviated.deviationReason = "shadow";
    EXPECT_TRUE(harness.recorder.recordExecution(deviated));
    harness.reply = okOutput(shadow);
    EXPECT_TRUE(harness.service.runNow(kGroup, true).ran);
    ASSERT_EQ(harness.users.size(), 2u);
    EXPECT_NE(harness.users.back().find("（影子期，这个打算没有生效）"), std::string::npos);
    EXPECT_NE(harness.users.back().find("她说的：基线说的"), std::string::npos);
}

namespace
{
// 一次没开口的决策，执行记录带着给定的偏差；返回决策 id
std::string silentTurn(Harness &harness, std::int64_t at, const std::string &deviation)
{
    affect::DecisionRecord decision;
    decision.source = "at_reply";
    decision.groupId = kGroup;
    decision.createdAt = at;
    decision.plan.action = "reply";
    const std::string id = harness.recorder.recordDecision(decision);
    affect::ExecutionRecord execution;
    execution.executionId = affect::DecisionRecorder::newExecutionId();
    execution.decisionId = id;
    execution.createdAt = at;
    execution.status = "skipped";
    execution.deviationReason = deviation;
    EXPECT_TRUE(harness.recorder.recordExecution(execution));
    return id;
}
} // namespace

// 程序出错那一次她没有机会开口，不是她选择了沉默（#61）：不当成经历，影子期也一样
TEST(ReflectionTest, ProgramErrorsAreNotExperiences)
{
    Harness harness;
    silentTurn(harness, harness.now - 3 * kHour, "program_error");
    silentTurn(harness, harness.now - 2 * kHour, "shadow;program_error");
    EXPECT_EQ(harness.service.runNow(kGroup, true).skipped, "没有待回想的经历");
    EXPECT_TRUE(harness.users.empty());

    // 她自己的沉默、模型自己写出系统标记被拦下、旧记录里的写法，照旧是经历
    silentTurn(harness, harness.now - kHour, "");
    silentTurn(harness, harness.now - 50 * kMinute, "shadow");
    const std::string last = silentTurn(harness, harness.now - 40 * kMinute, "reply_check:system_text");
    harness.reply = okOutput(last);
    EXPECT_EQ(harness.service.runNow(kGroup, true).experiences, 3u);
}

// 模型服务坏了一阵子留下很多条出错记录：排在它们后面的经历照样找得到
TEST(ReflectionTest, ManyProgramErrorsDoNotHideLaterExperiences)
{
    Harness harness;
    for (int index = 0; index < 130; ++index)
        silentTurn(harness, harness.now - 5 * kHour + index, "program_error");
    const std::string spoken = harness.speak("那早点睡", harness.now - kHour);
    harness.reply = okOutput(spoken);
    EXPECT_EQ(harness.service.runNow(kGroup, true).experiences, 1u);
}

// 按积压调度（2026-11-29，ADR-033）：攒够一批经历，或最早一次待回想的经历已等满 6 小时，才到期
TEST(ReflectionTest, AutomaticScheduleWaitsForABatchOrSixHours)
{
    Harness harness;
    // 说完才 10 分钟：后续窗口没关，不到期
    const std::string fresh = harness.speak("刚说的", harness.now - 10 * kMinute);
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty());
    // 窗口关了，但只有一次、才等了半小时：不到期
    harness.now += 20 * kMinute;
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty());
    // 这次经历等满 6 小时：到期
    harness.now = harness.now - 30 * kMinute + affect::ReflectionRules::kMaxWaitSeconds;
    EXPECT_EQ(harness.service.dueGroups(harness.now), std::vector<std::uint64_t>{kGroup});
    harness.reply = okOutput(fresh);
    EXPECT_TRUE(harness.service.runNow(kGroup, false).ran);
    EXPECT_TRUE(harness.service.dueGroups(harness.now + kHour).empty()) << "刚回想过，没有新经历";
}

// 攒够一批就跑，不等 6 小时；两次之间至少隔 30 分钟
TEST(ReflectionTest, AFullBatchTriggersEarlyButNotTooOften)
{
    Harness harness;
    const std::size_t batch = affect::ReflectionRules::kExperiencesPerRun;
    for (std::size_t index = 0; index + 1 < batch; ++index)
        harness.speak("第 " + std::to_string(index) + " 句", harness.now - kHour + static_cast<std::int64_t>(index));
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty()) << "差一次才够一批";
    harness.speak("凑满一批", harness.now - kHour + kMinute);
    EXPECT_EQ(harness.service.dueGroups(harness.now), std::vector<std::uint64_t>{kGroup});
    harness.reply = nlohmann::json{{"readings", nlohmann::json::array()}, {"changes", nlohmann::json::array()}}.dump();
    EXPECT_TRUE(harness.service.runNow(kGroup, false).ran);

    // 紧接着又攒满一批：离上次不到 30 分钟，不到期；满 30 分钟到期
    for (std::size_t index = 0; index < batch; ++index)
        harness.speak("又一句 " + std::to_string(index), harness.now - 25 * kMinute);
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty());
    EXPECT_TRUE(harness.service.dueGroups(harness.now + affect::ReflectionRules::kMinGapSeconds - 1).empty());
    EXPECT_EQ(harness.service.dueGroups(harness.now + affect::ReflectionRules::kMinGapSeconds),
              std::vector<std::uint64_t>{kGroup});
}

// 没有当日次数上限：一天里经历多就多跑（2026-11-29 前每天至多 4 次，零点计数清零后积压的群连跑）
TEST(ReflectionTest, NoDailyCapOnAutomaticRuns)
{
    Harness harness;
    harness.reply = nlohmann::json{{"readings", nlohmann::json::array()}, {"changes", nlohmann::json::array()}}.dump();
    for (int run = 0; run < 6; ++run)
    {
        harness.now += affect::ReflectionRules::kMinGapSeconds;
        for (std::size_t index = 0; index < affect::ReflectionRules::kExperiencesPerRun; ++index)
            harness.speak("第 " + std::to_string(run) + " 批", harness.now - 21 * kMinute);
        ASSERT_EQ(harness.service.dueGroups(harness.now), std::vector<std::uint64_t>{kGroup}) << "第 " << run << " 次";
        EXPECT_TRUE(harness.service.runNow(kGroup, false).ran);
    }
    const nlohmann::json raw =
        nlohmann::json::parse(harness.ledger.readMeta("affect.reflection." + std::to_string(kGroup)));
    EXPECT_FALSE(raw.contains("runs_today")) << "当日计数不再写";
    EXPECT_FALSE(raw.contains("day"));
}

// 超过 24 小时还没回想的经历作废（原料只留 24 小时）：游标推过它们并存下来，只记一次
TEST(ReflectionTest, ExperiencesPastTheFloorExpireOnceAndThePushIsSaved)
{
    Harness harness;
    harness.speak("快过期的", harness.now - 23 * kHour);
    EXPECT_EQ(harness.service.dueGroups(harness.now), std::vector<std::uint64_t>{kGroup}) << "等满 6 小时了";
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, 0) << "还没过期，不动游标";

    // 两小时后它过了 24 小时：作废，游标存到地板；没有别的经历，不到期
    harness.now += 2 * kHour;
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty());
    const std::int64_t floor = harness.now - affect::ReflectionRules::kLookbackSeconds;
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, floor);
    // 之后地板继续前移，但没有新作废的：不再写进度
    EXPECT_TRUE(harness.service.dueGroups(harness.now + kHour).empty());
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, floor);
}

// 游标地板：24 小时前的决策没有现场可看，不回想、不从头翻旧账（2026-11-22 真机：第一次回想拿了 10 月底的决策）
TEST(ReflectionTest, CursorNeverLooksBackMoreThanADay)
{
    Harness harness;
    harness.speak("上个月说的", harness.now - 3 * 24 * kHour);
    harness.speak("前天说的", harness.now - 2 * 24 * kHour);
    const std::string recent = harness.speak("今天说的", harness.now - kHour);
    harness.reply = okOutput(recent);
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(report.ran);
    EXPECT_EQ(report.experiences, 1u);
    ASSERT_EQ(harness.users.size(), 1u);
    EXPECT_EQ(harness.users.front().find("上个月说的"), std::string::npos);
    EXPECT_EQ(harness.users.front().find("前天说的"), std::string::npos);
    EXPECT_NE(harness.users.front().find("今天说的"), std::string::npos);
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, harness.now - kHour);
}

// 按顺序换模型（ADR-037）：首选没成、改用下一个回答时，报告与认识的依据里记的是实际回答的模型
TEST(ReflectionTest, RecordsTheModelThatActuallyAnswered)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    harness.reply = okOutput(id);
    harness.answeredBy = "fake-fallback";

    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    ASSERT_TRUE(report.ran);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(report.modelLabel, "fake-fallback");
    const std::vector<affect::KnowledgeEntry> entries = harness.ledger.query({});
    ASSERT_EQ(entries.size(), 1u);
    const std::vector<affect::KnowledgeHistoryRow> history = harness.ledger.history(entries.front().id);
    ASSERT_EQ(history.size(), 1u);
    EXPECT_EQ(nlohmann::json::parse(history.front().evidenceJson).value("model", ""), "fake-fallback");
}

// 学习积压（ADR-037）：换过的模型都没成时，这次发给模型的请求原样存进积压，游标照常前移；之后重发的就是
// 存下的那一份（群聊缓冲后来怎么变都不影响），读法与认识照常写
TEST(ReflectionTest, FailureStoresTheRequestVerbatimAndReplayAppliesIt)
{
    Harness harness;
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    const std::string id = harness.typicalExperience();
    harness.reply.clear();

    const affect::ReflectionReport failed = harness.service.runNow(kGroup, false);
    EXPECT_EQ(failed.skipped, "模型没有返回");
    ASSERT_NE(failed.backlogId, 0);
    const std::vector<LearningBacklogEntry> stored = backlog.list(affect::ReflectionService::kBacklogKind).value();
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_EQ(stored.front().owner, kGroup);
    EXPECT_EQ(stored.front().systemPrompt, harness.systems.back());
    EXPECT_EQ(stored.front().userPrompt, harness.users.back());
    // 游标照常前移：这次的经历归积压管，等满 6 小时也不会再自动回想它
    EXPECT_TRUE(harness.service.dueGroups(harness.now + affect::ReflectionRules::kMaxWaitSeconds).empty());
    EXPECT_EQ(harness.service.replayDue().skipped, "没有到点的积压");

    // 群聊缓冲后来变了也不影响：重发的是存下的那一份
    harness.say(kAqing, "阿青", "这句是后来说的", harness.now + kMinute);
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = okOutput(id);
    const affect::ReflectionReport replayed = harness.service.replayDue();
    EXPECT_TRUE(replayed.skipped.empty());
    EXPECT_EQ(replayed.backlogId, failed.backlogId);
    EXPECT_EQ(harness.users.back(), stored.front().userPrompt);
    EXPECT_EQ(replayed.experiences, 1u);
    EXPECT_EQ(replayed.readings, 1u);
    EXPECT_EQ(replayed.written, 1u);
    EXPECT_TRUE(backlog.list(affect::ReflectionService::kBacklogKind).value().empty());
}

// 学习积压（ADR-037）：重试 3 次都没成就等模型恢复；一次学习调用成功（这里是这个群一次新的回想）就马上补
TEST(ReflectionTest, BacklogWaitsForRecoveryAfterThreeRetries)
{
    Harness harness;
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    const std::string first = harness.typicalExperience();
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);

    for (int retry = 1; retry <= LearningBacklogRules::kMaxRetries; ++retry)
    {
        harness.now += LearningBacklogRules::kRetryIntervalSeconds;
        EXPECT_EQ(harness.service.replayDue().skipped, "模型没有返回") << "第 " << retry << " 次重试";
    }
    harness.now += 2 * kHour;
    EXPECT_EQ(harness.service.replayDue().skipped, "没有到点的积压") << "重试用完，等模型恢复";
    ASSERT_EQ(backlog.list(affect::ReflectionService::kBacklogKind).value().size(), 1u);

    // 模型恢复：这个群一次新的回想成功了
    const std::string fresh = harness.typicalExperience();
    harness.reply = okOutput(fresh);
    const affect::ReflectionReport live = harness.service.runNow(kGroup, false);
    ASSERT_TRUE(live.skipped.empty());
    EXPECT_EQ(live.experiences, 1u) << "存进积压的那次不再从群聊缓冲里重看";

    harness.reply = okOutput(first);
    const affect::ReflectionReport replayed = harness.service.replayDue();
    EXPECT_TRUE(replayed.skipped.empty());
    EXPECT_EQ(replayed.readings, 1u);
    EXPECT_TRUE(backlog.list(affect::ReflectionService::kBacklogKind).value().empty());
}

// 群卡跨群项名（S3c，ADR-038）：回想时在这个群的群卡后面列出别的群用过的项名，说的是同一类事就用这个名字
TEST(ReflectionTest, GroupCardSectionOffersNamesOtherGroupsUse)
{
    Harness harness;
    harness.service.setGroupCards(&harness.groupFacts.cards);
    ASSERT_TRUE(harness.groupFacts.cards.write(kGroup + 1, "常玩的游戏", "原神").ok);
    // 别的群的说话形态不列（ADR-044）：场合名不跨群统一；这个群没有说话形态时提示里一点都不出现
    ASSERT_TRUE(harness.groupFacts.cards.write(kGroup + 1, "说话形态（平时闲聊）", "短句").ok);
    const std::string id = harness.typicalExperience();
    harness.reply = okOutput(id);
    ASSERT_TRUE(harness.service.runNow(kGroup, true).ran);
    ASSERT_EQ(harness.users.size(), 1u);
    EXPECT_NE(harness.users.front().find("这个群的群卡（关于这个群的事实；说同一件事沿用已有的项）：\n（还没有）\n"
                                         "别的群的群卡用过的项名（说的是同一类事就用这个名字）：常玩的游戏\n"),
              std::string::npos)
        << harness.users.front();
    EXPECT_EQ(harness.users.front().find("说话形态"), std::string::npos);
}

TEST(ReflectionTest, AffectOffOrNoWorkerDoesNothing)
{
    Harness harness;
    harness.typicalExperience();
    harness.affect.set(AffectOptions{false, "judge", false, ""});
    EXPECT_EQ(harness.service.runNow(kGroup, true).skipped, "affect 关着");
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty());
    EXPECT_EQ(harness.service.requestNow(0).scheduled, 0u);
    EXPECT_TRUE(harness.service.requestNow(0).unavailable);
    harness.affect.set(AffectOptions{true, "judge", false, ""});
    harness.workerAvailable = false;
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_EQ(report.skipped, "模型未接入");
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, 0) << "没跑就不写进度";
}

TEST(ReflectionTest, ManualRequestRunsOnTheWorkerThread)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    harness.reply = okOutput(id);
    harness.service.start();
    harness.now += affect::ReflectionRules::kMaxWaitSeconds; // 经历等满 6 小时：自动到期
    harness.service.pump(harness.now);                       // 入队一次
    const affect::ReflectionRequest again = harness.service.requestNow(kGroup); // 已排队或正在回想，不重复
    EXPECT_EQ(again.scheduled, 0u);
    EXPECT_EQ(again.running + again.waiting, 1u);
    for (int tries = 0; tries < 200 && harness.ledger.query({}).empty(); ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(harness.ledger.query({}).size(), 1u);
    harness.service.shutdown();
    const affect::ReflectionRequest stopped = harness.service.requestNow(kGroup); // 停了以后不再入队
    EXPECT_EQ(stopped.scheduled, 0u);
    EXPECT_TRUE(stopped.unavailable);
    EXPECT_EQ(harness.users.size(), 1u);
}

// 工作线程上的任务抛异常（非标准异常以前接不住）：线程不退出，“正在进行”的标记照常清掉，之后还能再排、再跑。
// 三种任务各一项：回想、整理、补学习积压。抛的是 int，因为模型调用处自己接住了 std::exception
TEST(ReflectionTest, ThrowingReflectionKeepsTheWorkerAndCanBeRequestedAgain)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    harness.reply = okOutput(id);
    std::atomic<int> calls{0};
    harness.duringCall = [&calls]
    {
        if (++calls == 1)
            throw 42;
    };
    harness.service.start();
    ASSERT_EQ(harness.service.requestNow(kGroup).scheduled, 1u);
    // 标记清掉之后才能再排上一次
    bool again = false;
    for (int tries = 0; tries < 200 && !again; ++tries)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        again = harness.service.requestNow(kGroup).scheduled == 1u;
    }
    ASSERT_TRUE(again);
    for (int tries = 0; tries < 200 && harness.ledger.query({}).empty(); ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    harness.service.shutdown();
    EXPECT_EQ(harness.ledger.query({}).size(), 1u);
    EXPECT_EQ(calls.load(), 2);
}

TEST(ConsolidationTest, ThrowingProposalKeepsTheWorkerAndCanBeRequestedAgain)
{
    Harness harness;
    const std::int64_t a = harness.learn("当别人说加班累时，我先接一句体谅");
    const std::int64_t b = harness.learn("当有人喊累时，我先体谅一句");
    harness.reply = nlohmann::json{
        {"merges", {{{"from", {a, b}}, {"text", "当有人喊累时，我先接一句体谅"}, {"search_text", "累 加班 体谅"}}}}}
        .dump();
    std::atomic<int> calls{0};
    harness.duringCall = [&calls]
    {
        if (++calls == 1)
            throw 42;
    };
    harness.service.start();
    ASSERT_TRUE(harness.service.requestConsolidation().scheduled);
    bool again = false;
    for (int tries = 0; tries < 200 && !again; ++tries)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        again = harness.service.requestConsolidation().scheduled;
    }
    ASSERT_TRUE(again);
    for (int tries = 0; tries < 200 && harness.service.showProposal(0).state != affect::ProposalView::State::Ready; ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(harness.service.showProposal(0).state, affect::ProposalView::State::Ready);
    harness.service.shutdown();
    EXPECT_EQ(calls.load(), 2);
}

TEST(ReflectionTest, ThrowingReplayKeepsTheWorkerAndIsScheduledAgain)
{
    Harness harness;
    LearningBacklog backlog(harness.directory.path() + "/backlog.db", [&harness] { return harness.now; });
    harness.service.setBacklog(&backlog);
    const std::string id = harness.typicalExperience();
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = okOutput(id);
    std::atomic<int> calls{0};
    harness.duringCall = [&calls]
    {
        if (++calls == 1)
            throw 42;
    };
    harness.service.start();
    // pump 内部 60 秒节流：每次往后推一分钟；补积压的标记没清掉就排不上第二次
    std::int64_t at = harness.now;
    for (int tries = 0; tries < 200 && !backlog.list(affect::ReflectionService::kBacklogKind).value().empty(); ++tries)
    {
        harness.service.pump(at);
        at += kMinute;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    harness.service.shutdown();
    EXPECT_TRUE(backlog.list(affect::ReflectionService::kBacklogKind).value().empty());
    EXPECT_EQ(calls.load(), 2);
}

TEST(ReflectionTest, ReflectNowToolSchedulesOnlyInManagerPrivateAndReportsCount)
{
    Harness harness;
    ReflectAction action(harness.affect);
    EXPECT_FALSE(action.available()); // 未 bind
    action.bind(&harness.service);
    EXPECT_TRUE(action.available());
    EXPECT_TRUE(action.managerPrivateOnly());
    EXPECT_TRUE(action.descriptor().requires_admin);
    EXPECT_EQ(action.descriptor().name, "reflect_now");

    ActionContext context;
    context.user_id = kManager;
    ActionResult nothing = action.execute(nlohmann::json::object(), context);
    EXPECT_NE(nothing.content.find("没有待回想的经历"), std::string::npos);
    EXPECT_FALSE(nothing.terminal);

    harness.typicalExperience();
    ActionResult scheduled = action.execute(nlohmann::json{{"group", kGroup}}, context);
    EXPECT_NE(scheduled.content.find("安排了 1 个群"), std::string::npos);

    harness.affect.set(AffectOptions{false, "judge", false, ""});
    EXPECT_FALSE(action.available());
    EXPECT_EQ(action.execute(nlohmann::json::object(), context).content, "功能未开启");
}

// 手动与自动同一判据：只有 24 小时前旧决策的群不排队，工具如实回“没有待回想的经历”
TEST(ReflectionTest, ManualRequestIgnoresDecisionsOlderThanTheFloorLikeTheSchedule)
{
    Harness harness;
    harness.speak("前天说的", harness.now - 2 * 24 * kHour);
    EXPECT_TRUE(harness.service.dueGroups(harness.now).empty());
    const affect::ReflectionRequest request = harness.service.requestNow(kGroup);
    EXPECT_EQ(request.scheduled, 0u);
    EXPECT_EQ(request.running + request.waiting, 0u);
    EXPECT_FALSE(request.unavailable);
    EXPECT_EQ(harness.service.requestNow(0).scheduled, 0u);

    ReflectAction action(harness.affect);
    action.bind(&harness.service);
    ActionContext context;
    context.user_id = kManager;
    const ActionResult one = action.execute(nlohmann::json{{"group", kGroup}}, context);
    EXPECT_EQ(one.content.find("安排了"), std::string::npos) << one.content;
    EXPECT_NE(one.content.find("没有待回想的经历"), std::string::npos) << one.content;
    EXPECT_EQ(one.content.find("说过话"), std::string::npos) << "沉默也算经历，文案不再说“没说过话”";
    const ActionResult all = action.execute(nlohmann::json::object(), context);
    EXPECT_EQ(all.content, "眼下没有待回想的经历。");
    EXPECT_EQ(harness.service.runNow(kGroup, true).skipped, "没有待回想的经历");
}

// 已排队 / 正在回想的群再请求：不重复入队，工具如实说是哪一种，不说“没有待回想的经历”
TEST(ReflectionTest, ReflectNowReportsQueuedAndRunningHonestly)
{
    Harness harness;
    const std::string id = harness.typicalExperience();
    harness.reply = okOutput(id);
    ReflectAction action(harness.affect);
    action.bind(&harness.service);
    ActionContext context;
    context.user_id = kManager;

    // 服务还没起：第一次排上，第二次是“已排上”
    EXPECT_NE(action.execute(nlohmann::json{{"group", kGroup}}, context).content.find("安排了 1 个群"),
              std::string::npos);
    const ActionResult queued = action.execute(nlohmann::json{{"group", kGroup}}, context);
    EXPECT_NE(queued.content.find("已经排上了"), std::string::npos) << queued.content;
    EXPECT_EQ(queued.content.find("没有待回想"), std::string::npos) << queued.content;
    EXPECT_EQ(harness.service.requestNow(kGroup).waiting, 1u);
    const ActionResult everyQueued = action.execute(nlohmann::json::object(), context);
    EXPECT_NE(everyQueued.content.find("没有新安排的群"), std::string::npos) << everyQueued.content;
    EXPECT_NE(everyQueued.content.find("另有 1 个群已经在回想或排着队"), std::string::npos) << everyQueued.content;

    // 起服务：模型调用挂住，期间再请求是“正在回想”
    std::atomic<bool> inCall{false};
    std::atomic<bool> release{false};
    harness.duringCall = [&]
    {
        inCall = true;
        while (!release)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    };
    harness.service.start();
    for (int tries = 0; tries < 400 && !inCall; ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(inCall);
    const affect::ReflectionRequest running = harness.service.requestNow(kGroup);
    EXPECT_EQ(running.scheduled, 0u);
    EXPECT_EQ(running.running, 1u);
    EXPECT_EQ(running.waiting, 0u);
    const ActionResult busy = action.execute(nlohmann::json{{"group", kGroup}}, context);
    EXPECT_NE(busy.content.find("正在回想"), std::string::npos) << busy.content;
    release = true;
    for (int tries = 0; tries < 400 && harness.ledger.query({}).empty(); ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    harness.service.shutdown();
    EXPECT_EQ(harness.ledger.query({}).size(), 1u);
}

// 游标按（时刻，决策号）推进：同一秒的决策多于一次回想的上限时，下一次接着看剩下的，一条不漏
TEST(ReflectionTest, DecisionsInTheSameSecondBeyondOneRunAreNotSkipped)
{
    Harness harness;
    const std::int64_t second = harness.now - kHour;
    const std::size_t total = affect::ReflectionRules::kExperiencesPerRun + 3;
    std::vector<std::string> ids;
    for (std::size_t index = 0; index < total; ++index)
        ids.push_back(harness.speak("同一秒第 " + std::to_string(index) + " 句", second));
    harness.reply = nlohmann::json{{"readings", nlohmann::json::array()}, {"changes", nlohmann::json::array()}}.dump();

    const affect::ReflectionReport first = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(first.ran);
    EXPECT_EQ(first.experiences, affect::ReflectionRules::kExperiencesPerRun);
    const affect::ReflectionProgress middle = harness.service.progressOf(kGroup);
    EXPECT_EQ(middle.cursor, second);
    EXPECT_FALSE(middle.cursorDecision.empty());
    EXPECT_EQ(harness.service.dueGroups(harness.now + affect::ReflectionRules::kMaxWaitSeconds),
              std::vector<std::uint64_t>{kGroup})
        << "同一秒还剩的决策算待回想";
    EXPECT_EQ(harness.service.requestNow(kGroup).scheduled, 1u);

    const affect::ReflectionReport second_run = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(second_run.ran);
    EXPECT_EQ(second_run.experiences, total - affect::ReflectionRules::kExperiencesPerRun);
    EXPECT_EQ(harness.service.runNow(kGroup, true).skipped, "没有待回想的经历");

    // 每个决策恰好在一次回想里出现
    ASSERT_EQ(harness.users.size(), 2u);
    for (const std::string &id : ids)
    {
        const std::string marker = "经历 decision:" + id + "（";
        const bool inFirst = harness.users[0].find(marker) != std::string::npos;
        const bool inSecond = harness.users[1].find(marker) != std::string::npos;
        EXPECT_NE(inFirst, inSecond) << id;
    }
}

// 旧进度没有 cursor_decision：按原来的“created_at > cursor”读，游标那一秒算看过了；之后写回带上新字段
TEST(ReflectionTest, OldProgressWithoutCursorDecisionStillReads)
{
    Harness harness;
    const std::int64_t second = harness.now - kHour;
    harness.speak("那一秒说的", second);
    harness.speak("那一秒又说的", second);
    const std::string later = harness.speak("后来说的", second + kMinute);
    harness.ledger.writeMeta("affect.reflection." + std::to_string(kGroup),
                             nlohmann::json{{"cursor", second},
                                            {"last_run", second},
                                            {"day", 0},
                                            {"runs_today", 0},
                                            {"retry_after", 0}}
                                 .dump());
    const affect::ReflectionProgress old = harness.service.progressOf(kGroup);
    EXPECT_EQ(old.cursor, second);
    EXPECT_TRUE(old.cursorDecision.empty());
    EXPECT_EQ(old.lastRun, second);

    harness.reply = okOutput(later);
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(report.ran);
    EXPECT_EQ(report.experiences, 1u);
    ASSERT_EQ(harness.users.size(), 1u);
    EXPECT_NE(harness.users.front().find("经历 decision:" + later), std::string::npos);
    const affect::ReflectionProgress saved = harness.service.progressOf(kGroup);
    EXPECT_EQ(saved.cursor, second + kMinute);
    EXPECT_EQ(saved.cursorDecision, later);
    const nlohmann::json raw =
        nlohmann::json::parse(harness.ledger.readMeta("affect.reflection." + std::to_string(kGroup)));
    EXPECT_EQ(raw.value("cursor_decision", ""), later);
}

TEST(ReflectionParseTest, ToleratesFencesAndRejectsGarbage)
{
    std::string error;
    const std::optional<affect::ReflectionOutput> fenced = affect::parseReflection(
        "```json\n{\"readings\":[{\"decision_id\":\"d1\",\"reading\":\"r\",\"polarity\":\"bad\",\"confidence\":0.3}],"
        "\"changes\":[{\"op\":\"strengthen\",\"id\":\"7\",\"evidence\":[\"feedback:f1\"]}]}\n```",
        error);
    ASSERT_TRUE(fenced.has_value());
    ASSERT_EQ(fenced->readings.size(), 1u);
    EXPECT_EQ(fenced->readings.front().polarity, "bad");
    ASSERT_EQ(fenced->changes.size(), 1u);
    EXPECT_EQ(fenced->changes.front().targetId, 7);
    EXPECT_EQ(fenced->changes.front().op, "strengthen") << "解析不管 op 认不认识，由账本挡";

    // 说话方式（ADR-044）：add 写 kind=style 原样带出；没写 kind 仍按 habit
    const std::optional<affect::ReflectionOutput> styled = affect::parseReflection(
        "{\"changes\":[{\"op\":\"add\",\"kind\":\"style\","
        "\"text\":\"当群友句尾带“（”时，我也带一个“（”\",\"search_text\":\"括号\"},"
        "{\"op\":\"add\",\"text\":\"当有人问好时，我回一句\",\"search_text\":\"问好\"}]}",
        error);
    ASSERT_TRUE(styled.has_value());
    ASSERT_EQ(styled->changes.size(), 2u);
    EXPECT_EQ(styled->changes[0].kind, "style");
    EXPECT_EQ(styled->changes[1].kind, "habit");

    // 检验（ADR-040）：编号、经历、结论原样带出；她写的 withdraw 读成 retire
    const std::optional<affect::ReflectionOutput> checked = affect::parseReflection(
        "{\"checks\":[{\"id\":3,\"decision_id\":\"d1\",\"result\":\"held\"},"
        "{\"id\":\"6\",\"decision_id\":\"d2\",\"result\":\"n/a\"}],"
        "\"changes\":[{\"op\":\"withdraw\",\"id\":3}]}",
        error);
    ASSERT_TRUE(checked.has_value());
    ASSERT_EQ(checked->checks.size(), 2u);
    EXPECT_EQ(checked->checks[0].id, 3);
    EXPECT_EQ(checked->checks[0].decisionId, "d1");
    EXPECT_EQ(checked->checks[0].result, "held");
    EXPECT_EQ(checked->checks[1].id, 6);
    EXPECT_EQ(checked->changes.front().op, "retire");
    EXPECT_TRUE(affect::parseReflection("{\"checks\":[]}", error).has_value());

    const std::map<std::string, std::vector<std::int64_t>> used{{"d1", {3, 6}}};
    std::string reason;
    EXPECT_TRUE(affect::checkCheck({3, "d1", "failed"}, used, reason));
    EXPECT_FALSE(affect::checkCheck({3, "d1", "wrong"}, used, reason));
    EXPECT_EQ(reason, "result 只能是 held / failed / n/a");
    EXPECT_FALSE(affect::checkCheck({3, "d9", "held"}, used, reason));
    EXPECT_EQ(reason, "decision_id 不在本次经历里，或那次没有用着的认识");
    EXPECT_FALSE(affect::checkCheck({7, "d1", "held"}, used, reason));
    EXPECT_EQ(reason, "这条认识那次没有用着");

    EXPECT_FALSE(affect::parseReflection("好的，我想过了", error).has_value());
    EXPECT_FALSE(affect::parseReflection("{\"foo\":1}", error).has_value());
    EXPECT_EQ(error, "no_fields");

    // 超过上限的多余部分丢弃
    nlohmann::json many = {{"readings", nlohmann::json::array()}, {"changes", nlohmann::json::array()}};
    for (int index = 0; index < 20; ++index)
    {
        many["readings"].push_back({{"decision_id", "d"}, {"reading", "r"}, {"polarity", "good"}});
        many["changes"].push_back({{"op", "add"}, {"kind", "habit"}, {"text", "t" + std::to_string(index)}});
    }
    const std::optional<affect::ReflectionOutput> capped = affect::parseReflection(many.dump(), error);
    ASSERT_TRUE(capped.has_value());
    EXPECT_EQ(capped->readings.size(), affect::ReflectionRules::kMaxReadings);
    EXPECT_EQ(capped->changes.size(), affect::KnowledgeRules::kMaxChangesPerRun);
}

TEST(ReflectionParseTest, ReadingCheckGuardsIdPolarityLengthAndQuoting)
{
    std::string reason;
    const std::vector<std::string> ids = {"d1"};
    const std::vector<std::string> material = {"老余说今天加班狗抱团取暖吧"};
    affect::ReflectionReading reading{"d1", "我接住了", "good", 0.5};
    EXPECT_TRUE(affect::checkReading(reading, ids, material, reason));
    reading.decisionId = "d2";
    EXPECT_FALSE(affect::checkReading(reading, ids, material, reason));
    reading.decisionId = "d1";
    reading.polarity = "meh";
    EXPECT_FALSE(affect::checkReading(reading, ids, material, reason));
    reading.polarity = "unclear";
    reading.reading = "加班狗抱团取暖吧，我";
    EXPECT_FALSE(affect::checkReading(reading, ids, material, reason));
    EXPECT_EQ(reason, "照抄了群聊原文");
    reading.reading = "他留了 138-0013-8000，我没接";
    EXPECT_FALSE(affect::checkReading(reading, ids, material, reason));
    EXPECT_EQ(reason, "不能写群号或 QQ 号");
    reading.reading = std::string(121, 'a'); // 121 个 ASCII 字符 > 120 码点
    EXPECT_FALSE(affect::checkReading(reading, ids, material, reason));
    reading.reading = "一行\n两行";
    EXPECT_FALSE(affect::checkReading(reading, ids, material, reason));
}

// 群卡的说话形态（ADR-044）：与事实各算各的条数；值为空（与群卡写入同一组 ASCII 空白）的不收，
// 全角空格不算空；事实的空值照旧表示清掉
TEST(ReflectionParseTest, SpeechShapeHasItsOwnBudgetAndDropsBlankValues)
{
    nlohmann::json card = nlohmann::json::array();
    card.push_back({{"attribute", "常聊"}, {"value", ""}});
    card.push_back({{"attribute", "说话形态（甲）"}, {"value", " \v\f"}});
    card.push_back({{"attribute", "说话形态（乙）"}, {"value", "　"}});
    for (int index = 0; index < 5; ++index)
        card.push_back({{"attribute", "事实" + std::to_string(index)}, {"value", "有"}});
    for (int index = 0; index < 7; ++index)
        card.push_back({{"attribute", "说话形态（场合" + std::to_string(index) + "）"}, {"value", "短句"}});
    std::string error;
    const std::optional<affect::ReflectionOutput> output =
        affect::parseReflection(nlohmann::json{{"group_card", card}}.dump(), error);
    ASSERT_TRUE(output.has_value()) << error;
    std::size_t facts = 0;
    std::size_t shapes = 0;
    for (const affect::ReflectionGroupFact &fact : output->groupCard)
    {
        EXPECT_NE(fact.attribute, "说话形态（甲）");
        (isSpeechShapeAttribute(fact.attribute) ? shapes : facts) += 1;
    }
    EXPECT_EQ(facts, affect::ReflectionRules::kMaxGroupCardWrites);
    EXPECT_EQ(shapes, kMaxSpeechShapeItems);
    EXPECT_EQ(output->groupCard.front().attribute, "常聊");
    EXPECT_EQ(output->groupCard[1].attribute, "说话形态（乙）") << "全角空格不算空";
}

// ---------- 忘掉一个群、写入失败 ----------

namespace
{
// 另开一条连接动库：建触发器让某一种写入失败，或占住写锁
class SideConnection
{
public:
    explicit SideConnection(const std::string &path) { EXPECT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK); }
    ~SideConnection() { sqlite3_close(db); }
    SideConnection(const SideConnection &) = delete;
    SideConnection &operator=(const SideConnection &) = delete;

    void run(const std::string &sql)
    {
        EXPECT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(db);
    }
    // action 如 "DELETE ON learning_backlog"
    void block(const std::string &name, const std::string &action)
    {
        run("CREATE TRIGGER " + name + " BEFORE " + action + " BEGIN SELECT RAISE(ABORT, 'blocked'); END;");
    }
    void unblock(const std::string &name) { run("DROP TRIGGER " + name + ";"); }

private:
    sqlite3 *db = nullptr;
};

// 接上积压与群卡的回想服务
struct ForgetHarness : Harness
{
    LearningBacklog backlog{directory.path() + "/backlog.db", [this] { return now; }};
    SideConnection ledgerDb{directory.path() + "/conversation.db"};
    SideConnection cardDb{directory.path() + "/memory.db"};
    SideConnection backlogDb{directory.path() + "/backlog.db"};

    ForgetHarness()
    {
        service.setBacklog(&backlog);
        service.setGroupCards(&groupFacts.cards);
    }

    std::size_t stored() { return backlog.list(affect::ReflectionService::kBacklogKind).value().size(); }
    std::size_t reflectedReadings(const std::string &decisionId)
    {
        std::size_t count = 0;
        for (const affect::FeedbackRecord &feedback : store.feedbackFor(decisionId))
            count += feedback.source == "self_reflection" ? 1 : 0;
        return count;
    }
    bool nothingLearned(const std::string &decisionId)
    {
        return ledger.query({}).empty() && groupFacts.cards.load(kGroup).empty() && reflectedReadings(decisionId) == 0;
    }
    std::string forgetByTool(const std::string &scope)
    {
        ForgetGuidanceAction forget(ledger, affect);
        forget.setGroupEraser([this](std::uint64_t groupId) { return service.forgetGroup(groupId); });
        ActionContext context;
        context.user_id = kManager;
        return forget.execute(nlohmann::json{{"scope", scope}}, context).content;
    }
};

std::string okOutputWithCard(const std::string &decisionId)
{
    nlohmann::json output = nlohmann::json::parse(okOutput(decisionId));
    output["group_card"] = {{{"attribute", "常聊的话题"}, {"value", "加班"}}};
    return output.dump();
}

const std::string kGroupScope = "group:" + std::to_string(kGroup);
} // namespace

TEST(ForgetGateTest, VoidsOnlyEarlierMarksOfThatOwner)
{
    ForgetGate gate;
    const ForgetGate::Mark before = gate.mark();
    EXPECT_EQ(gate.forget(1, [] { return 5; }), 5);
    int writes = 0;
    const auto write = [&writes] { ++writes; };
    EXPECT_FALSE(gate.writeUnlessForgotten(1, before, write));
    EXPECT_EQ(writes, 0);
    EXPECT_TRUE(gate.writeUnlessForgotten(2, before, write)) << "别的属主不受影响";
    EXPECT_TRUE(gate.writeUnlessForgotten(1, gate.mark(), write)) << "忘掉之后开始的照常";
    EXPECT_EQ(writes, 2);
}

TEST(GroupForgetTest, StoredBacklogIsNotResentAfterwards)
{
    ForgetHarness harness;
    const std::string id = harness.typicalExperience();
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);
    harness.backlog.store(affect::ReflectionService::kBacklogKind, kGroup + 1, "s", "别的群的", "{}");

    const affect::GroupForgetResult forgotten = harness.service.forgetGroup(kGroup);
    EXPECT_EQ(forgotten.backlog, 1u);
    EXPECT_EQ(forgotten.knowledge, 0u);
    EXPECT_EQ(forgotten.card, 0u);
    ASSERT_EQ(harness.stored(), 1u);
    EXPECT_EQ(harness.backlog.list(affect::ReflectionService::kBacklogKind).value().front().owner, kGroup + 1);

    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = R"({"readings":[]})";
    EXPECT_TRUE(harness.service.replayDue().skipped.empty()) << "别的群的那条照常补";
    harness.reply = okOutputWithCard(id);
    EXPECT_EQ(harness.service.replayDue().skipped, "没有到点的积压");
    EXPECT_TRUE(harness.nothingLearned(id));
}

TEST(GroupForgetTest, ForgettingDuringAReflectionVoidsItsResult)
{
    for (const bool modelAnswers : {true, false})
    {
        ForgetHarness harness;
        const std::string id = harness.typicalExperience();
        harness.reply = modelAnswers ? okOutputWithCard(id) : std::string();
        harness.duringCall = [&harness] { harness.service.forgetGroup(kGroup); };
        const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
        EXPECT_TRUE(report.ran);
        EXPECT_EQ(report.skipped, "这个群在回想期间被忘掉了");
        EXPECT_TRUE(harness.nothingLearned(id));
        EXPECT_EQ(harness.stored(), 0u) << "没回答的也不能把旧群聊存回积压";
        EXPECT_EQ(harness.service.progressOf(kGroup).cursor, harness.now) << "旧进度不能盖回去";
    }
}

TEST(GroupForgetTest, ForgettingDuringAReplayVoidsItsResult)
{
    ForgetHarness harness;
    const std::string id = harness.typicalExperience();
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.reply = okOutputWithCard(id);
    harness.duringCall = [&harness] { harness.service.forgetGroup(kGroup); };
    EXPECT_EQ(harness.service.replayDue().skipped, "这个群在回想期间被忘掉了");
    EXPECT_TRUE(harness.nothingLearned(id));
    EXPECT_EQ(harness.stored(), 0u);
}

// 写到一半时来忘掉：等整段写完再删，删完什么都不剩
TEST(GroupForgetTest, ForgettingWaitsForAWriteInProgressAndThenDeletesIt)
{
    ForgetHarness harness;
    const std::string id = harness.typicalExperience();
    harness.reply = okOutputWithCard(id);
    std::future<affect::GroupForgetResult> forgetting;
    GroupCardBackend backend = harness.groupFacts.backend();
    const auto set = backend.set;
    backend.set = [&](const SubjectSlotWrite &write)
    {
        forgetting = std::async(std::launch::async, [&harness] { return harness.service.forgetGroup(kGroup); });
        EXPECT_EQ(forgetting.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
        return set(write);
    };
    GroupCards cards(backend);
    harness.service.setGroupCards(&cards);

    EXPECT_EQ(harness.service.runNow(kGroup, true).cardWritten, 1u);
    ASSERT_TRUE(forgetting.valid());
    EXPECT_EQ(forgetting.get().card, 1u);
    EXPECT_TRUE(cards.load(kGroup).empty());
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, harness.now);
}

TEST(GroupForgetTest, OldChatIsSkippedAndNewChatIsLearned)
{
    ForgetHarness harness;
    harness.typicalExperience();
    harness.say(kAqing, "阿青", "忘掉之前的那句暗号", harness.now - 1);
    harness.service.forgetGroup(kGroup);
    harness.now += affect::ReflectionRules::kAftermathSeconds + kMinute;
    EXPECT_EQ(harness.service.runNow(kGroup, true).skipped, "没有待回想的经历") << "忘掉之前的经历不再回想";

    harness.now += 2 * kHour;
    const std::string fresh = harness.typicalExperience();
    harness.reply = okOutputWithCard(fresh);
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_TRUE(report.skipped.empty()) << report.skipped;
    EXPECT_EQ(report.experiences, 1u);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(report.cardWritten, 1u);
    EXPECT_EQ(harness.users.back().find("忘掉之前的那句暗号"), std::string::npos);
}

// 整理方案里涉及这个群的条目：执行时原条目已不在，那一处整个不收，删掉的写不回来
TEST(GroupForgetTest, AProposalCannotBringBackForgottenEntries)
{
    ForgetHarness harness;
    const std::int64_t here = seedLegacyKnowledge(harness.directory.path() + "/conversation.db", "habit", kGroup, 0,
                                                  "here", "这个群里有人喊累我先体谅", harness.now);
    const std::int64_t global = harness.learn("当别人说加班累时，我先接一句体谅");
    harness.reply = nlohmann::json{{"merges",
                                    {{{"from", {here, global}},
                                      {"text", "当有人喊累时，我先接一句体谅"},
                                      {"search_text", "累 加班 体谅"}}}}}
                        .dump();
    ASSERT_TRUE(harness.service.proposeNow().skipped.empty());
    ASSERT_EQ(harness.service.showProposal(1).state, affect::ProposalView::State::Ready);
    EXPECT_EQ(harness.service.forgetGroup(kGroup).knowledge, 1u);
    const affect::ConsolidationReport applied = harness.service.applyProposal(2);
    EXPECT_EQ(applied.merged, 0u);
    EXPECT_EQ(applied.rejected, 1u);
    const std::vector<affect::KnowledgeEntry> left = harness.ledger.query({});
    ASSERT_EQ(left.size(), 1u);
    EXPECT_EQ(left.front().id, global);
}

// 按人忘掉：回想写不出挂在人上的新条目，按编号改也找不到已删的那条，所以在途的回想写不回来
TEST(GroupForgetTest, AForgottenPersonIsNotWrittenBackByAReflectionInProgress)
{
    ForgetHarness harness;
    const std::int64_t entry = seedLegacyKnowledge(harness.directory.path() + "/conversation.db", "person", 0, kAqing,
                                                   "aqing", "阿青说话直", harness.now);
    const std::string id = harness.typicalExperience();
    harness.reply = nlohmann::json{
        {"readings", nlohmann::json::array()},
        {"changes",
         {{{"op", "modify"}, {"id", entry}, {"text", "当对方说话直时，我也直说"}, {"search_text", "直说"}},
          {{"op", "add"},
           {"kind", "person"},
           {"scope_user", kAqing},
           {"text", "当对方说话直时，我也直说"},
           {"search_text", "直说"}}}}}
        .dump();
    harness.duringCall = [&harness] { EXPECT_EQ(harness.ledger.forgetPerson(kAqing), 1u); };
    const affect::ReflectionReport report = harness.service.runNow(kGroup, true);
    EXPECT_EQ(report.written, 0u);
    EXPECT_EQ(report.rejected, 2u);
    EXPECT_TRUE(harness.ledger.query({}).empty());
    (void)id;
}

TEST(GroupForgetTest, EachPartFailsOnItsOwnAndASecondTryFinishesIt)
{
    ForgetHarness harness;
    const std::string path = harness.directory.path() + "/conversation.db";
    harness.typicalExperience();
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);
    seedLegacyKnowledge(path, "group", kGroup, 0, "memes", "这个群晚上斗图", harness.now);
    ASSERT_TRUE(harness.groupFacts.cards.write(kGroup, "常玩的游戏", "原神").ok);
    harness.ledgerDb.block("no_forget", "DELETE ON affect_knowledge");
    harness.cardDb.block("no_forget", "DELETE ON memory_current_facts");
    harness.backlogDb.block("no_forget", "DELETE ON learning_backlog");

    EXPECT_EQ(harness.forgetByTool(kGroupScope),
              "群 " + std::to_string(kGroup) +
                  " 没忘干净：账本里的条目、群卡、等着重新回想的旧群聊没删掉，库出错了，还在。再说一次会接着删。");
    EXPECT_EQ(harness.ledger.query({}).size(), 1u);
    EXPECT_EQ(harness.service.progressOf(kGroup).cursor, harness.now) << "库没写成，进程里也先越过去";

    harness.ledgerDb.unblock("no_forget");
    harness.backlogDb.unblock("no_forget");
    EXPECT_EQ(harness.forgetByTool(kGroupScope),
              "群 " + std::to_string(kGroup) + " 没忘干净：群卡没删掉，库出错了，还在。再说一次会接着删。群 " +
                  std::to_string(kGroup) + " 的 1 条删了（连同变化记录）。等着重新回想的 1 份旧群聊也删了。");
    harness.cardDb.unblock("no_forget");
    EXPECT_EQ(harness.forgetByTool(kGroupScope),
              "群 " + std::to_string(kGroup) + " 本来就没有条目。群卡 1 项也删了。");
    EXPECT_EQ(harness.forgetByTool(kGroupScope), "群 " + std::to_string(kGroup) + " 本来就没有条目。");
}

// 游标和条目在同一个事务里：游标写不进时条目也不删，不留“删了、但下次又从旧群聊学回来”的中间状态
TEST(GroupForgetTest, CursorAndEntriesMoveTogether)
{
    ForgetHarness harness;
    seedLegacyKnowledge(harness.directory.path() + "/conversation.db", "group", kGroup, 0, "memes", "这个群晚上斗图",
                        harness.now);
    harness.ledgerDb.block("no_meta", "INSERT ON perception_meta");
    EXPECT_FALSE(harness.service.forgetGroup(kGroup).knowledge.has_value());
    EXPECT_EQ(harness.ledger.query({}).size(), 1u);
}

TEST(GroupForgetTest, ALockedDatabaseIsReportedAsFailureNotAsNothing)
{
    ForgetHarness harness;
    harness.ledgerDb.run("BEGIN IMMEDIATE;");
    const std::string said = harness.forgetByTool(kGroupScope); // 等满账本的 busy_timeout（5 秒）
    harness.ledgerDb.run("ROLLBACK;");
    EXPECT_NE(said.find("账本里的条目没删掉"), std::string::npos) << said;
    EXPECT_EQ(said.find("本来就没有"), std::string::npos) << said;
}

TEST(GroupForgetTest, SaysTheCardWasLeftAloneWhenLongTermMemoryIsOff)
{
    ForgetHarness harness;
    harness.groupFacts.on = false;
    EXPECT_EQ(harness.forgetByTool(kGroupScope),
              "群 " + std::to_string(kGroup) + " 本来就没有条目。长期记忆关着，群卡没有动。");
}

// 模型回了、账本没写进去：没写进去的部分连同回答进积压，恢复后补写，不再问模型，写成了的读法不重写
TEST(ReflectionWriteFailureTest, LedgerFailureIsRetriedWithoutAskingTheModelAgain)
{
    ForgetHarness harness;
    const std::string id = harness.typicalExperience();
    harness.reply = okOutput(id);
    harness.ledgerDb.block("no_add", "INSERT ON affect_knowledge");
    const affect::ReflectionReport failed = harness.service.runNow(kGroup, false);
    EXPECT_EQ(failed.skipped, "结果没写进去");
    EXPECT_EQ(failed.readings, 1u);
    EXPECT_EQ(failed.written, 0u);
    ASSERT_NE(failed.backlogId, 0);
    EXPECT_EQ(harness.service.runNow(kGroup, true).skipped, "没有待回想的经历") << "归积压管，不再重看";

    for (int retry = 1; retry <= LearningBacklogRules::kMaxRetries; ++retry)
    {
        EXPECT_EQ(harness.service.replayDue().skipped, "没有到点的积压") << "没到点不试";
        harness.now += LearningBacklogRules::kRetryIntervalSeconds;
        EXPECT_EQ(harness.service.replayDue().skipped, "结果没写进去") << "第 " << retry << " 次补写";
    }
    harness.now += 2 * kHour;
    EXPECT_EQ(harness.service.replayDue().skipped, "没有到点的积压") << "次数用完就停";
    EXPECT_EQ(harness.users.size(), 1u) << "一次都没再问模型";

    harness.ledgerDb.unblock("no_add");
    ASSERT_EQ(harness.backlog.recovered(), 1u);
    harness.backlog.store("memory", 1, "s", "别的积压", "{}");
    const affect::ReflectionReport landed = harness.service.replayDue();
    EXPECT_FALSE(harness.backlog.hasDue("memory")) << "没问过模型，不能当成模型恢复了";
    EXPECT_TRUE(landed.skipped.empty()) << landed.skipped;
    EXPECT_FALSE(landed.ran);
    EXPECT_EQ(landed.modelLabel, "fake-reflect");
    EXPECT_EQ(landed.written, 1u);
    EXPECT_EQ(harness.reflectedReadings(id), 1u);
    EXPECT_EQ(harness.users.size(), 1u);
    EXPECT_EQ(harness.stored(), 0u);
}

// 群卡同理；形状不合格被挡掉的不算没写成，不重试
TEST(ReflectionWriteFailureTest, OnlyCardItemsTheDatabaseRefusedAreRetried)
{
    ForgetHarness harness;
    const std::string id = harness.typicalExperience();
    nlohmann::json output = nlohmann::json::parse(okOutputWithCard(id));
    output["group_card"].push_back({{"attribute", "群号"}, {"value", "1234567"}});
    harness.reply = output.dump();
    harness.cardDb.block("no_card", "INSERT ON memory_current_facts");
    const affect::ReflectionReport failed = harness.service.runNow(kGroup, false);
    EXPECT_EQ(failed.skipped, "结果没写进去");
    EXPECT_EQ(failed.written, 1u);
    EXPECT_EQ(failed.cardWritten, 0u);
    EXPECT_EQ(failed.rejected, 1u);

    harness.cardDb.unblock("no_card");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    const affect::ReflectionReport landed = harness.service.replayDue();
    EXPECT_TRUE(landed.skipped.empty()) << landed.skipped;
    EXPECT_EQ(landed.cardWritten, 1u);
    EXPECT_EQ(landed.rejected, 0u) << "被挡掉的那项没有跟着重试";
    EXPECT_EQ(landed.written, 0u);
    EXPECT_EQ(harness.users.size(), 1u);
}

// 群卡后端直接报失败（现在的记忆库多半不报，以后可能报）时，与形状不合格分得开
TEST(ReflectionWriteFailureTest, ACardBackendThatReportsFailureIsRetriedToo)
{
    ForgetHarness harness;
    GroupCardBackend backend = harness.groupFacts.backend();
    backend.set = [](const SubjectSlotWrite &) { return false; };
    GroupCards cards(backend);
    harness.service.setGroupCards(&cards);
    harness.reply = okOutputWithCard(harness.typicalExperience());
    EXPECT_EQ(harness.service.runNow(kGroup, false).skipped, "结果没写进去");
    EXPECT_EQ(harness.stored(), 1u);
}

// 重发时模型回了、账本又没写进去：回答存回原件，之后只补写
TEST(ReflectionWriteFailureTest, AReplayThatCannotWriteKeepsTheAnswer)
{
    ForgetHarness harness;
    const std::string id = harness.typicalExperience();
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);
    harness.reply = okOutput(id);
    harness.ledgerDb.block("no_add", "INSERT ON affect_knowledge");
    // 连上下文也换不掉：回答先留在进程里，下一次照样不再问
    harness.backlogDb.block("no_update", "UPDATE OF context_json ON learning_backlog");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    EXPECT_EQ(harness.service.replayDue().skipped, "结果没写进去");
    harness.backlogDb.unblock("no_update");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    EXPECT_EQ(harness.service.replayDue().skipped, "结果没写进去");
    ASSERT_EQ(harness.stored(), 1u) << "没写成不删原件";

    harness.ledgerDb.unblock("no_add");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    EXPECT_EQ(harness.service.replayDue().written, 1u);
    EXPECT_EQ(harness.users.size(), 2u) << "第一次没回、第二次回了，之后没再问";
    EXPECT_EQ(harness.reflectedReadings(id), 1u);
    EXPECT_EQ(harness.stored(), 0u);
}

// 都写成了但原件删不掉：下次只补删，不重问、不重写
TEST(ReflectionWriteFailureTest, AnUndeletableOriginalIsNotAppliedTwice)
{
    ForgetHarness harness;
    const std::string id = harness.typicalExperience();
    harness.reply.clear();
    ASSERT_NE(harness.service.runNow(kGroup, false).backlogId, 0);
    harness.reply = okOutput(id);
    harness.backlogDb.block("no_delete", "DELETE ON learning_backlog");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    const affect::ReflectionReport first = harness.service.replayDue();
    EXPECT_EQ(first.written, 1u);
    EXPECT_EQ(first.skipped, "结果没写进去");

    harness.backlogDb.unblock("no_delete");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    const affect::ReflectionReport second = harness.service.replayDue();
    EXPECT_TRUE(second.skipped.empty()) << second.skipped;
    EXPECT_EQ(second.readings, 0u);
    EXPECT_EQ(harness.users.size(), 2u);
    EXPECT_EQ(harness.reflectedReadings(id), 1u);
    EXPECT_EQ(harness.stored(), 0u);
}

// 积压也存不进时游标不动、退避 30 分钟；连进度都写不进时退避记在进程里，不会每分钟重问一次模型
TEST(ReflectionWriteFailureTest, BacksOffEvenWhenProgressCannotBeSaved)
{
    ForgetHarness harness;
    const std::string id = harness.typicalExperience();
    harness.now += affect::ReflectionRules::kMaxWaitSeconds;
    ASSERT_EQ(harness.service.dueGroups(harness.now).size(), 1u);
    const std::int64_t cursor = harness.service.progressOf(kGroup).cursor;
    harness.reply = okOutput(id);
    harness.ledgerDb.block("no_add", "INSERT ON affect_knowledge");
    harness.ledgerDb.block("no_meta", "INSERT ON perception_meta");
    harness.backlogDb.block("no_store", "INSERT ON learning_backlog");
    const affect::ReflectionReport failed = harness.service.runNow(kGroup, false);
    EXPECT_EQ(failed.skipped, "结果没写进去");
    EXPECT_EQ(failed.backlogId, 0);
    EXPECT_LT(harness.service.progressOf(kGroup).cursor, harness.now - affect::ReflectionRules::kMaxWaitSeconds)
        << "经历还在";
    EXPECT_GE(harness.service.progressOf(kGroup).cursor, cursor);
    EXPECT_TRUE(harness.service.dueGroups(harness.now + kMinute).empty());
    EXPECT_EQ(harness.service.dueGroups(harness.now + affect::ReflectionRules::kRetrySeconds).size(), 1u);
}

TEST(ReflectionParseTest, OutputJsonReadsBackTheSame)
{
    const std::string raw = nlohmann::json{
        {"readings", {{{"decision_id", "d1"}, {"reading", "接住了"}, {"polarity", "good"}, {"confidence", 0.8}}}},
        {"checks", {{{"id", 3}, {"decision_id", "d1"}, {"result", "held"}}}},
        {"changes",
         {{{"op", "add"}, {"kind", "style"}, {"text", "当…时，我…"}, {"search_text", "词"}, {"evidence", {"decision:d1"}},
           {"why", "因为"}},
          {{"op", "retire"}, {"id", 7}, {"scope_group", 5}, {"scope_user", 6}, {"key", "k"}}}},
        {"group_card", {{{"attribute", "群规"}, {"value", ""}}}}}
                                .dump();
    std::string error;
    const auto parsed = affect::parseReflection(raw, error);
    ASSERT_TRUE(parsed) << error;
    const std::string written = affect::reflectionOutputJson(*parsed);
    const auto again = affect::parseReflection(written, error);
    ASSERT_TRUE(again) << error;
    EXPECT_EQ(affect::reflectionOutputJson(*again), written);
    const nlohmann::json json = nlohmann::json::parse(written);
    EXPECT_EQ(json["readings"], nlohmann::json::parse(raw)["readings"]);
    EXPECT_EQ(json["checks"], nlohmann::json::parse(raw)["checks"]);
    EXPECT_EQ(json["group_card"], nlohmann::json::parse(raw)["group_card"]);
    ASSERT_EQ(again->changes.size(), 2u);
    EXPECT_EQ(again->changes[0].kind, "style");
    EXPECT_EQ(again->changes[0].text, "当…时，我…");
    EXPECT_EQ(again->changes[0].searchText, "词");
    EXPECT_EQ(again->changes[0].evidence, std::vector<std::string>{"decision:d1"});
    EXPECT_EQ(again->changes[0].why, "因为");
    EXPECT_EQ(again->changes[1].op, "retire");
    EXPECT_EQ(again->changes[1].targetId, 7);
    EXPECT_EQ(again->changes[1].scopeGroup, 5u);
    EXPECT_EQ(again->changes[1].scopeUser, 6u);
    EXPECT_EQ(again->changes[1].key, "k");
    affect::ReflectionOutput nothing;
    EXPECT_TRUE(nothing.empty());
    EXPECT_TRUE(affect::parseReflection(affect::reflectionOutputJson(nothing), error)->empty());
}
