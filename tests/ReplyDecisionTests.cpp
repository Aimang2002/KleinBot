// 回复前后的决策：基线、影子期、生效期各在什么时候请判定器、写下什么，计划怎么约束这次回复

#include <gtest/gtest.h>

#include "ReplyTurnFixture.h"

#include "Application/ReplyConstraints.h"
#include "utils/LocalDate.h"

namespace
{
using namespace reply_turn;

const std::string kJudged = "at_reply|8823|7|1|reply|judge_v2|";

Wiring judgedWiring(Mode mode, bool enforce)
{
    Wiring wiring = withMode(mode);
    wiring.affect = wiring.judged = true;
    wiring.enforce = enforce;
    return wiring;
}

bool hasTask(ReplyWorld &world) { return contains(world.lastWords(), "本轮任务"); }
} // namespace

// ---------- 基线 ----------

// 两行都在投递之前写好：回执回来时要找得到它们
TEST(ReplyDecisionTest, BaselineWritesBothRowsBeforeDelivering)
{
    for (const Mode mode : kAllModes)
        for (const bool inGroup : {true, false})
        {
            if (!inGroup && mode == Mode::Continuous)
                continue; // 连续上下文只管群里，私聊与只开拆分时是同一条路
            SCOPED_TRACE(nameOf(mode) + (inGroup ? "，群里" : "，私聊"));
            Wiring wiring = withMode(mode);
            wiring.affect = true;
            ReplyWorld world(wiring);
            Lines decisions, executions;
            std::string linked;
            world.whenDelivering = [&]
            {
                decisions = world.decisions();
                executions = world.executions();
                linked = world.linkedExecutions();
            };
            InboundMessage asked = inGroup ? world.at("在吗") : privateText(kAsker, "在吗");
            asked.message_id = 1;

            world.receive(asked);

            EXPECT_EQ(decisions, Lines{(inGroup ? "at_reply|8823|7|1" : "private_reply|0|7|1") +
                                       std::string("|reply|baseline_v2.4.1|")});
            EXPECT_EQ(executions, Lines{"queued|好|"});
            EXPECT_EQ(linked, "1");
            EXPECT_EQ(world.affectRows("SELECT state_json FROM affect_decisions;"), Lines{"{}"});
            EXPECT_EQ(world.decisions(), decisions) << "投递之后不再添";
            EXPECT_EQ(world.executions(), executions);
        }
}

TEST(ReplyDecisionTest, TextMessageIdIsRecordedAsGiven)
{
    Wiring wiring;
    wiring.affect = true;
    ReplyWorld world(wiring);
    InboundMessage asked = world.at("在吗");
    asked.message_id_raw = "m-1";
    world.receive(asked);
    EXPECT_EQ(world.decisions(), Lines{"at_reply|8823|7|m-1|reply|baseline_v2.4.1|"});
    EXPECT_EQ(world.sent(), Lines{"群 8823｜好｜引用 m-1，@7｜执行记录"});
}

// ---------- 影子期 ----------

// 判定器不能拖慢回复：先发出，再请它。执行记录先引用一个还没写的决策，之后补上
TEST(ReplyDecisionTest, ShadowAsksTheJudgeAfterDelivering)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(judgedWiring(mode, false));
        Lines decisions, executions;
        world.whenDelivering = [&]
        {
            decisions = world.decisions();
            executions = world.executions();
        };

        world.ask("在吗");

        EXPECT_EQ(world.events, (Lines{"请求模型", "发出", "请判定器"}));
        EXPECT_EQ(decisions, Lines{});
        EXPECT_EQ(executions, Lines{"queued|好|shadow"});
        EXPECT_EQ(world.decisions(), Lines{kJudged});
        EXPECT_EQ(world.linkedExecutions(), "1");
        EXPECT_FALSE(hasTask(world));
        EXPECT_TRUE(contains(world.request().system_prompt, "[服务契约]"));
    }
}

TEST(ReplyDecisionTest, ShadowPlanToStaySilentIsOnlyRecorded)
{
    ReplyWorld world(judgedWiring(Mode::Together, false));
    world.judgeSays = plan("no_reply");
    world.ask("在吗");
    EXPECT_EQ(world.sent(), Lines{"群 8823｜好｜引用 1，@7｜执行记录"});
    EXPECT_EQ(world.decisions(), Lines{"at_reply|8823|7|1|no_reply|judge_v2|"});
    EXPECT_EQ(world.executions(), Lines{"queued|好|shadow"});
}

// 判定器看得到的：群背景、那句话、群卡、在场的人、热点、有哪些工具、几点。
// 现场事实它自己另加，这里不给两份
TEST(ReplyDecisionTest, TheJudgeSeesTheSceneAndTheRecordKeepsNoChatText)
{
    for (const Mode mode : kAllModes)
        for (const bool enforce : {false, true})
        {
            SCOPED_TRACE(nameOf(mode) + (enforce ? "，生效期" : "，影子期"));
            Wiring wiring = judgedWiring(mode, enforce);
            wiring.facts = wiring.cards = true;
            ReplyWorld world(wiring);
            world.addTool("look", {});
            ASSERT_TRUE(world.groupCards.cards.write(kGroup, "常聊", "钓鱼").ok);
            ASSERT_TRUE(world.cards.write(kOtherPerson, "note", "爱下棋", 0, {0, true, kHere, OthersMayKnow::Yes}).ok);
            for (int count = 0; count < 2; ++count)
                world.perception.observe(groupAt("水库"));
            world.say(kOtherPerson, "老余", "周末去水库吧");

            world.ask("水库远不远");

            for (const char *piece : {"老余: 周末去水库吧", "\n触发句：水库远不远", "常聊：钓鱼",
                                      "老余（QQ 8）：你记下：爱下棋"})
                EXPECT_TRUE(contains(world.judged, piece)) << piece << "\n" << world.judged;
            EXPECT_FALSE(contains(world.judged, "现在是 ")) << world.judged;

            const Lines states = world.affectRows("SELECT state_json FROM affect_decisions;");
            ASSERT_EQ(states.size(), 1U);
            const auto state = nlohmann::json::parse(states[0]);
            EXPECT_EQ(state.value("source", ""), "at_reply");
            EXPECT_EQ(state.value("recent_summary", ""), world.perception.topicNoteFor(kGroup));
            EXPECT_EQ(state.value("available_tools", nlohmann::json()), nlohmann::json({"look"}));
            EXPECT_EQ(state.value("local_hour", -1), localTimeOf(world.now).tm_hour);
            EXPECT_EQ(state.value("judge_model", ""), "judge-model");
            EXPECT_FALSE(contains(states[0], "周末去水库吧"));
            EXPECT_FALSE(contains(states[0], "远不远"));
        }
}

// ---------- 生效期 ----------

TEST(ReplyDecisionTest, EnforcedPlanIsRecordedBeforeTheModelIsAsked)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(judgedWiring(mode, true));
        Lines decisions;
        world.chat = [&](const ChatRequest &)
        {
            decisions = world.decisions();
            return answer("好");
        };

        world.ask("在吗");

        EXPECT_EQ(world.events, (Lines{"请判定器", "请求模型", "发出"}));
        EXPECT_EQ(decisions, Lines{kJudged});
        EXPECT_EQ(world.executions(), Lines{"queued|好|"});
        EXPECT_EQ(world.linkedExecutions(), "1");
        const std::string task = "\n[系统注] 本轮任务：回应阿青的那句「在吗」；这一句是回答；一句以内。";
        EXPECT_EQ(world.lastWords().substr(world.lastWords().size() - task.size()), task);
        EXPECT_FALSE(contains(world.request().system_prompt, "[服务契约]"));
    }
}

TEST(ReplyDecisionTest, EnforcedPlanNarrowsTheTools)
{
    ReplyWorld world(judgedWiring(Mode::Together, true));
    world.addTool("look", {});
    world.addTool("draw", {});
    world.judgeSays = plan("reply", R"("tool_policy":"allow_list","allowed_tools":["draw"])");
    world.ask("在吗");
    ASSERT_EQ(world.request().tools.size(), 1U);
    EXPECT_TRUE(contains(world.request().tools[0], "draw"));
}

// 计划带着分寸时写进请求，紧跟在情境注记后面；没有计划就一句都没有
TEST(ReplyDecisionTest, TheSenseOfMeasureFollowsTheSituationNote)
{
    ReplyWorld world;
    ConversationScope scope;
    scope.speaker = kAsker;
    scope.historyOf = scope.personaOf = kAsker;
    ReplyConstraints measured;
    measured.maxCodepoints = 20;
    ReplyExtras extras;
    extras.situationNote = "\n\n情境注记。";
    world.parts.chat.reply(scope, "在吗", extras);
    extras.constraints = &measured;
    world.parts.chat.reply(scope, "在吗", extras);

    ASSERT_EQ(world.seen.chats.size(), 2U);
    EXPECT_FALSE(contains(world.seen.chats[0].system_prompt, "这一轮的分寸"));
    EXPECT_TRUE(contains(world.seen.chats[1].system_prompt,
                         "\n\n情境注记。\n\n[系统注] 这一轮的分寸：最多 20 个字符。"));
}

// 工具的终态结果不是她的话：长了、带记号也原样发出，不叫她重说
TEST(ReplyDecisionTest, WhatAToolAnswersIsNotCheckedAgainstTheLength)
{
    const std::string listed = "**第一条。** 第二条。第三条。第四条。";
    ToolResult result;
    result.model_content = listed;
    result.terminal = true;
    ReplyWorld world(judgedWiring(Mode::Together, true));
    world.addTool("look", result);
    world.chat = [](const ChatRequest &) { return callTool("look", "{}"); };

    world.ask("有哪些");

    EXPECT_EQ(world.seen.chats.size(), 1U);
    EXPECT_EQ(world.parts.sender.texts, Lines{listed});
    EXPECT_EQ(world.executions(), Lines{"queued|" + listed + "|"});
}

// 只发了一个 @：没有哪句可以点名回应
TEST(ReplyDecisionTest, BareAtHasNoLineToAnswerInTheTask)
{
    ReplyWorld world(judgedWiring(Mode::Together, true));
    world.message.handleMessage(world.at(""));
    EXPECT_EQ(world.lastWords(),
              "（对方只是@了你，没有附带任何文字）\n[系统注] 本轮任务：这一句是回答；一句以内。");
}

// 判定器给不出能用的计划：照没有计划时回复，只是记下原因
TEST(ReplyDecisionTest, UnusableJudgementFallsBackToTheUsualReply)
{
    ReplyWorld plain;
    plain.ask("在吗");
    ReplyWorld world(judgedWiring(Mode::Together, true));
    world.judgeSays = "";
    world.ask("在吗");
    EXPECT_EQ(world.request().system_prompt, plain.request().system_prompt);
    EXPECT_EQ(world.lastWords(), plain.lastWords());
    EXPECT_EQ(world.decisions(), Lines{"at_reply|8823|7|1|reply|judge_v2|judge_empty"});
    EXPECT_EQ(world.executions(), Lines{"queued|好|"});
}

// 她有拒绝的权利：不问主模型、什么都不发、不进会话，只留一条“跳过”
TEST(ReplyDecisionTest, EnforcedSilenceDoesNothingButRecordIt)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(judgedWiring(mode, true));
        world.judgeSays = plan("no_reply");
        world.teach("接话前先看清是谁在说");

        world.ask("在吗");

        EXPECT_EQ(world.events, Lines{"请判定器"});
        EXPECT_EQ(world.decisions(), Lines{"at_reply|8823|7|1|no_reply|judge_v2|"});
        EXPECT_EQ(world.executions(), Lines{"skipped||"});
        EXPECT_EQ(world.linkedExecutions(), "1");
        EXPECT_EQ(world.recalled(), nlohmann::json::object()) << "没请求主模型，就没有用到什么";
        EXPECT_TRUE(world.parts.store.loadAll(kAsker).empty());
        EXPECT_EQ(world.herLines(), Lines{});
        EXPECT_EQ(world.engagement.presenceOf(kGroup).answers, 0);
    }
}

// 计划要她回答，她没有开口
TEST(ReplyDecisionTest, SilenceAgainstThePlanIsMarked)
{
    ReplyWorld world(judgedWiring(Mode::Together, true));
    world.chat = [](const ChatRequest &) { return answer("[不回应]"); };
    world.ask("在吗");
    EXPECT_EQ(world.sent(), Lines{});
    EXPECT_EQ(world.executions(), Lines{"skipped|[不回应]|model_override:no_reply"});
}

TEST(ReplyDecisionTest, PrivateChatNeverAsksTheJudge)
{
    for (const bool enforce : {false, true})
    {
        ReplyWorld world(judgedWiring(Mode::Together, enforce));
        world.message.handleMessage(privateText(kAsker, "在吗"));
        EXPECT_EQ(world.events, (Lines{"正在输入→7", "请求模型", "发出"}));
        EXPECT_EQ(world.decisions(), Lines{"private_reply|0|7|0|reply|baseline_v2.4.1|"});
    }
}

// ---------- 记录关着 ----------

// 判定器和记录器都接了、生效也打开了，只要 affect 关着就和没接时一样
TEST(ReplyDecisionTest, NothingIsWrittenOrAskedWhileRecordingIsOff)
{
    for (const Mode mode : kAllModes)
        for (const bool enforce : {false, true})
        {
            if (mode == Mode::Continuous && enforce)
                continue; // 生效打开就不接连续上下文，见 ContinuousAtReplyTests
            SCOPED_TRACE(nameOf(mode) + (enforce ? "，生效" : "，影子"));
            Wiring bare = withMode(mode);
            bare.recorder = false;
            ReplyWorld plain(bare);
            plain.ask("在吗");
            Wiring wiring = judgedWiring(mode, enforce);
            wiring.affect = false;
            ReplyWorld world(wiring);
            world.ask("在吗");

            EXPECT_EQ(world.events, (Lines{"请求模型", "发出"}));
            EXPECT_FALSE(std::filesystem::exists(world.affectPath()));
            EXPECT_EQ(world.request().system_prompt, plain.request().system_prompt);
            EXPECT_EQ(world.lastWords(), plain.lastWords());
            EXPECT_EQ(world.sent(), plain.sent());
        }
}

// ---------- 用过的工具（#5） ----------

namespace
{
class AdminTool final : public Tool
{
public:
    std::string name() const override { return "admin_only"; }
    std::string description() const override { return "测试用"; }
    std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
    bool requiresAdmin() const override { return true; }
    ToolResult execute(const std::string &, const ToolContext &) override { return {}; }
};

// 依次回这几条
ScriptedPort::Chat oneByOne(std::vector<ChatResponse> script)
{
    return [script = std::move(script), next = std::size_t{0}](const ChatRequest &) mutable
    { return next < script.size() ? script[next++] : answer("好"); };
}

// 阿青说一句，她照 script 回。返回写下的 状态|偏差标记|用过的工具
Lines recordedAfter(bool inGroup, std::vector<ChatResponse> script)
{
    Wiring wiring;
    wiring.affect = true;
    ReplyWorld world(wiring);
    ToolResult found;
    found.model_content = "查到的正文";
    world.addTool("look", found);
    world.addTool("draw", failedToolResult("错误：画不出来的原因。"));
    ToolResult stopping;
    stopping.cancelled = true;
    world.addTool("slow", stopping);
    world.parts.tools.registerTool(std::make_unique<AdminTool>());
    world.chat = oneByOne(std::move(script));
    world.receive(inGroup ? world.at("在吗") : privateText(kAsker, "在吗"));

    for (const std::string &column : world.affectRows("SELECT tools_json FROM affect_executions;"))
        for (const std::string secret : {"查的词", "查到的正文", "原因"})
            EXPECT_FALSE(contains(column, secret)) << column;
    return world.affectRows("SELECT status, deviation_reason, tools_json FROM affect_executions;");
}

ChatResponse modelDown()
{
    ChatResponse response;
    response.code = 500;
    return response;
}
} // namespace

TEST(ToolsUsedTest, BothWaysOfBeingAskedRecordWhatSheUsed)
{
    const ChatResponse look = callTool("look", R"({"query":"查的词"})");
    const ChatResponse draw = callTool("draw", R"({"prompt":"查的词"})");
    const std::string looked = R"({"name":"look","result":"ok"})";
    for (const bool inGroup : {true, false})
    {
        SCOPED_TRACE(inGroup ? "被 @" : "私聊");
        EXPECT_EQ(recordedAfter(inGroup, {answer("好")}), Lines{"queued||[]"});
        EXPECT_EQ(recordedAfter(inGroup, {look, look, answer("好")}), Lines{"queued||[" + looked + "," + looked + "]"});
        EXPECT_EQ(recordedAfter(inGroup, {look, draw, answer("好")}),
                  Lines{"queued||[" + looked + R"(,{"name":"draw","result":"failed"}])"});
        EXPECT_EQ(recordedAfter(inGroup, {callTool("admin_only", "{}")}),
                  Lines{R"(queued||[{"name":"admin_only","result":"denied"}])"});
        EXPECT_EQ(recordedAfter(inGroup, {look, callTool("slow", "{}")}),
                  Lines{"skipped||[" + looked + R"(,{"name":"slow","result":"cancelled"}])"});
        EXPECT_EQ(recordedAfter(inGroup, {look, modelDown()}), Lines{"skipped|program_error|[" + looked + "]"});
    }
}

// 影子期先发后判，走的是另一段写法
TEST(ToolsUsedTest, ShadowKeepsThemToo)
{
    ReplyWorld world(judgedWiring(Mode::Together, false));
    world.addTool("look", {});
    world.chat = oneByOne({callTool("look", "{}"), answer("好")});
    world.ask("在吗");
    EXPECT_EQ(world.affectRows("SELECT deviation_reason, tools_json FROM affect_executions;"),
              Lines{R"(shadow|[{"name":"look","result":"ok"}])"});
}

// 照计划不回应：没请求模型，知道她没用工具
TEST(ToolsUsedTest, DecliningUsesNone)
{
    ReplyWorld world(judgedWiring(Mode::Together, true));
    world.judgeSays = plan("no_reply");
    world.ask("在吗");
    EXPECT_EQ(world.affectRows("SELECT tools_json FROM affect_executions;"), Lines{"[]"});
}
