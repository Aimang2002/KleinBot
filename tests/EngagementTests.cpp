#include <gtest/gtest.h>

#include "Affect/AffectOptions.h"
#include "Affect/BaselinePolicy.h"
#include "Affect/DecisionRecord.h"
#include "Affect/DecisionRecorder.h"
#include "Affect/DecisionStore.h"
#include "Affect/FactsCard.h"
#include "Affect/JudgePolicy.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/SwitchingPolicy.h"
#include "Perception/EngagementService.h"
#include "Perception/GroupContextService.h"
#include "Perception/GroupListService.h"
#include "Port/OutboundDelivery.h"
#include "Action/PersonCardAction.h"
#include "Action/WebToolGuidance.h"
#include "Memory/PersonCard.h"
#include "Message/ConversationReach.h"
#include "Protocol/OneBot/OneBotEventTranslator.h"
#include "Tool/ActionTool.h"
#include "Tool/ImageToolGuidance.h"
#include "Tool/LeaveTopicTool.h"
#include "Tool/SendVoiceTool.h"
#include "Tool/ToolContext.h"
#include "Tool/Tool.h"
#include "Tool/ToolRegistry.h"
#include "utils/Live.h"
#include "utils/LocalDate.h"

#include <algorithm>
#include <chrono>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include "FakeJoinedGroups.h"
#include "GroupCardFixture.h"
#include "LegacyKnowledgeSeed.h"

namespace
{
// 决策记录开着的 affect 配置：记录器每次读它的 enabled（配置实时生效 L2.c）
const Live<AffectOptions> &affectEnabled()
{
    static const Live<AffectOptions> live{AffectOptions{true}};
    return live;
}
} // namespace

namespace
{
class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-engage-XXXXXX";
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

class FakeSender : public MessageSenderPort
{
public:
    // texts 只收文本（既有断言按它数"她说了几句"）；deliveries 按序收全部投递
    // （含工具出站的图片），非文本不再 std::get 抛异常
    void deliver(OutboundDelivery delivery) override
    {
        if (const auto *text = std::get_if<TextMessage>(&delivery.message))
            texts.push_back(text->content);
        deliveries.push_back(std::move(delivery));
        if (onDeliver)
            onDeliver(deliveries.back());
    }
    std::vector<std::string> texts;
    std::vector<OutboundDelivery> deliveries;
    std::function<void(const OutboundDelivery &)> onDeliver; // 投递的当下再做点什么
};

GroupMessageRecord record(std::uint64_t group, std::uint64_t qq, const std::string &nickname,
                          const std::string &text, std::int64_t ts,
                          bool mentionsBot = false, bool isSelf = false)
{
    GroupMessageRecord value;
    value.groupId = group;
    value.userId = qq;
    value.nickname = nickname;
    value.text = text;
    value.timestamp = ts;
    value.mentionsBot = mentionsBot;
    value.isSelf = isSelf;
    return value;
}

ChatResponse sayResponse(const std::string &text)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "tool_calls";
    response.tool_calls.push_back({"call-1", "group_say",
                                   R"({"text":")" + text + R"("})"});
    return response;
}

ChatResponse passResponse()
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "stop";
    return response;
}

ChatResponse leaveResponse(const std::string &reason, const std::string &finalText = {})
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "tool_calls";
    response.tool_calls.push_back(
        {"call-1", "leave_topic",
         R"({"reason":")" + reason + R"(", "final_text":")" + finalText + R"("})"});
    return response;
}

// 不调工具、直接写了一段文字：主动轮里这不是她说出口的话，按沉默处理（L3 护栏）
ChatResponse bareTextResponse(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "stop";
    response.content = content;
    return response;
}

struct Harness
{
    TemporaryDirectory directory;
    std::unique_ptr<GroupContextStore> store;
    std::unique_ptr<FakeSender> sender;
    Live<AffectOptions> affect{AffectOptions{}};
    Live<BotIdentity> identity; // 服务持活值（配置实时生效 L2.d）
    std::unique_ptr<EngagementService> service;
    std::int64_t now = 1'000'000;
    std::vector<std::uint64_t> submittedTurns; // 收下的提交
    int refusedSubmits = 0;                    // 接下来几次提交当作队列满了，不收
    std::function<void()> duringModelCall;     // 下一次主模型调用中间发生的事，只用一次
    std::vector<ChatResponse> turnResponses; // 依次弹出；空则默认 pass
    std::vector<std::string> agentContracts; // 主 Agent 每次请求的 system 注记
    std::vector<std::vector<ChatMessage>> agentHistories;
    std::vector<std::vector<std::string>> agentSchemas; // 主 Agent 每次请求的工具表
    std::vector<std::string> agentConversations;         // 主 Agent 每次请求带的会话标识
    std::vector<std::string> workerSystems; // 杂务模型调用记录
    std::vector<std::string> workerUsers;

    explicit Harness(BotIdentity bot = {987654321, 123456789, "Klein"})
        : store(std::make_unique<GroupContextStore>(directory.path() + "/conversation.db")),
          sender(std::make_unique<FakeSender>()),
          identity(bot),
          service(std::make_unique<EngagementService>(
              identity, store.get(), affect, sender.get(), [this] { return now; }))
    {
        service->setSubmitTurn(
            [this](std::uint64_t group)
            {
                if (refusedSubmits > 0)
                {
                    --refusedSubmits;
                    return false;
                }
                submittedTurns.push_back(group);
                return true;
            });
        // 与组合根一致：她的出站经 recorder 入群缓冲（GroupContextService::recordOutbound
        // 的最小等价物，只管入库；她这句算应答还是主动由会话轮自己记，ADR-024）
        service->setOutboundRecorder(
            [this, bot](std::uint64_t group, const OutboundMessage &message,
                        const std::string &correlationId)
            {
                GroupMessageRecord self;
                self.groupId = group;
                self.userId = bot.id;
                self.nickname = bot.name;
                const auto *text = std::get_if<TextMessage>(&message);
                self.text = text != nullptr ? text->content : std::string("[图片]");
                self.timestamp = now;
                self.isSelf = true;
                self.correlationId = correlationId;
                store->append(self);
            });
        service->setMainAgent(
            [this](const std::string &contract, const std::vector<ChatMessage> &history,
                   const std::vector<std::string> &schemas, const std::string &conversationId)
            {
                agentConversations.push_back(conversationId);
                agentContracts.push_back(contract);
                agentHistories.push_back(history);
                agentSchemas.push_back(schemas);
                if (const auto happening = std::exchange(duringModelCall, nullptr))
                    happening();
                if (turnResponses.empty())
                    return passResponse();
                ChatResponse response = turnResponses.front();
                turnResponses.erase(turnResponses.begin());
                return response;
            });
        service->setWorker(
            [this](const std::string &system, const std::string &user, const std::string &)
            {
                workerSystems.push_back(system);
                workerUsers.push_back(user);
                return std::string{};
            });
    }

    void feed(std::uint64_t group, const std::string &text, std::int64_t ts,
              bool mentionsBot = false, bool atMentioned = false)
    {
        GroupMessageRecord value = record(group, 42, "小白", text, ts, mentionsBot);
        store->append(value);
        service->onGroupMessage(value, atMentioned);
    }

    // 像群 lane 那样把收下的提交逐个跑完，跑的时候新来的接在后面
    void runQueued()
    {
        while (!submittedTurns.empty())
        {
            const std::uint64_t group = submittedTurns.front();
            submittedTurns.erase(submittedTurns.begin());
            service->runTurn(group);
        }
    }

    // 指定发言人（在场账本按人数算份额）
    void feedFrom(std::uint64_t group, std::uint64_t qq, const std::string &text, std::int64_t ts,
                  bool mentionsBot = false, bool atMentioned = false)
    {
        GroupMessageRecord value = record(group, qq, "群友" + std::to_string(qq), text, ts, mentionsBot);
        store->append(value);
        service->onGroupMessage(value, atMentioned);
    }

    void feedRaw(std::uint64_t group, const std::string &text, std::int64_t ts)
    {
        GroupMessageRecord value = record(group, 42, "小白", text, ts);
        store->append(value); // 只入库不喂会话（构造超窗口材料用）
    }

    // affect.enforce 是活值（配置实时生效 L1.f）：测试经它切换影子期 / 生效期
    void setEnforce(bool enforce)
    {
        AffectOptions options = *affect.get();
        options.enforce = enforce;
        affect.set(options);
    }
};

std::string repeatUtf8(const std::string &unit, int times)
{
    std::string text;
    for (int index = 0; index < times; ++index)
        text += unit;
    return text;
}
} // namespace

// 定案判定（group_say / leave_topic / 未知工具 / 裸文本）的单测在 EngagementTurnTests.cpp

TEST(EngagementSessionTest, AtActivationMergesIntoLiveSession)
{
    Harness harness;
    harness.service->onAtActivated(8823, "周末去哪玩");
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->state, EngagementState::Active);
    EXPECT_EQ(session->topicLine, "周末去哪玩");
    EXPECT_NE(session->wanted, TurnReason::NameEntry) << "@ 激活无入场轮";

    // 会话存活期间的再次 @：并入会话（不重置轮次计数，防硬后盖被绕过）
    harness.now += 60;
    harness.service->onAtActivated(8823, "换个话题");
    auto merged = harness.service->sessionOf(8823);
    ASSERT_TRUE(merged.has_value());
    EXPECT_EQ(merged->topicLine, "周末去哪玩") << "不重建会话";
    EXPECT_EQ(merged->startTs, 1'000'000);
    EXPECT_EQ(merged->lastActivityTs, harness.now);
}

TEST(EngagementSessionTest, EndedSessionRetainedThenSweptAfterRetention)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题A");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(leaveResponse("聊完了"));
    harness.service->runTurn(8823);
    auto ended = harness.service->sessionOf(8823);
    ASSERT_TRUE(ended.has_value());
    EXPECT_EQ(ended->state, EngagementState::Ended);
    EXPECT_EQ(ended->endReason, "聊完了");

    // 保留期内不清理
    harness.now += 1 * 60 * 60;
    harness.service->pump(harness.now);
    EXPECT_TRUE(harness.service->sessionOf(8823).has_value());

    // 保留期满：pump 清扫
    harness.now += 2 * 60 * 60;
    harness.service->pump(harness.now);
    EXPECT_FALSE(harness.service->sessionOf(8823).has_value());
}

TEST(EngagementSessionTest, NewActivationReplacesEndedSessionImmediately)
{
    Harness harness;
    harness.service->onAtActivated(8823, "早上的话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(leaveResponse("结束"));
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);

    // 保留期内稍后再触发：旧上下文立刻让位
    harness.now += 1 * 60 * 60;
    harness.service->onAtActivated(8823, "下午的新话题");
    auto session = harness.service->sessionOf(8823);
    ASSERT_EQ(session->state, EngagementState::Active);
    EXPECT_EQ(session->topicLine, "下午的新话题");
}

TEST(EngagementSessionTest, TurnSpeakDeliversRecordsAndCounts)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "第一句", harness.now);
    harness.feed(8823, "第二句", harness.now + 1);
    harness.feed(8823, "第三句", harness.now + 2);
    harness.turnResponses.push_back(sayResponse("我来插一句"));
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "我来插一句");
    auto session = harness.service->sessionOf(8823);
    EXPECT_EQ(session->turnCount, 1);
    EXPECT_EQ(session->consecutivePasses, 0);
    // 她的发言也进了群内容库（isSelf）
    bool foundSelf = false;
    for (const GroupMessageRecord &entry : harness.store->snapshot(8823))
        foundSelf = foundSelf || (entry.isSelf && entry.text == "我来插一句");
    EXPECT_TRUE(foundSelf);
}

// 2026-11-21 部署者定规：跟不跟由她定——连续沉默只计数进情境卡，不再强制收场；
// 会话只因群内沉寂、消息量上限或她自己离场结束
TEST(EngagementSessionTest, ConsecutivePassesNoLongerEndSession)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    for (int index = 0; index < 4; ++index)
        harness.turnResponses.push_back(passResponse());
    for (int index = 0; index < 4; ++index)
        harness.service->runTurn(8823);
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Active);
    EXPECT_EQ(harness.service->sessionOf(8823)->consecutivePasses, 4);
    harness.now += 10 * 60;
    harness.service->pump(harness.now);
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
    EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "话题沉寂");
}

// 主动轮没调工具、直接写了一段文字（线上见过"（没有说话，继续留意后续）"）：不是她说出口的话。
// 不投递、不进群缓冲、不开追问窗口，按一拍沉默计；提名字入场轮里同样等于"不接"，直接收场
TEST(EngagementSessionTest, BareTextTurnStaysSilent)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(bareTextResponse("（没有说话，继续留意后续）"));
    harness.service->runTurn(8823);

    EXPECT_TRUE(harness.sender->deliveries.empty()) << "没有任何消息被投递";
    for (const GroupMessageRecord &entry : harness.store->snapshot(8823))
        EXPECT_FALSE(entry.isSelf) << "旁白不进群缓冲";
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->state, EngagementState::Active);
    EXPECT_EQ(session->consecutivePasses, 1);
    EXPECT_EQ(session->turnCount, 0);
    EXPECT_EQ(session->lastSpeakTs, 0) << "没开口，不开追问窗口";

    // 连续三拍都没调工具（哪怕写的像一句正常的话）：与沉默一样只计数，会话不因此收场（2026-11-21）
    harness.turnResponses.push_back(bareTextResponse("（等对方回答，这一拍不出声）"));
    harness.turnResponses.push_back(bareTextResponse("那我说一句"));
    harness.service->runTurn(8823);
    harness.service->runTurn(8823);
    EXPECT_TRUE(harness.sender->deliveries.empty());
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Active);
    EXPECT_EQ(harness.service->sessionOf(8823)->consecutivePasses, 3);

    // 提名字入场轮：裸文本 = 她没接，与沉默一样直接收场
    harness.now += 5;
    harness.feed(8824, "克莱茵这个名字挺好听", harness.now, true);
    ASSERT_EQ(harness.submittedTurns.size(), 1U);
    harness.turnResponses.push_back(bareTextResponse("（只是在聊我，不出声）"));
    harness.service->runTurn(8824);
    EXPECT_TRUE(harness.sender->deliveries.empty());
    EXPECT_EQ(harness.service->sessionOf(8824)->state, EngagementState::Ended);
    EXPECT_EQ(harness.service->sessionOf(8824)->endReason, "提名字自决：不接");
}

// group_say 只带空白（行为未变）：不投递，按一拍沉默计
TEST(EngagementSessionTest, BlankGroupSayCountsAsPass)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sayResponse("  "));
    harness.service->runTurn(8823);

    EXPECT_TRUE(harness.sender->deliveries.empty());
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->state, EngagementState::Active);
    EXPECT_EQ(session->consecutivePasses, 1);
    EXPECT_EQ(session->turnCount, 0);
    EXPECT_EQ(session->lastSpeakTs, 0);
}

TEST(EngagementSessionTest, LeaveWithFinalTextDeliversThenEnds)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(leaveResponse("话题翻页了", "那我先潜水了"));
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "那我先潜水了");
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
}

TEST(EngagementSessionTest, MessageCapForcesEndWithoutModelCall)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题"); // messagesSeen = 0

    // 299 条群消息，每条后跟一轮发言
    for (int index = 0; index < 299; ++index)
    {
        harness.feed(8823, "群聊" + std::to_string(index), harness.now + index);
        harness.turnResponses.push_back(sayResponse("第" + std::to_string(index) + "句"));
        harness.service->runTurn(8823);
    }
    ASSERT_EQ(harness.service->sessionOf(8823)->messagesSeen, 299);
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Active);
    EXPECT_EQ(harness.sender->texts.size(), 299U);

    // 第 300 条到量：pump 硬后盖强制收场，不再调模型
    harness.turnResponses.push_back(sayResponse("多余的一句"));
    harness.feed(8823, "压垮的最后一根稻草", harness.now + 299);
    harness.service->pump(harness.now + 299);
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
    EXPECT_EQ(harness.sender->texts.size(), 299U) << "超限不发言";
    ASSERT_EQ(harness.turnResponses.size(), 1U) << "超限不消费模型响应";
}


TEST(EngagementSessionTest, PumpEnforcesInactivityBackstop)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");

    harness.now += 11 * 60;
    harness.service->pump(harness.now);
    EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "话题沉寂");
}


TEST(EngagementSessionTest, LullAccumulatedMessagesTriggerTurn)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    for (int i = 0; i < 5; ++i)
        harness.feed(8823, "消息" + std::to_string(i), harness.now + i);
    harness.now += 90; // 跨过 75s 轮次节流 + 4s lull（最后消息在 now+4）
    harness.service->pump(harness.now);
    ASSERT_FALSE(harness.submittedTurns.empty());
    EXPECT_EQ(harness.submittedTurns.back(), 8823U);
}

TEST(EngagementSessionTest, LullTurnsHourlyCapStopsChattyFollowUps)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    // 小时内连续 8 个 lull 轮都放行
    for (int round = 0; round < 8; ++round)
    {
        for (int i = 0; i < 5; ++i)
            harness.feed(8823, "消息" + std::to_string(round) + "-" + std::to_string(i), harness.now);
        harness.now += 90;
        harness.service->pump(harness.now);
        harness.service->runTurn(8823);
    }
    EXPECT_EQ(harness.submittedTurns.size(), 8U);
    // 第 9 次：消息量够、节流已过，但撞每小时帽不再触发（回得太勤是最大观感杀手）
    for (int i = 0; i < 5; ++i)
        harness.feed(8823, "再来", harness.now);
    harness.now += 90;
    harness.service->pump(harness.now);
    EXPECT_EQ(harness.submittedTurns.size(), 8U) << "每小时帽拦截第 9 个 lull 轮";
}

// 追问窗口不接 @ 她的消息（@ 路径会回答，否则双回）；她经 @ 路径开口后同样打开窗口
TEST(EngagementSessionTest, FollowUpWindowSkipsAtMessagesAndOpensAfterAtReply)
{
    Harness harness;
    harness.service->onAtActivated(8823, "在吗");
    harness.service->onAtAnswered(8823); // 她经 @ 路径回了一句（问了个问题）
    harness.submittedTurns.clear();

    // 对方不引用不点名地回答 → 追问窗口给她一轮
    harness.now += 10;
    harness.feed(8823, "崩三前瞻主持人", harness.now);
    harness.now += 5;
    harness.service->pump(harness.now);
    ASSERT_EQ(harness.submittedTurns.size(), 1U);
    harness.service->runTurn(8823);

    // 接着有人 @ 她：归 @ 路径，追问窗口不再起轮
    harness.now += 5;
    harness.feed(8823, "@Klein 懂了吗", harness.now, true, true);
    harness.now += 5;
    harness.service->pump(harness.now);
    EXPECT_EQ(harness.submittedTurns.size(), 1U) << "@ 消息不触发追问轮，防双回";

    // 之后一条普通消息又可以触发（仍在窗口与每次开口 2 轮的预算内）
    harness.now += 5;
    harness.feed(8823, "就那个lulu", harness.now);
    harness.now += 5;
    harness.service->pump(harness.now);
    EXPECT_EQ(harness.submittedTurns.size(), 2U);
}

TEST(EngagementSessionTest, FollowUpWindowTriggersTurnAfterHerSpeech)
{
    // 2026-10-30 21:31 现场的反面：她问"lulu是谁？"，群友不引用、不点名地答一句——
    // 此前要攒满 5 条 + 75s 节流才轮得到她。追问窗口里 1 条新消息 + 4s 静默就给她一轮
    //（资源预算；接不接仍由她在轮内决定）
    Harness harness;
    harness.service->onAtActivated(8823, "崩三前瞻");
    harness.feed(8823, "主持人lulu", harness.now);
    harness.turnResponses.push_back(sayResponse("lulu是谁？"));
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.service->sessionOf(8823)->lastSpeakTs, harness.now);
    EXPECT_EQ(harness.service->sessionOf(8823)->followUpTurnsUsed, 0);
    ASSERT_TRUE(harness.submittedTurns.empty());

    // 群友答了一句（没引用、没提名字）：还没静默不提交，静默 4s 后一个追问轮
    harness.now += 3;
    harness.feed(8823, "崩三前瞻主持人", harness.now);
    harness.now += 2;
    harness.service->pump(harness.now);
    EXPECT_TRUE(harness.submittedTurns.empty()) << "还在说，没到静默";
    harness.now += 3;
    harness.service->pump(harness.now);
    ASSERT_EQ(harness.submittedTurns.size(), 1U) << "1 条新消息就够（lull 路径要 5 条 + 75s）";
    EXPECT_EQ(harness.submittedTurns.back(), 8823U);
    EXPECT_EQ(harness.service->sessionOf(8823)->followUpTurnsUsed, 1);
    harness.service->pump(harness.now + 3);
    EXPECT_EQ(harness.submittedTurns.size(), 1U) << "同一批消息不重复提交";
    harness.service->runTurn(8823); // 默认 pass：她选择先不说
    EXPECT_EQ(harness.service->sessionOf(8823)->consecutivePasses, 1) << "沉默的追问轮照常计 pass";

    // 又一条：第二个追问轮
    harness.now += 1;
    harness.feed(8823, "就是那个小尬剧的主持", harness.now);
    harness.now += 5;
    harness.service->pump(harness.now);
    ASSERT_EQ(harness.submittedTurns.size(), 2U);
    EXPECT_EQ(harness.service->sessionOf(8823)->followUpTurnsUsed, 2);
    harness.service->runTurn(8823); // pass

    // 第三条：本次开口的追问预算（2 轮）用完
    harness.now += 1;
    harness.feed(8823, "她去崩铁了", harness.now);
    harness.now += 5;
    harness.service->pump(harness.now);
    EXPECT_EQ(harness.submittedTurns.size(), 2U) << "每次开口至多 2 个追问轮";

    // 她再开口（被点名后回应）：追问预算归零
    harness.now += 1;
    harness.feed(8823, "Klein 懂了没", harness.now, true);
    ASSERT_EQ(harness.submittedTurns.size(), 3U) << "点名路径照常立即提交";
    harness.turnResponses.push_back(sayResponse("你是说崩三前瞻主持人去崩铁了？"));
    harness.service->runTurn(8823);
    EXPECT_EQ(harness.service->sessionOf(8823)->followUpTurnsUsed, 0);
    EXPECT_EQ(harness.service->sessionOf(8823)->lastSpeakTs, harness.now);
    const std::int64_t spokeAt = harness.now;

    harness.now += 2;
    harness.feed(8823, "对", harness.now);
    harness.now += 5;
    harness.service->pump(harness.now);
    ASSERT_EQ(harness.submittedTurns.size(), 4U) << "再开口后追问窗口重开";
    harness.service->runTurn(8823); // pass

    // 窗口过期（开口后 >120s）：1 条新消息不再触发
    harness.now = spokeAt + 116;
    harness.feed(8823, "lulu人挺好的", harness.now);
    harness.now = spokeAt + 121;
    harness.service->pump(harness.now);
    EXPECT_EQ(harness.submittedTurns.size(), 4U) << "窗口外回到 lull 路径（要 5 条）";
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Active);
}

TEST(EngagementSessionTest, FollowUpDoesNotConsumeLullHourlyCap)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sayResponse("这是啥？"));
    harness.service->runTurn(8823);
    const std::int64_t spokeAt = harness.now;

    // 窗口内同时满足 lull（5 条、节流已过、静默）与追问：只提交一轮（追问），
    // 不进 lull 每小时帽
    for (int i = 0; i < 5; ++i)
        harness.feed(8823, "群友" + std::to_string(i), spokeAt + 80 + i);
    harness.now = spokeAt + 90;
    harness.service->pump(harness.now);
    ASSERT_EQ(harness.submittedTurns.size(), 1U) << "追问已提交则本拍跳过 lull";
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->followUpTurnsUsed, 1);
    EXPECT_EQ(session->recentTurnTs.countAt(harness.now), 0U) << "追问轮不计 lull 每小时帽";
    harness.service->runTurn(8823); // pass

    // 窗口外：lull 照常工作并记入每小时帽
    for (int i = 0; i < 5; ++i)
        harness.feed(8823, "后来" + std::to_string(i), spokeAt + 200 + i);
    harness.now = spokeAt + 210;
    harness.service->pump(harness.now);
    ASSERT_EQ(harness.submittedTurns.size(), 2U);
    session = harness.service->sessionOf(8823);
    EXPECT_EQ(session->recentTurnTs.countAt(harness.now), 1U);
    EXPECT_EQ(session->followUpTurnsUsed, 1) << "lull 轮不动追问预算";
}

TEST(EngagementContextTest, MoodLineUpdatesEveryThreeSpeaksAndFeedsMaterial)
{
    Harness harness;
    harness.service->setWorker([](const std::string &, const std::string &, const std::string &)
                               { return "有点困但来劲\n"; });
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "群友开场", harness.now); // 快照非空，runTurn 才会装配材料
    for (int round = 1; round <= 4; ++round)
    {
        harness.turnResponses.push_back(sayResponse("第" + std::to_string(round) + "句话"));
        harness.service->runTurn(8823);
    }
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->moodLine, "有点困但来劲") << "第 3 轮后更新，去首尾空白";
    // 第 4 轮材料置顶注入情绪基调（跨轮惯性）
    ASSERT_FALSE(harness.agentHistories.empty());
    EXPECT_NE(harness.agentHistories.back().front().content.find("有点困但来劲"),
              std::string::npos);
}

// 会话轮、情绪基调与压缩都标明是哪个群的会话（用量统计用），标识本身不进请求
TEST(EngagementContextTest, ModelCallsCarryTheConversationIdOutsideTheRequest)
{
    Harness harness;
    harness.service->setConversationIdOf([](ConversationKind kind, std::uint64_t number)
                                         { return (kind == ConversationKind::Multi ? "多人-" : "一对一-") +
                                                  std::to_string(number); });
    std::vector<std::string> workerConversations;
    harness.service->setWorker(
        [&workerConversations](const std::string &, const std::string &, const std::string &conversationId)
        {
            workerConversations.push_back(conversationId);
            return "有点困但来劲";
        });
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "群友开场", harness.now);
    for (int round = 1; round <= 3; ++round)
    {
        harness.turnResponses.push_back(sayResponse("第" + std::to_string(round) + "句话"));
        harness.service->runTurn(8823);
    }

    EXPECT_EQ(harness.agentConversations, (std::vector<std::string>(3, "多人-8823")));
    EXPECT_EQ(workerConversations, (std::vector<std::string>{"多人-8823"})) << "第 3 轮后的情绪基调";
    for (const std::string &contract : harness.agentContracts)
        EXPECT_EQ(contract.find("多人-8823"), std::string::npos);
    for (const std::vector<ChatMessage> &history : harness.agentHistories)
        for (const ChatMessage &message : history)
            EXPECT_EQ(message.content.find("多人-8823"), std::string::npos);
}

// 预算内的材料里，情绪基调那一行只出现一次（曾经在这个分支被加了两遍）
TEST(EngagementContextTest, MoodLineAppearsOnceInTheMaterial)
{
    Harness harness;
    harness.service->setWorker([](const std::string &, const std::string &, const std::string &) { return "有点困但来劲"; });
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "群友开场", harness.now);
    for (int round = 1; round <= 4; ++round)
    {
        harness.turnResponses.push_back(sayResponse("第" + std::to_string(round) + "句话"));
        harness.service->runTurn(8823);
    }
    ASSERT_FALSE(harness.agentHistories.empty());
    const std::string &material = harness.agentHistories.back().front().content;
    const std::string marker = "你现在的情绪基调";
    const std::size_t first = material.find(marker);
    ASSERT_NE(first, std::string::npos);
    EXPECT_EQ(material.find(marker, first + marker.size()), std::string::npos) << "基调只置顶一次";
}

// 会话轮的规定里不再把话往短推（WP4）：跟着群里的长度与语气走这半句保留，
// group_say 的参数说明不再写“简短”。被叫到时那句“该退场了就 leave_topic 简短说明”说的是离场留言，不在此列
TEST(EngagementContextTest, TurnContractNoLongerPushesTowardsShortLines)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "群友开场", harness.now);
    harness.turnResponses.push_back(sayResponse("嗯"));
    harness.service->runTurn(8823);
    ASSERT_FALSE(harness.agentContracts.empty());
    const std::string &note = harness.agentContracts.back();
    EXPECT_EQ(note.find("短反应都比一本正经的长句更像真人"), std::string::npos);
    EXPECT_NE(note.find("群里大家怎么说话，你就差不多怎么说（长度、语气）。"), std::string::npos);
    ASSERT_FALSE(harness.agentSchemas.empty());
    bool sawSay = false;
    for (const std::string &schema : harness.agentSchemas.back())
        if (schema.find("\"group_say\"") != std::string::npos)
        {
            sawSay = true;
            EXPECT_NE(schema.find("要说的那句话本身，口语、自然\""), std::string::npos);
            EXPECT_EQ(schema.find("简短"), std::string::npos);
        }
    EXPECT_TRUE(sawSay);
}

TEST(EngagementSessionTest, AddressPendingTriggersImmediateTurn)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    const std::size_t before = harness.submittedTurns.size();
    harness.feed(8823, "Klein 你觉得呢", harness.now + 5, true);
    ASSERT_EQ(harness.submittedTurns.size(), before + 1);
    EXPECT_EQ(harness.service->sessionOf(8823)->wanted, TurnReason::Address);
}

TEST(EngagementSessionTest, AtMentionWhileActiveIsActivityNotAddress)
{
    // @ 的回答由 Message 的既有路径给出；会话只记活动，不再自己也回一句（2026-10-28 修复双回复）
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    const std::size_t before = harness.submittedTurns.size();
    harness.feed(8823, "@Klein 你觉得呢", harness.now + 5, true, true);
    EXPECT_EQ(harness.submittedTurns.size(), before);
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_FALSE(session->wanted.has_value());
    EXPECT_EQ(session->lastActivityTs, harness.now + 5) << "@ 仍算会话活动";
    EXPECT_EQ(session->newMessagesSinceTurn, 1);
}

TEST(EngagementSessionTest, NameActivationFuseLimitsRate)
{
    Harness harness;
    const std::int64_t firstActivation = harness.now;
    // 最小间隔：首个提名字开会话；她离场后 60s 内再提名字被激活预算拦下
    harness.feed(8823, "Klein 在吗", harness.now, true);
    ASSERT_EQ(harness.submittedTurns.size(), 1U);
    harness.turnResponses.push_back(leaveResponse("只是顺口提到"));
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);

    harness.now += 10;
    harness.feed(8823, "Klein 呢", harness.now, true);
    EXPECT_EQ(harness.submittedTurns.size(), 1U) << "60s 内被最小间隔拦下";
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended)
        << "被拦下不开新会话";

    // 每小时上限：间隔 61s 反复提名字、每次她都离场，小时内至多 6 次激活
    for (int round = 1; round < 6; ++round)
    {
        harness.now += 61;
        harness.feed(8823, "Klein 第" + std::to_string(round) + "次", harness.now, true);
        ASSERT_EQ(harness.submittedTurns.size(), static_cast<std::size_t>(round + 1));
        ASSERT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Active);
        harness.turnResponses.push_back(leaveResponse("没在叫我"));
        harness.service->runTurn(8823);
        ASSERT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
    }
    harness.now += 61;
    harness.feed(8823, "Klein 第七次", harness.now, true);
    EXPECT_EQ(harness.submittedTurns.size(), 6U) << "小时内第 7 次被每小时上限拦下";
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);

    // 滑动窗口滑过首次激活：恢复放行
    harness.now = firstActivation + 60 * 60;
    harness.feed(8823, "Klein 回来了吗", harness.now, true);
    EXPECT_EQ(harness.submittedTurns.size(), 7U);
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Active);
}

TEST(EngagementSessionTest, NameMentionActivatesSessionAndSubmitsEntryTurn)
{
    // 2026-10-31 真机：别名点名"克莱茵在吗"经判定器误读被吞。现在提名字直接开会话
    // 进入场轮，由她本人读现场判断，不经杂务模型
    Harness harness;
    harness.feed(8823, "原神深渊怎么打", harness.now);
    harness.feed(8823, "克莱茵在吗", harness.now + 1, true);

    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->state, EngagementState::Active);
    EXPECT_EQ(session->wanted, TurnReason::NameEntry) << "入场轮待执行";
    EXPECT_EQ(session->topicLine, "克莱茵在吗");
    ASSERT_EQ(harness.submittedTurns.size(), 1U);
    EXPECT_EQ(harness.submittedTurns.front(), 8823U);
    EXPECT_TRUE(harness.workerSystems.empty()) << "激活不调杂务模型";

    // 入场轮：请求里告诉她提到她的是哪一句；她选了说话
    harness.turnResponses.push_back(sayResponse("在的，怎么了"));
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.agentHistories.size(), 1U);
    const std::string &ask = harness.agentHistories.front().back().content;
    EXPECT_NE(ask.find("提到你的那句是：「克莱茵在吗」"), std::string::npos);
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "在的，怎么了");
    EXPECT_NE(harness.service->sessionOf(8823)->wanted, TurnReason::NameEntry) << "入场轮执行后标记清除";
    EXPECT_TRUE(harness.workerSystems.empty());
}

TEST(EngagementSessionTest, ActiveSessionMergesMentionsInsteadOfReactivation)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    const std::int64_t startBefore = harness.service->sessionOf(8823)->startTs;
    const std::size_t turnsBefore = harness.submittedTurns.size();
    // 会话存活期间提名字：并入会话（点名触发轮次），不重新激活、不出入场轮
    harness.now += 5;
    harness.feed(8823, "Klein 你怎么看", harness.now, true);
    EXPECT_EQ(harness.submittedTurns.size(), turnsBefore + 1);
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->wanted, TurnReason::Address);
    EXPECT_NE(session->wanted, TurnReason::NameEntry);
    EXPECT_EQ(session->startTs, startBefore);
}

TEST(EngagementSessionTest, AtAnswerResetsPassCounterAndBeat)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(passResponse());
    harness.service->runTurn(8823);
    EXPECT_EQ(harness.service->sessionOf(8823)->consecutivePasses, 1);

    // 她经 @ 路径回答：重置节拍，账本记一句应答（不占份额）
    harness.now += 30;
    harness.service->onAtAnswered(8823);
    EXPECT_EQ(harness.service->sessionOf(8823)->consecutivePasses, 0);
    const affect::PresenceView presence = harness.service->presenceOf(8823);
    EXPECT_EQ(presence.answers, 1);
    EXPECT_EQ(presence.unprompted, 0);
}

// ===== 在场账本（ADR-024）：发言份额、两条路径共用的离场 =====

// 份额只记账不做门（2026-11-21）：她开口之后追问窗口照常给她一轮，账本里的数字交给判定器
TEST(EngagementPresenceTest, ShareIsBookkeepingNotAGate)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    // 三个人各说一句：平均每人 1 条，她至多主动说 1 条
    harness.feedFrom(8823, 1, "甲", harness.now);
    harness.feedFrom(8823, 2, "乙", harness.now + 1);
    harness.feedFrom(8823, 3, "丙", harness.now + 2);
    harness.now += 3;
    harness.turnResponses.push_back(sayResponse("我也说一句"));
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.service->presenceOf(8823).unprompted, 1);
    harness.submittedTurns.clear();

    // 追问窗口里又有人说话：账本上她的主动份额已经用完，但那只是账，不是门——照常给她一轮，
    // 要不要再说由她看着情境卡里的数定
    harness.now += 2;
    harness.feedFrom(8823, 1, "甲又说", harness.now);
    harness.now += 5;
    harness.service->pump(harness.now);
    ASSERT_EQ(harness.submittedTurns.size(), 1U) << "份额只记账，不拦轮次";
    const affect::PresenceView presence = harness.service->presenceOf(8823);
    EXPECT_FALSE(presence.mayVolunteer) << "账本的算法没变，只是不再做门";
    EXPECT_EQ(presence.unprompted, 1);
    EXPECT_EQ(presence.othersMessages, 4);
    EXPECT_EQ(presence.otherSpeakers, 3);
}

// 2026-11-16 10:50：群友 @ 她“你退下吧”，她在 @ 回复里答应了，但这句回复重开了追问窗口、
// 预算归零，她 10 秒后又接着说。现在 @ 回复只记一句应答，不让主动开口的份额变多
TEST(EngagementPresenceTest, AnsweringAnAtNoLongerFeedsHerUnpromptedSpeech)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feedFrom(8823, 1, "甲", harness.now);
    harness.feedFrom(8823, 2, "乙", harness.now + 1);
    harness.feedFrom(8823, 3, "丙", harness.now + 2);
    harness.now += 3;
    harness.turnResponses.push_back(sayResponse("一句"));
    harness.service->runTurn(8823);
    harness.submittedTurns.clear();

    harness.now += 3;
    harness.feedFrom(8823, 1, "@Klein 你退下吧", harness.now, true, true);
    harness.service->onAtAnswered(8823); // 她经 @ 路径回了一句
    harness.now += 3;
    harness.feedFrom(8823, 2, "哈哈", harness.now);
    harness.now += 5;
    harness.service->pump(harness.now);
    // 2026-11-21 起份额不做门：追问轮照常提交；“你退下吧”之后要不要再说，由她看现场与账本的数定，
    // 真被请走时她有 step_back。账本里应答与主动仍分开记
    EXPECT_EQ(harness.submittedTurns.size(), 1U);
    const affect::PresenceView presence = harness.service->presenceOf(8823);
    EXPECT_EQ(presence.answers, 1);
    EXPECT_EQ(presence.unprompted, 1);
}

// 被请走（@ 回复路径的 leave_topic，step_back=true）：结束跟进；退场期内被 @ 只回答、
// 提名字不开会话；期满恢复
TEST(EngagementPresenceTest, StepBackEndsFollowingAndBlocksReengagementUntilItExpires)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feedFrom(8823, 1, "@Klein 你退下吧", harness.now, true, true);
    harness.service->leaveTopic(8823, true, "被请安静");
    auto ended = harness.service->sessionOf(8823);
    ASSERT_TRUE(ended.has_value());
    EXPECT_EQ(ended->state, EngagementState::Ended);
    EXPECT_EQ(ended->endReason, "被请安静");
    EXPECT_TRUE(harness.service->presenceOf(8823).withdrawn);
    harness.submittedTurns.clear();

    harness.now += 60;
    harness.service->onAtActivated(8823, "@Klein 每个月花多少钱");
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended)
        << "退场期内被 @：照常回答（Message 路径），不开始跟进";
    harness.now += 120;
    harness.feedFrom(8823, 2, "Klein 怎么不说话了", harness.now, true);
    EXPECT_TRUE(harness.submittedTurns.empty()) << "退场期内提名字不开会话";
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);

    harness.now += 30 * 60;
    EXPECT_FALSE(harness.service->presenceOf(8823).withdrawn);
    harness.service->onAtActivated(8823, "@Klein 回来吧");
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Active);
}

// 会话轮的离场动词与 @ 回复路径的工具同义：带 step_back 一样进入退场；不带只结束这次跟进
TEST(EngagementPresenceTest, LeaveVerbStepBackMatchesTheTool)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feedFrom(8823, 1, "Klein 你先别说了", harness.now, true); // 点名：被叫到的轮次
    ChatResponse stepBack;
    stepBack.code = 200;
    stepBack.finish_reason = "tool_calls";
    stepBack.tool_calls.push_back(
        {"call-1", "leave_topic", R"({"reason":"被请安静","final_text":"好","step_back":true})"});
    harness.turnResponses.push_back(stepBack);
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "好");
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
    affect::PresenceView presence = harness.service->presenceOf(8823);
    EXPECT_TRUE(presence.withdrawn);
    EXPECT_EQ(presence.answers, 1) << "被点名时说的最后一句是应答";
    EXPECT_EQ(presence.unprompted, 0);

    // 不带 step_back：只结束这次跟进，不进入退场（入场轮“不是在叫我”就是这样离场的）
    harness.service->onAtActivated(8824, "话题");
    harness.feedFrom(8824, 1, "现场消息", harness.now);
    harness.turnResponses.push_back(leaveResponse("聊完了"));
    harness.service->runTurn(8824);
    EXPECT_EQ(harness.service->sessionOf(8824)->state, EngagementState::Ended);
    EXPECT_FALSE(harness.service->presenceOf(8824).withdrawn);
}

// @ 回复路径的 leave_topic 工具：只在群聊开放、未接线不可用，落到同一个 leaveTopic
TEST(EngagementPresenceTest, AtPathLeaveToolIsGroupOnlyAndReachesTheSameLeave)
{
    Harness harness;
    auto owner = std::make_unique<LeaveTopicTool>();
    LeaveTopicTool &tool = *owner;
    ToolRegistry registry;
    registry.registerTool(std::move(owner));
    EXPECT_FALSE(tool.available()) << "未接线不可用";
    EXPECT_TRUE(registry.namesIn(ToolVenue::Group).empty());

    tool.bind([&harness](std::uint64_t groupId, bool stepBack, const std::string &reason)
              { harness.service->leaveTopic(groupId, stepBack, reason); });
    EXPECT_EQ(registry.namesIn(ToolVenue::Group), (std::vector<std::string>{"leave_topic"}));
    EXPECT_TRUE(registry.namesIn(ToolVenue::Private).empty()) << "私聊工具表里没有它";
    EXPECT_FALSE(LeaveTopicTool::guidanceText(GuidanceScene::Conversation).empty());
    EXPECT_TRUE(LeaveTopicTool::guidanceText(GuidanceScene::GroupTurn).empty());

    // 私聊里被调（模型臆造）：不动任何群
    harness.service->onAtActivated(8823, "话题");
    const ToolResult privateCall =
        tool.execute(R"({"reason":"x","step_back":true})", ToolContext{7, 0, std::string(), 0});
    EXPECT_NE(privateCall.model_content.find("私聊"), std::string::npos);
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Active);

    // 群里被请走
    const ToolResult groupCall = tool.execute(R"({"reason":"被请安静","step_back":true})",
                                              ToolContext{7, 0, std::string(), 8823});
    EXPECT_FALSE(groupCall.terminal) << "非终止：结果回灌后她照常写回复";
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
    EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "被请安静");
    EXPECT_TRUE(harness.service->presenceOf(8823).withdrawn);
}

namespace
{
// 定义在下面的决策记录测试段里（同一个匿名命名空间）
std::string judgeReply(const std::string &action);
} // namespace

// 2026-11-16 10:47–10:53 的事故回放（不含原文）：4 个群友约 6 分钟 25 条，她每次被给机会都开口。
// 此前靠发言份额做门压到 6 条；2026-11-21 部署者定规后份额只记账——程序不拦，账本里的数写进情境卡，
// 要不要再说由判定器替她定。这里只验证数字确实到了判定器手里
TEST(EngagementPresenceTest, IncidentReplayHandsTheShareToTheJudge)
{
    Harness harness;
    affect::DecisionStore store(harness.directory.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    std::vector<std::string> judgePrompts;
    affect::JudgePolicy judge(
        [&judgePrompts](const std::string &, const std::string &user)
        {
            judgePrompts.push_back(user);
            return judgeReply("group_say");
        },
        "judge-model");
    harness.service->setDecisionRecorder(&recorder);
    harness.service->setPolicy(&judge);

    harness.service->onAtActivated(8823, "说一段语音");
    harness.service->onAtAnswered(8823);
    const std::vector<std::uint64_t> speakers = {1, 1, 4, 1, 4, 1, 4, 1, 2, 1, 1, 4, 1,
                                                 4, 1, 4, 3, 1, 4, 1, 1, 1, 4, 2, 1};
    for (std::size_t index = 0; index < speakers.size(); ++index)
    {
        harness.now += 9;
        harness.feedFrom(8823, speakers[index], "群聊" + std::to_string(index), harness.now);
        harness.now += 5;
        const std::size_t before = harness.submittedTurns.size();
        harness.service->pump(harness.now);
        for (std::size_t turn = before; turn < harness.submittedTurns.size(); ++turn)
        {
            harness.turnResponses.push_back(sayResponse("我再补一句"));
            harness.service->runTurn(8823);
        }
    }
    const std::size_t said = harness.sender->texts.size();
    RecordProperty("said", static_cast<int>(said));
    EXPECT_GE(said, 3U) << "程序不再拦：每次被给机会她都说了";
    EXPECT_EQ(harness.service->presenceOf(8823).unprompted, static_cast<int>(said));
    ASSERT_FALSE(judgePrompts.empty());
    // 最后一轮的情境卡里有账本的数：她主动说了 said-1 句（本轮之前）、应答 1 句、别人 25 条、4 个人
    const std::string &last = judgePrompts.back();
    EXPECT_NE(last.find("\"unprompted_in_window\": " + std::to_string(said - 1)), std::string::npos) << last;
    EXPECT_NE(last.find("\"answers_in_window\": 1"), std::string::npos);
    EXPECT_NE(last.find("\"others_messages_in_window\": 25"), std::string::npos);
    EXPECT_NE(last.find("\"other_speakers_in_window\": 4"), std::string::npos);
}

// ===== 用语音说（2026-11-16）：会话轮的 send_voice 动词 =====

ChatResponse sendVoiceResponse(const std::string &text)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "tool_calls";
    response.tool_calls.push_back({"call-1", "send_voice", R"({"text":")" + text + R"("})"});
    return response;
}

// 语音可用时 send_voice 出现在会话轮工具表里；她用它说话 = 一次发言（计份额），
// 由同一个 send_voice 工具合成送达，语音带原话
TEST(EngagementVoiceTest, SendVoiceSpeaksThroughTheSameTool)
{
    Harness harness;
    Live<bool> globalVoice{true};
    ToolRegistry registry;
    registry.registerTool(std::make_unique<SendVoiceTool>(
        globalVoice, [](const std::string &) { return std::string("/tmp/kleinbot/v.wav"); },
        [] { return true; }));
    harness.service->setTools(&registry, {"send_voice"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "克莱茵用语音说句晚安吧", harness.now);
    harness.turnResponses.push_back(sendVoiceResponse("晚安"));
    harness.service->runTurn(8823);

    ASSERT_FALSE(harness.agentSchemas.empty());
    bool offered = false;
    for (const std::string &schema : harness.agentSchemas.front())
        offered = offered || schema.find("\"send_voice\"") != std::string::npos;
    EXPECT_TRUE(offered) << "语音可用时会话轮工具表里有 send_voice";

    ASSERT_EQ(harness.sender->deliveries.size(), 1U);
    const auto *voice = std::get_if<VoiceMessage>(&harness.sender->deliveries.front().message);
    ASSERT_NE(voice, nullptr);
    EXPECT_EQ(voice->transcript, "晚安");
    EXPECT_EQ(harness.service->sessionOf(8823)->turnCount, 1) << "用语音说也是一次发言";
    EXPECT_EQ(harness.service->presenceOf(8823).unprompted, 1);
}

// 语音被关：工具表里没有 send_voice；模型仍调用时按文字发出原话
TEST(EngagementVoiceTest, VoiceOffMeansNoVoiceVerbAndTextDelivery)
{
    Harness harness;
    Live<bool> globalVoice{false};
    ToolRegistry registry;
    registry.registerTool(std::make_unique<SendVoiceTool>(
        globalVoice, [](const std::string &) { return std::string("/tmp/kleinbot/v.wav"); },
        [] { return true; }));
    harness.service->setTools(&registry, {"send_voice"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sendVoiceResponse("晚安"));
    harness.service->runTurn(8823);

    ASSERT_FALSE(harness.agentSchemas.empty());
    for (const std::string &schema : harness.agentSchemas.front())
        EXPECT_EQ(schema.find("\"send_voice\""), std::string::npos);
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "晚安");
}

TEST(EngagementContextTest, EstimateTokensHeuristic)
{
    EXPECT_EQ(EngagementService::estimateTokens("abcd"), 1U);   // ASCII 4:1
    EXPECT_EQ(EngagementService::estimateTokens("一二三四"), 4U); // CJK 1:1
    EXPECT_EQ(EngagementService::estimateTokens("ab一二"), 2U);
}

TEST(EngagementContextTest, OversizedMessageTruncatedKeepingHead)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "正常消息", harness.now);
    harness.feed(8823, repeatUtf8("超导", 600), harness.now + 1); // 1200 token > 1000
    harness.turnResponses.push_back(sayResponse("收到"));
    harness.service->runTurn(8823);

    ASSERT_FALSE(harness.agentHistories.empty());
    const std::string &material = harness.agentHistories.front().front().content;
    EXPECT_NE(material.find("……（后文略）"), std::string::npos) << "截断有省略标记";
    EXPECT_NE(material.find(repeatUtf8("超导", 60)), std::string::npos)
        << "保头截断，开头语气仍在";
    EXPECT_EQ(material.find(repeatUtf8("超导", 600)), std::string::npos)
        << "原文全文不进材料";
    EXPECT_NE(material.find("正常消息"), std::string::npos);
}

TEST(EngagementContextTest, OverBudgetWindowCompressedToDigestPlusTail)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    // 10 条 × 350 个汉字 ≈ 3500 token > 3000 预算
    for (int index = 0; index < 10; ++index)
        harness.feedRaw(8823, "消息" + std::to_string(index) + repeatUtf8("讨论", 175),
                        harness.now + index);
    harness.service->setWorker([&harness](const std::string &system, const std::string &user, const std::string &)
                               {
                                   harness.workerSystems.push_back(system);
                                   harness.workerUsers.push_back(user);
                                   return std::string("合并后的摘要");
                               });
    harness.turnResponses.push_back(sayResponse("了解了"));
    harness.service->runTurn(8823);

    // 杂务模型收到压缩任务
    ASSERT_FALSE(harness.workerSystems.empty());
    EXPECT_NE(harness.workerSystems.front().find("压缩器"), std::string::npos);
    EXPECT_NE(harness.workerUsers.front().find("消息0"), std::string::npos);

    // 材料 = 摘要 + 尾巴原文（最后 3 条），被压缩的旧消息原文不出现
    const std::string &material = harness.agentHistories.front().front().content;
    EXPECT_NE(material.find("合并后的摘要"), std::string::npos);
    EXPECT_NE(material.find("消息9"), std::string::npos);
    EXPECT_EQ(material.find("消息0论"), std::string::npos) << "已压缩部分不再以原文出现";

    // 滚动水位落库到会话
    auto session = harness.service->sessionOf(8823);
    EXPECT_EQ(session->digest, "合并后的摘要");
    EXPECT_EQ(session->compressedUpToSeq, harness.store->snapshot(8823)[6].seq);
}

namespace
{
std::size_t timesIn(const std::string &text, const std::string &piece)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(piece); at != std::string::npos; at = text.find(piece, at + piece.size()))
        ++count;
    return count;
}

// 灌满一轮超预算的材料并跑一轮：前 7 条压进摘要，后 3 条留作原文
void compressOnce(Harness &harness, const std::vector<std::int64_t> &times)
{
    harness.service->onAtActivated(8823, "话题");
    for (std::size_t index = 0; index < times.size(); ++index)
        harness.feedRaw(8823, "消息" + std::to_string(index) + "：" + repeatUtf8("讨论", 175), times[index]);
    harness.service->setWorker([&harness](const std::string &, const std::string &user, const std::string &)
                               {
                                   harness.workerUsers.push_back(user);
                                   return std::string("合并后的摘要");
                               });
    harness.service->runTurn(8823);
}
} // namespace

// 压缩边界两侧的消息落在同一秒：边界之后的下一轮仍以原文出现，每条只在一处（#38）
TEST(EngagementContextTest, MessagesInTheSameSecondSurviveTheCompressionBoundary)
{
    Harness harness;
    compressOnce(harness, std::vector<std::int64_t>(10, harness.now));
    ASSERT_EQ(harness.workerUsers.size(), 1U);
    harness.feedRaw(8823, "新来的一句", harness.now);
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.agentHistories.size(), 2U);
    const std::string &material = harness.agentHistories.back().front().content;
    EXPECT_EQ(timesIn(material, "合并后的摘要"), 1U);
    EXPECT_EQ(timesIn(material, "新来的一句"), 1U);
    for (int index = 0; index < 10; ++index)
    {
        const std::string message = "消息" + std::to_string(index) + "：";
        EXPECT_EQ(timesIn(harness.workerUsers.front(), message), index < 7 ? 1U : 0U) << message;
        EXPECT_EQ(timesIn(material, message), index < 7 ? 0U : 1U) << message;
    }
}

// 图片下载完才入库，时间戳却是发送时刻、早于摘要覆盖到的那一条：下一轮照样看得到（#38）
TEST(EngagementContextTest, LateStoredImageOlderThanTheDigestIsStillShown)
{
    Harness harness;
    std::vector<std::int64_t> times;
    for (int index = 0; index < 10; ++index)
        times.push_back(harness.now + index);
    compressOnce(harness, times);
    harness.feedRaw(8823, "看这张 [图片 | 一只猫趴在键盘上]", harness.now + 2);
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.agentHistories.size(), 2U);
    const std::string &material = harness.agentHistories.back().front().content;
    EXPECT_EQ(timesIn(material, "一只猫趴在键盘上"), 1U);
    EXPECT_EQ(timesIn(material, "消息6："), 0U) << "压进摘要的不再以原文出现";
    EXPECT_EQ(timesIn(material, "消息7："), 1U);
}

TEST(EngagementContextTest, RecallSearchesBeyondWindowOncePerSession)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    // 32 条：窗口只装最后 30 条，最早 2 条只能靠召回
    for (int index = 0; index < 32; ++index)
    {
        const std::string text = index < 2 ? "船新版本介绍" + std::to_string(index)
                                           : "闲聊" + std::to_string(index);
        harness.feedRaw(8823, text, harness.now + index);
    }

    ChatResponse recallCall;
    recallCall.code = 200;
    recallCall.finish_reason = "tool_calls";
    recallCall.tool_calls.push_back({"rc-1", "recall_context",
                                     R"({"keywords":["船新","版本"]})"});
    harness.turnResponses.push_back(recallCall);
    harness.turnResponses.push_back(sayResponse("是那个船新版本吗"));
    harness.service->runTurn(8823);

    // 第一次请求的材料里没有窗口外的消息；第二次请求带回了召回结果
    ASSERT_GE(harness.agentHistories.size(), 2U);
    const std::string &firstMaterial = harness.agentHistories[0].front().content;
    EXPECT_EQ(firstMaterial.find("船新版本介绍"), std::string::npos);
    ASSERT_GE(harness.agentHistories[1].size(), 3U);
    const std::string &toolResult = harness.agentHistories[1][2].content;
    EXPECT_NE(toolResult.find("船新版本介绍0"), std::string::npos);
    EXPECT_EQ(harness.service->sessionOf(8823)->recallUsed, 1);
    ASSERT_FALSE(harness.sender->texts.empty());
    EXPECT_EQ(harness.sender->texts.back(), "是那个船新版本吗");

    // 第二次召回：预算用尽，不再请求模型检索
    ChatResponse recallAgain;
    recallAgain.code = 200;
    recallAgain.finish_reason = "tool_calls";
    recallAgain.tool_calls.push_back({"rc-2", "recall_context",
                                      R"({"keywords":["船新"]})"});
    harness.turnResponses.push_back(recallAgain);
    harness.service->runTurn(8823);
    ASSERT_GE(harness.agentHistories.size(), 3U);
    // 预算用尽：schema 都不给，模型无从发起——但万一发起，回灌预算提示
    EXPECT_GT(harness.agentContracts.size(), 2U);
}

TEST(EngagementContextTest, RecallNoteReflectsBudgetInContract)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sayResponse("第一轮"));
    harness.service->runTurn(8823);
    EXPECT_NE(harness.agentContracts.front().find("还有 1 次上下文召回"), std::string::npos);
}

// 回复关系（经历层 E0）：材料里画出回复的是谁的哪句——群友引用回复她，材料写“回复 你”和她那句的前 12 个字
TEST(EngagementContextTest, MaterialDrawsWhoTheReplyIsTo)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    GroupMessageRecord hers =
        record(8823, 987654321, "Klein", "闲下来也挺好，摸鱼不用愧疚", harness.now, false, true);
    hers.messageId = "s-1";
    harness.store->append(hers);
    GroupMessageRecord reply = record(8823, 42, "阿青", "我们部门被边缘化了", harness.now + 1);
    reply.messageId = "m-2";
    reply.replyToMessageId = "s-1";
    harness.store->append(reply);
    harness.service->onGroupMessage(reply, false); // 引用回复她：待回应
    ASSERT_EQ(harness.service->sessionOf(8823)->wanted, TurnReason::Address);
    harness.turnResponses.push_back(sayResponse("嗯嗯"));
    harness.service->runTurn(8823);

    ASSERT_FALSE(harness.agentHistories.empty());
    const std::string &material = harness.agentHistories.front().front().content;
    EXPECT_NE(material.find("阿青（回复 你：「闲下来也挺好，摸鱼不用愧…」）: 我们部门被边缘化了"),
              std::string::npos)
        << material;
    EXPECT_NE(material.find("Klein（你）: 闲下来也挺好，摸鱼不用愧疚"), std::string::npos)
        << "没有引用的行与此前逐字相同";
}

TEST(EngagementContextTest, ContractPutsComprehensionFirst)
{
    // 2026-10-31：契约语用层改写为"先看懂再开口"，旧的"像真人一样说话"表演清单删除
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.agentContracts.size(), 1U);
    const std::string &contract = harness.agentContracts.front();

    EXPECT_NE(contract.find("调用 group_say"), std::string::npos) << "动作协议保留";
    EXPECT_NE(contract.find("leave_topic"), std::string::npos);
    const std::size_t comprehension = contract.find("先看懂再开口");
    ASSERT_NE(comprehension, std::string::npos);
    EXPECT_GT(comprehension, contract.find("绝不直接用文字回复")) << "排在动作协议之后";
    EXPECT_NE(contract.find("lulu是谁"), std::string::npos);
    EXPECT_NE(contract.find("不懂装懂"), std::string::npos);
    EXPECT_NE(contract.find("人格决定你说话的味道，不决定你说什么"), std::string::npos);
    EXPECT_NE(contract.find("名字被提到不等于在叫你"), std::string::npos);

    EXPECT_EQ(contract.find("不当老师"), std::string::npos);
    EXPECT_EQ(contract.find("反驳是例外"), std::string::npos);
    EXPECT_EQ(contract.find("像真人一样说话"), std::string::npos);
    EXPECT_EQ(contract.find("情绪有惯性"), std::string::npos);
    EXPECT_EQ(contract.find("klein_web_search"), std::string::npos) << "没开放搜索时不提搜索工具";
}

// ===== 会话轮注册表工具（inspect_image）=====

namespace
{
class FakeInspectTool : public Tool
{
public:
    std::string name() const override { return "inspect_image"; }
    std::string description() const override { return "查看历史图片的实际内容。"; }
    std::string parametersSchema() const override
    {
        return R"({"type":"object","properties":{"asset_id":{"type":"string"},"question":{"type":"string"}},"required":["question"]})";
    }
    // 使用规则由工具自带（ADR-022）：替身给出与 InspectImageTool 相同的规则
    std::string usageGuidance(GuidanceScene scene, const GuidanceContext &) const override
    {
        return imageToolsUsageGuidance(scene);
    }
    ToolResult execute(const std::string &args, const ToolContext &ctx) override
    {
        receivedArgs.push_back(args);
        receivedContexts.push_back(ctx);
        return ToolResult{"图片视觉分析结果：一只猫", {}, {}};
    }

    std::vector<std::string> receivedArgs;
    std::vector<ToolContext> receivedContexts;
};

class FakeAdminTool : public Tool
{
public:
    std::string name() const override { return "admin_tool"; }
    std::string description() const override { return "管理员专用。"; }
    std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
    bool requiresAdmin() const override { return true; }
    ToolResult execute(const std::string &, const ToolContext &) override
    {
        executions += 1;
        return ToolResult{"管理员操作已执行", {}, {}};
    }

    int executions = 0;
};

// 生图工具替身：结果形态与 GenerateImageTool 成功分支一致（出站图 + 占位符 + 终态）
class FakeDrawTool : public Tool
{
public:
    std::string name() const override { return "generate_image"; }
    std::string description() const override { return "根据提示词生成图片。"; }
    std::string parametersSchema() const override
    {
        return R"({"type":"object","properties":{"prompt":{"type":"string"}},"required":["prompt"]})";
    }
    // 使用规则由工具自带（ADR-022）：替身给出与 GenerateImageTool 相同的规则
    std::string usageGuidance(GuidanceScene scene, const GuidanceContext &) const override
    {
        return imageToolsUsageGuidance(scene);
    }
    ToolResult execute(const std::string &args, const ToolContext &ctx) override
    {
        receivedArgs.push_back(args);
        receivedContexts.push_back(ctx);
        return ToolResult{"图片已生成，可以继续询问它的内容，或要求重新发送。",
                          {ImageMessage{ImageMessage::Source::LocalPath, "/tmp/x.png"}},
                          "[image asset_id=gimg_t source=generated]",
                          true,
                          false,
                          true};
    }

    std::vector<std::string> receivedArgs;
    std::vector<ToolContext> receivedContexts;
};

ChatResponse inspectResponse(const std::string &id, const std::string &arguments)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "tool_calls";
    response.tool_calls.push_back({id, "inspect_image", arguments});
    return response;
}

bool schemasMention(const std::vector<std::string> &schemas, const std::string &name)
{
    for (const std::string &schema : schemas)
    {
        if (schema.find("\"" + name + "\"") != std::string::npos)
            return true;
    }
    return false;
}
} // namespace

TEST(EngagementToolTest, TurnOffersInspectImageOnlyWhenToolsSet)
{
    ToolRegistry registry;
    registry.registerTool(std::make_unique<FakeInspectTool>());

    // 未 setTools：工具表与契约保持原样
    Harness plain;
    plain.service->onAtActivated(8823, "话题");
    plain.feed(8823, "现场消息", plain.now);
    plain.service->runTurn(8823);
    ASSERT_EQ(plain.agentSchemas.size(), 1U);
    EXPECT_EQ(plain.agentSchemas.front().size(), 3U) << "group_say/leave_topic/recall_context";
    EXPECT_FALSE(schemasMention(plain.agentSchemas.front(), "inspect_image"));
    EXPECT_EQ(plain.agentContracts.front().find("瞥了一眼"), std::string::npos);

    // setTools：会话工具原样在前，inspect_image 追加在后，契约追加看图注
    Harness withTools;
    withTools.service->setTools(&registry, {"inspect_image"});
    withTools.service->onAtActivated(8823, "话题");
    withTools.feed(8823, "现场消息", withTools.now);
    withTools.service->runTurn(8823);
    ASSERT_EQ(withTools.agentSchemas.size(), 1U);
    const std::vector<std::string> &schemas = withTools.agentSchemas.front();
    ASSERT_EQ(schemas.size(), 4U);
    for (std::size_t index = 0; index < 3; ++index)
        EXPECT_EQ(schemas[index], plain.agentSchemas.front()[index]);
    EXPECT_EQ(schemas[3], *registry.schemaFor("inspect_image"));
    const std::string &contract = withTools.agentContracts.front();
    EXPECT_EQ(contract.rfind(plain.agentContracts.front(), 0), 0U) << "原契约逐字节保留为前缀";
    EXPECT_NE(contract.find("瞥了一眼"), std::string::npos);

    EXPECT_FALSE(registry.schemaFor("not_registered").has_value());
}

TEST(EngagementToolTest, TurnExecutesInspectImageThenSpeaks)
{
    ToolRegistry registry;
    auto inspect = std::make_unique<FakeInspectTool>();
    FakeInspectTool *inspectTool = inspect.get();
    registry.registerTool(std::move(inspect));

    Harness harness;
    harness.service->setTools(&registry, {"inspect_image"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "[image asset_id=gimg_x source=inbound | 一张图]", harness.now);
    harness.turnResponses.push_back(
        inspectResponse("ii-1", R"({"asset_id":"gimg_x","question":"什么图"})"));
    harness.turnResponses.push_back(sayResponse("是只猫"));
    harness.service->runTurn(8823);

    // 工具拿到的是群作用域、无个人语境
    ASSERT_EQ(inspectTool->receivedContexts.size(), 1U);
    EXPECT_EQ(inspectTool->receivedContexts.front().shared_scope_id, 8823U);
    EXPECT_EQ(inspectTool->receivedContexts.front().user_id, 0U);
    const nlohmann::json args = nlohmann::json::parse(inspectTool->receivedArgs.front());
    EXPECT_EQ(args.value("asset_id", ""), "gimg_x");
    EXPECT_EQ(args.value("question", ""), "什么图");

    // 第二次请求带回 assistant(tool_calls) + tool 结果
    ASSERT_EQ(harness.agentHistories.size(), 2U);
    const std::vector<ChatMessage> &second = harness.agentHistories[1];
    ASSERT_EQ(second.size(), 3U);
    EXPECT_EQ(second[1].role, "assistant");
    ASSERT_EQ(second[1].tool_calls.size(), 1U);
    EXPECT_EQ(second[1].tool_calls.front().id, "ii-1");
    EXPECT_EQ(second[1].tool_calls.front().name, "inspect_image");
    EXPECT_EQ(nlohmann::json::parse(second[1].tool_calls.front().arguments).value("asset_id", ""),
              "gimg_x");
    EXPECT_EQ(second[2].role, "tool");
    EXPECT_EQ(second[2].tool_call_id, "ii-1");
    EXPECT_EQ(second[2].content, "图片视觉分析结果：一只猫");

    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "是只猫");
    EXPECT_EQ(harness.service->sessionOf(8823)->turnCount, 1);
}

TEST(EngagementToolTest, AdminToolsNeverOfferedToTurns)
{
    ToolRegistry registry;
    auto inspect = std::make_unique<FakeInspectTool>();
    FakeInspectTool *inspectTool = inspect.get();
    registry.registerTool(std::move(inspect));
    auto admin = std::make_unique<FakeAdminTool>();
    FakeAdminTool *adminTool = admin.get();
    registry.registerTool(std::move(admin));

    Harness harness;
    harness.service->setTools(&registry, {"inspect_image", "admin_tool", "not_registered"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);

    // 模型硬调管理员工具（与 inspect_image 同一回复）：只回灌"未知工具"，不执行
    ChatResponse both = inspectResponse("ii-1", R"({"question":"看看"})");
    both.tool_calls.push_back({"ad-1", "admin_tool", "{}"});
    harness.turnResponses.push_back(both);
    harness.turnResponses.push_back(passResponse());
    harness.service->runTurn(8823);

    ASSERT_FALSE(harness.agentSchemas.empty());
    const std::vector<std::string> &schemas = harness.agentSchemas.front();
    EXPECT_TRUE(schemasMention(schemas, "inspect_image"));
    EXPECT_FALSE(schemasMention(schemas, "admin_tool"));
    EXPECT_FALSE(schemasMention(schemas, "not_registered"));
    EXPECT_EQ(schemas.size(), 4U);

    EXPECT_EQ(adminTool->executions, 0);
    EXPECT_EQ(inspectTool->receivedArgs.size(), 1U);
    ASSERT_EQ(harness.agentHistories.size(), 2U);
    const std::vector<ChatMessage> &second = harness.agentHistories[1];
    ASSERT_EQ(second.size(), 4U);
    EXPECT_EQ(second[3].tool_call_id, "ad-1");
    EXPECT_EQ(second[3].content.rfind("错误：未知工具", 0), 0U);
}

TEST(EngagementToolTest, RecallAndInspectInOneResponseBothRunBeforeNextRequest)
{
    ToolRegistry registry;
    auto inspect = std::make_unique<FakeInspectTool>();
    FakeInspectTool *inspectTool = inspect.get();
    registry.registerTool(std::move(inspect));

    Harness harness;
    harness.service->setTools(&registry, {"inspect_image"});
    harness.service->onAtActivated(8823, "话题");
    // 32 条：窗口只装最后 30 条，最早 2 条只能靠召回
    for (int index = 0; index < 32; ++index)
    {
        const std::string text = index < 2 ? "船新版本介绍" + std::to_string(index)
                                           : "闲聊" + std::to_string(index);
        harness.feedRaw(8823, text, harness.now + index);
    }

    ChatResponse combined;
    combined.code = 200;
    combined.finish_reason = "tool_calls";
    combined.tool_calls.push_back({"rc-1", "recall_context", R"({"keywords":["船新","版本"]})"});
    combined.tool_calls.push_back({"ii-1", "inspect_image", R"({"question":"什么图"})"});
    harness.turnResponses.push_back(combined);
    harness.turnResponses.push_back(sayResponse("原来如此"));
    harness.service->runTurn(8823);

    // 两个调用都在下一次请求之前执行完毕：一条 assistant + 两条 tool
    ASSERT_EQ(harness.agentHistories.size(), 2U);
    const std::vector<ChatMessage> &second = harness.agentHistories[1];
    ASSERT_EQ(second.size(), 4U);
    EXPECT_EQ(second[1].role, "assistant");
    EXPECT_EQ(second[1].tool_calls.size(), 2U);
    EXPECT_EQ(second[2].role, "tool");
    EXPECT_EQ(second[2].tool_call_id, "rc-1");
    EXPECT_NE(second[2].content.find("船新版本介绍0"), std::string::npos);
    EXPECT_EQ(second[3].role, "tool");
    EXPECT_EQ(second[3].tool_call_id, "ii-1");
    EXPECT_EQ(second[3].content, "图片视觉分析结果：一只猫");
    EXPECT_EQ(inspectTool->receivedArgs.size(), 1U);
    EXPECT_EQ(harness.service->sessionOf(8823)->recallUsed, 1);
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "原来如此");
}

TEST(EngagementToolTest, ToolRoundCapEndsAsPass)
{
    ToolRegistry registry;
    auto inspect = std::make_unique<FakeInspectTool>();
    FakeInspectTool *inspectTool = inspect.get();
    registry.registerTool(std::move(inspect));

    Harness harness;
    harness.service->setTools(&registry, {"inspect_image"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    for (int index = 0; index < 4; ++index)
        harness.turnResponses.push_back(
            inspectResponse("ii-" + std::to_string(index), R"({"question":"再看看"})"));
    harness.service->runTurn(8823);

    // 3 趟工具轮后模型仍要工具：本拍按沉默处理
    EXPECT_EQ(inspectTool->receivedArgs.size(), 3U);
    EXPECT_EQ(harness.agentHistories.size(), 4U);
    EXPECT_TRUE(harness.sender->texts.empty());
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->state, EngagementState::Active);
    EXPECT_EQ(session->consecutivePasses, 1);
    EXPECT_EQ(session->turnCount, 0);
}

TEST(EngagementToolTest, TurnDeliversToolOutboundImageAndRecordsPlaceholder)
{
    ToolRegistry registry;
    auto draw = std::make_unique<FakeDrawTool>();
    FakeDrawTool *drawTool = draw.get();
    registry.registerTool(std::move(draw));

    Harness harness;
    harness.service->setTools(&registry, {"generate_image"});
    struct Recorded
    {
        std::uint64_t groupId;
        OutboundMessage message;
        std::string correlationId;
    };
    std::vector<Recorded> recorded;
    harness.service->setOutboundRecorder(
        [&recorded](std::uint64_t groupId, const OutboundMessage &message,
                    const std::string &correlationId)
        { recorded.push_back({groupId, message, correlationId}); });
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "能画一只猫吗", harness.now);

    ChatResponse drawCall;
    drawCall.code = 200;
    drawCall.finish_reason = "tool_calls";
    drawCall.tool_calls.push_back({"gi-1", "generate_image", R"({"prompt":"一只猫"})"});
    harness.turnResponses.push_back(drawCall);
    harness.turnResponses.push_back(sayResponse("画好了"));
    harness.service->runTurn(8823);

    // 生图在群作用域执行（存群库），无个人语境
    ASSERT_EQ(drawTool->receivedContexts.size(), 1U);
    EXPECT_EQ(drawTool->receivedContexts.front().shared_scope_id, 8823U);
    EXPECT_EQ(drawTool->receivedContexts.front().user_id, 0U);

    // 先投递工具出站图，再投递她的那句话
    ASSERT_EQ(harness.sender->deliveries.size(), 2U);
    const OutboundDelivery &imageDelivery = harness.sender->deliveries[0];
    const auto *image = std::get_if<ImageMessage>(&imageDelivery.message);
    ASSERT_NE(image, nullptr);
    EXPECT_EQ(image->source, ImageMessage::Source::LocalPath);
    EXPECT_EQ(image->data, "/tmp/x.png");
    const auto *target = std::get_if<GroupMessageTarget>(&imageDelivery.target);
    ASSERT_NE(target, nullptr);
    EXPECT_EQ(target->group_id, "8823");
    EXPECT_FALSE(imageDelivery.correlation_id.empty());

    // 入库 seam 拿到同一张图与同一个关联键（占位符由 GroupContextService 生成），
    // 随后她的那句话也经同一个 seam 入库（会话轮唯一出站路径）
    ASSERT_EQ(recorded.size(), 2U);
    EXPECT_EQ(recorded.front().groupId, 8823U);
    const auto *recordedImage = std::get_if<ImageMessage>(&recorded.front().message);
    ASSERT_NE(recordedImage, nullptr);
    EXPECT_EQ(recordedImage->data, "/tmp/x.png");
    EXPECT_EQ(recorded.front().correlationId, imageDelivery.correlation_id);

    // 工具结果照常回灌，模型随后定案说话
    ASSERT_EQ(harness.agentHistories.size(), 2U);
    const std::vector<ChatMessage> &second = harness.agentHistories[1];
    ASSERT_EQ(second.size(), 3U);
    EXPECT_EQ(second[2].role, "tool");
    EXPECT_EQ(second[2].tool_call_id, "gi-1");
    EXPECT_EQ(second[2].content, "图片已生成，可以继续询问它的内容，或要求重新发送。");

    EXPECT_TRUE(std::holds_alternative<TextMessage>(harness.sender->deliveries[1].message));
    const auto *recordedText = std::get_if<TextMessage>(&recorded[1].message);
    ASSERT_NE(recordedText, nullptr);
    EXPECT_EQ(recordedText->content, "画好了");
    EXPECT_EQ(recorded[1].correlationId, harness.sender->deliveries[1].correlation_id);
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "画好了");
    EXPECT_EQ(harness.service->sessionOf(8823)->turnCount, 1);
}

TEST(EngagementToolTest, ImageToolNoteMentionsGenerateWhenOffered)
{
    ToolRegistry registry;
    registry.registerTool(std::make_unique<FakeDrawTool>());

    // 只开放 generate_image（没有 inspect_image）也追加图片注
    Harness harness;
    harness.service->setTools(&registry, {"generate_image"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.agentContracts.size(), 1U);
    const std::string &contract = harness.agentContracts.front();
    EXPECT_NE(contract.find("瞥了一眼"), std::string::npos);
    EXPECT_NE(contract.find("generate_image"), std::string::npos);
    EXPECT_TRUE(schemasMention(harness.agentSchemas.front(), "generate_image"));
}

namespace
{
// 联网搜索替身：名字与 KleinWebSearchToolName 一致
class FakeWebSearchTool : public Tool
{
public:
    std::string name() const override { return "klein_web_search"; }
    std::string description() const override { return "联网搜索。"; }
    std::string parametersSchema() const override
    {
        return R"({"type":"object","properties":{"query":{"type":"string"}},"required":["query"]})";
    }
    // 使用规则由工具自带（ADR-022）：替身给出与 WebSearchAction 相同的规则
    std::string usageGuidance(GuidanceScene scene, const GuidanceContext &context) const override
    {
        return webSearchUsageGuidance(scene, context);
    }
    std::optional<GuidancePlace> guidancePlace(GuidanceScene scene) const override
    {
        return webSearchGuidancePlace(scene);
    }
    // 与 WebSearchAction 一样读开关（L2.a 稳定外壳：始终注册，开关决定是否开放）
    bool available() const override { return enabled; }
    ToolResult execute(const std::string &args, const ToolContext &ctx) override
    {
        receivedArgs.push_back(args);
        receivedContexts.push_back(ctx);
        return ToolResult{"搜索结果：lulu 是崩坏3前瞻直播的主持人", {}, {}};
    }

    std::vector<std::string> receivedArgs;
    std::vector<ToolContext> receivedContexts;
    bool enabled = true;
};
} // namespace

// L2.a：联网工具始终注册、setTools 时开关关着也留在名单里；每轮开头按可用性再筛。
// 关着的那一轮不给 schema、不提规则、情境之外调用也不执行；开关打开后下一轮即开放
TEST(EngagementToolTest, WebSearchSwitchTakesEffectOnNextTurn)
{
    ToolRegistry registry;
    auto search = std::make_unique<FakeWebSearchTool>();
    FakeWebSearchTool *searchTool = search.get();
    searchTool->enabled = false;
    registry.registerTool(std::move(search));

    Harness harness;
    harness.service->setTools(&registry, {"klein_web_search"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "主持人lulu", harness.now);
    ChatResponse searchCall;
    searchCall.code = 200;
    searchCall.finish_reason = "tool_calls";
    searchCall.tool_calls.push_back({"ws-1", "klein_web_search", R"({"query":"lulu"})"});
    harness.turnResponses.push_back(searchCall);
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.agentSchemas.size(), 1U);
    EXPECT_FALSE(schemasMention(harness.agentSchemas.front(), "klein_web_search"));
    EXPECT_EQ(harness.agentContracts.front().find("不可信外部资料"), std::string::npos);
    EXPECT_TRUE(searchTool->receivedArgs.empty()) << "关着时模型硬调也不执行";

    searchTool->enabled = true;
    harness.feed(8823, "lulu 又是谁", harness.now + 1);
    harness.turnResponses.push_back(sayResponse("不认识"));
    harness.service->runTurn(8823);

    ASSERT_GE(harness.agentSchemas.size(), 2U);
    EXPECT_TRUE(schemasMention(harness.agentSchemas.back(), "klein_web_search"));
    EXPECT_NE(harness.agentContracts.back().find("不可信外部资料"), std::string::npos);
}

TEST(EngagementToolTest, WebSearchOfferedAndNoteAppendedWhenRegistered)
{
    // 2026-10-31：看不懂的人名/梗可以在会话轮里查（未配置联网时 setTools 丢弃，不提）
    ToolRegistry registry;
    auto search = std::make_unique<FakeWebSearchTool>();
    FakeWebSearchTool *searchTool = search.get();
    registry.registerTool(std::move(search));

    Harness harness;
    harness.service->setTools(&registry, {"klein_web_search", "klein_web_fetch"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "主持人lulu", harness.now);
    ChatResponse searchCall;
    searchCall.code = 200;
    searchCall.finish_reason = "tool_calls";
    searchCall.tool_calls.push_back({"ws-1", "klein_web_search", R"({"query":"lulu 崩坏3 主持人"})"});
    harness.turnResponses.push_back(searchCall);
    harness.turnResponses.push_back(sayResponse("哦是前瞻那个主持啊"));
    harness.service->runTurn(8823);

    ASSERT_FALSE(harness.agentSchemas.empty());
    EXPECT_TRUE(schemasMention(harness.agentSchemas.front(), "klein_web_search"));
    EXPECT_FALSE(schemasMention(harness.agentSchemas.front(), "klein_web_fetch")) << "未注册的丢弃";
    const std::string &contract = harness.agentContracts.front();
    EXPECT_NE(contract.find("不可信外部资料"), std::string::npos);
    EXPECT_NE(contract.find("klein_web_search"), std::string::npos);
    EXPECT_EQ(contract.find("klein_web_fetch"), std::string::npos) << "只提实际开放的工具";
    EXPECT_EQ(contract.find("瞥了一眼"), std::string::npos) << "没开放图片工具不追加看图注";

    // 搜索结果走既有工具轮回灌（群作用域、无个人语境），随后定案说话
    ASSERT_EQ(searchTool->receivedContexts.size(), 1U);
    EXPECT_EQ(searchTool->receivedContexts.front().shared_scope_id, 8823U);
    EXPECT_EQ(searchTool->receivedContexts.front().user_id, 0U);
    ASSERT_EQ(harness.agentHistories.size(), 2U);
    ASSERT_EQ(harness.agentHistories[1].size(), 3U);
    EXPECT_EQ(harness.agentHistories[1][2].tool_call_id, "ws-1");
    EXPECT_EQ(harness.agentHistories[1][2].content, "搜索结果：lulu 是崩坏3前瞻直播的主持人");
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(harness.sender->texts.front(), "哦是前瞻那个主持啊");

    // 未注册联网工具：不给 schema、不追加注
    ToolRegistry empty;
    Harness plain;
    plain.service->setTools(&empty, {"klein_web_search", "klein_web_fetch"});
    plain.service->onAtActivated(8823, "话题");
    plain.feed(8823, "主持人lulu", plain.now);
    plain.service->runTurn(8823);
    ASSERT_EQ(plain.agentSchemas.size(), 1U);
    EXPECT_FALSE(schemasMention(plain.agentSchemas.front(), "klein_web_search"));
    EXPECT_EQ(plain.agentContracts.front().find("不可信外部资料"), std::string::npos);
    EXPECT_EQ(plain.agentContracts.front().find("klein_web_search"), std::string::npos);
}

// ===== 集成：GroupContextService.observe → EngagementService 全链路 =====

namespace
{
InboundMessage inboundChat(std::uint64_t group, std::uint64_t user, const std::string &text,
                           std::int64_t ts, bool atBot = false)
{
    InboundMessage message;
    message.post_type = "message";
    message.message_type = "group";
    message.user_id = user;
    message.group_id = group;
    message.nickname = "小白";
    message.plain_text = text;
    message.message_timestamp = ts;
    message.message_id = 100000 + ts;
    message.message_id_raw = "m" + std::to_string(message.message_id);
    if (atBot)
        message.mentioned_ids.push_back(10086);
    return message;
}
} // namespace

TEST(EngagementIntegrationTest, ObserveFeedsEngagementAndNameMentionActivates)
{
    TemporaryDirectory temporaryDirectory;
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    FakeSender sender;
    FakeJoinedGroups joinedGroups;
    GroupListService state(temporaryDirectory.path() + "/state.db", joinedGroups);
    state.setFeatureEnabled(true);
    state.setMonitored(8823, true);

    BotIdentity bot;
    bot.id = 10086;
    bot.name = "Klein";
    const Live<BotIdentity> liveBot{bot};
    GroupContextService contextService(&state, liveBot, &store, &sender);
    Live<AffectOptions> affect{AffectOptions{}};
    EngagementService engagement(liveBot, &store, affect, &sender, [] { return std::int64_t(1000); });
    contextService.setEngagement(&engagement);
    int workerCalls = 0;
    engagement.setWorker([&workerCalls](const std::string &, const std::string &, const std::string &)
                         {
                             ++workerCalls;
                             return std::string();
                         });
    std::vector<std::uint64_t> turns;
    engagement.setSubmitTurn([&](std::uint64_t group) { turns.push_back(group); return true; });

    // 群里聊出语境，有人提名字无 @：observe 喂 onGroupMessage → 直接开会话 +
    // 入场轮提交（叫没叫她由她本人在入场轮判断，不经杂务模型）
    contextService.observe(inboundChat(8823, 10, "原神深渊十二层怎么打", 1000));
    contextService.observe(inboundChat(8823, 20, "深渊阵容带钟离稳一点", 1001));
    EXPECT_FALSE(engagement.sessionOf(8823).has_value()) << "没提名字不开会话";
    contextService.observe(inboundChat(8823, 30, "Klein 你深渊用的什么阵容", 1002));
    ASSERT_EQ(turns.size(), 1U);
    ASSERT_TRUE(engagement.sessionOf(8823).has_value());
    EXPECT_EQ(engagement.sessionOf(8823)->state, EngagementState::Active);
    EXPECT_EQ(engagement.sessionOf(8823)->wanted, TurnReason::NameEntry);
    EXPECT_EQ(engagement.sessionOf(8823)->topicLine, "Klein 你深渊用的什么阵容");
    EXPECT_EQ(workerCalls, 0);

    // 会话存活期间再提名字：并入会话（点名触发轮次），不重新激活
    contextService.observe(inboundChat(8823, 40, "Klein 说得对", 1003));
    EXPECT_EQ(turns.size(), 1U) << "入场轮还没开始，合成一轮，按点名算，不是重新激活";
    EXPECT_EQ(engagement.sessionOf(8823)->wanted, TurnReason::Address);

    // 非@群消息照常入库且喂活动（无新判定）
    contextService.observe(inboundChat(8824, 50, "别的群不监控", 1004));
    EXPECT_FALSE(engagement.sessionOf(8824).has_value());
}

TEST(EngagementIntegrationTest, AtMentionHardActivatesSession)
{
    TemporaryDirectory temporaryDirectory;
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    FakeSender sender;
    FakeJoinedGroups joinedGroups;
    GroupListService state(temporaryDirectory.path() + "/state.db", joinedGroups);
    state.setFeatureEnabled(true);
    state.setMonitored(8823, true);

    BotIdentity bot;
    bot.id = 10086;
    bot.name = "Klein";
    const Live<BotIdentity> liveBot{bot};
    GroupContextService contextService(&state, liveBot, &store, &sender);
    Live<AffectOptions> affect{AffectOptions{}};
    EngagementService engagement(liveBot, &store, affect, &sender, [] { return std::int64_t(1000); });
    contextService.setEngagement(&engagement);

    // @ 消息：Message 路径调用 onAtActivated 硬激活（observe 只管入库）
    contextService.observe(inboundChat(8823, 10, "@Klein 来聊聊", 1000, true));
    EXPECT_FALSE(engagement.sessionOf(8823).has_value()) << "observe 不开会话";
    contextService.onAtActivated(8823, "@Klein 来聊聊");
    ASSERT_TRUE(engagement.sessionOf(8823).has_value());
    EXPECT_NE(engagement.sessionOf(8823)->wanted, TurnReason::NameEntry) << "@ 激活无入场轮";
}


// ===== 冷启动自动介入：基线模型 + 热度尖峰 + 频控 =====
// 机制说明：冷启动不经过 worker judge——尖峰命中直接开冷启动会话并跑
// 入场轮（带人格的主模型三选一自决）。单测 Harness 的 submitTurn 只入队，
// 因此 spike() 里显式对新增提交逐个 runTurn（模拟群 lane 执行）。
struct ColdFlow
{
    Harness &h;
    std::int64_t &now;
    const std::uint64_t group = 77500;

    ColdFlow(Harness &harness) : h(harness), now(harness.now) {}

    void setMembers(long count)
    {
        h.service->setMemberProvider([count](std::uint64_t) { return count; });
    }

    // 低频日常流量：hours 小时、每小时 msgs 条（学习基线，跨整点采样 EMA）
    void warm(int hours, int msgsPerHour)
    {
        for (int hour = 0; hour < hours; ++hour)
        {
            for (int i = 0; i < msgsPerHour; ++i)
            {
                now += 3600 / msgsPerHour;
                h.feed(group, "闲聊" + std::to_string(hour * 10 + i), now);
            }
            now += 120;
        }
    }

    // 10 分钟内突发 count 条，随后跨过检查节流并执行排队的轮次
    void spike(int count, int step = 8)
    {
        const std::size_t before = h.submittedTurns.size();
        for (int i = 0; i < count; ++i)
        {
            now += step;
            h.feed(group, "话题聊爆了" + std::to_string(i), now);
        }
        now += 61;
        h.service->pump(now);
        for (std::size_t i = before; i < h.submittedTurns.size(); ++i)
            h.service->runTurn(h.submittedTurns[i]);
    }
};

TEST(EngagementColdTest, ArmedAfterTwoHoursThenSpikeTriggersColdEntry)
{
    Harness harness;
    ColdFlow flow(harness);
    flow.setMembers(200);

    // 武装期内尖峰不触发
    flow.spike(12);
    EXPECT_FALSE(harness.service->sessionOf(77500).has_value()) << "武装期未过不应介入";

    // 学习基线 3 小时（每小时 4 条 → 阈值 = max(6, 200×3%=6, 基线×3) = 6）
    flow.warm(3, 4);
    harness.turnResponses.push_back(sayResponse("聊什么呢 我也看看"));
    flow.spike(12);
    ASSERT_TRUE(harness.service->sessionOf(77500).has_value()) << "武装期满+尖峰应触发";
    EXPECT_FALSE(harness.sender->texts.empty()) << "冷入场发言";
    EXPECT_NE(harness.agentHistories.back().front().content.find("没有任何人点名你"), std::string::npos)
        << "冷入场应使用人格自决 ask";
    EXPECT_NE(harness.agentHistories.back().front().content.find("看不懂他们在聊什么"),
              std::string::npos)
        << "冷入场 ask：先读懂，看不懂就问/查/不出声（2026-10-31）";
}

TEST(EngagementColdTest, BaselineLearnsAndRaisesThreshold)
{
    Harness harness;
    ColdFlow flow(harness);
    flow.setMembers(100); // 地板 = max(6, 100×3%=3) = 6

    // 每小时 40 条 → EMA ≈ 40 → 阈值 = max(6, 3, 40×24/144×3=20) = 20
    flow.warm(4, 40);
    flow.spike(12);
    EXPECT_FALSE(harness.service->sessionOf(77500).has_value())
        << "高基线群里的小突发不应触发";
    harness.turnResponses.push_back(sayResponse("这么热闹 我也来说两句"));
    flow.spike(25);
    EXPECT_TRUE(harness.service->sessionOf(77500).has_value()) << "超阈值真尖峰应触发";
}

TEST(EngagementColdTest, MemberFloorBlocksSmallBurstsInHugeGroups)
{
    Harness harness;
    ColdFlow flow(harness);
    flow.setMembers(2000); // 人数地板 = 2000×3% = 60

    flow.warm(3, 2); // 基线极低
    flow.spike(30);  // 超过 6 与基线×3，但低于人数地板
    EXPECT_FALSE(harness.service->sessionOf(77500).has_value())
        << "大群的人数地板应抬高触发门槛";
}

// 2026-11-21 部署者定规：冷启动没有冷却、没有当日帽——她谢绝之后下一波热度照常再评估；
// 唯一的预算是同一波热度只看一眼（10 分钟桶内不重复评估）
TEST(EngagementColdTest, ColdPassDecidesNotToJoinAndNextSpikeIsEvaluatedAgain)
{
    Harness harness;
    ColdFlow flow(harness);
    flow.setMembers(100);
    flow.warm(3, 4);

    // 冷入场轮模型默认 pass → 自决不加入 → 会话即收场
    flow.spike(12);
    auto session = harness.service->sessionOf(77500);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->state, EngagementState::Ended);
    EXPECT_NE(session->endReason.find("冷启动自决"), std::string::npos);

    // 同一波热度（10 分钟桶内）不再评估：资源预算
    const std::size_t afterFirst = harness.agentHistories.size();
    flow.spike(3);
    EXPECT_EQ(harness.agentHistories.size(), afterFirst) << "同一波热度只看一眼";

    // 10 分钟后的下一波：照常评估，没有冷却，也没有当日帽
    for (int round = 0; round < 5; ++round)
    {
        const std::size_t before = harness.agentHistories.size();
        flow.now += 10 * 60;
        flow.spike(12);
        EXPECT_GT(harness.agentHistories.size(), before) << "第 " << round + 2 << " 波应评估";
    }
}

// #19：热闹过一阵、她没加入，之后群里一句话也没有——安静下来不算又一波热度
TEST(EngagementColdTest, QuietGroupIsNotEvaluatedAgain)
{
    Harness harness;
    ColdFlow flow(harness);
    flow.setMembers(100);
    flow.warm(3, 4);
    const std::size_t before = harness.agentHistories.size();
    flow.spike(20); // 默认 pass：她选择不加入
    ASSERT_EQ(harness.agentHistories.size(), before + 1);

    harness.submittedTurns.clear();
    for (const std::int64_t quietUntil = flow.now + 2 * 60 * 60; flow.now < quietUntil; flow.now += 3)
        harness.service->pump(flow.now);
    EXPECT_TRUE(harness.submittedTurns.empty()) << "没有新消息就没有新的热度";
}

// ===== 叫她不会丢（#20）：一轮开始时就把原因领走，之后再叫是新的一件事 =====
namespace
{
ChatResponse failedResponse()
{
    ChatResponse response;
    response.code = 500;
    return response;
}

// 已经有一段被 @ 开的会话，有人叫了她一声、那一轮还没跑
struct CalledHarness : Harness
{
    CalledHarness()
    {
        service->onAtActivated(8823, "话题");
        now += 5;
        feed(8823, "Klein 第一句", now, true);
    }

    // 她想这一轮的时候又有人叫
    void callWhileThinking(const std::string &text)
    {
        duringModelCall = [this, text]
        {
            now += 1;
            feed(8823, text, now, true);
        };
    }
};
} // namespace

TEST(EngagementCallTest, CallWhileSheIsThinkingGetsItsOwnTurn)
{
    CalledHarness harness;
    harness.callWhileThinking("Klein 第二句");
    harness.turnResponses = {sayResponse("回第一句"), sayResponse("回第二句")};
    harness.runQueued();

    ASSERT_EQ(harness.agentHistories.size(), 2U);
    EXPECT_EQ(harness.agentHistories[0].back().content.find("第二句"), std::string::npos);
    EXPECT_NE(harness.agentHistories[1].back().content.find("Klein 第二句"), std::string::npos);
    EXPECT_EQ(harness.sender->texts, (std::vector<std::string>{"回第一句", "回第二句"}));
}

TEST(EngagementCallTest, CallsWaitingInTheQueueShareOneTurn)
{
    Harness harness;
    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.feed(8823, "克莱茵出来一下", harness.now + 1, true);
    EXPECT_EQ(harness.submittedTurns.size(), 1U) << "还没开始，合成一轮";
    harness.runQueued();

    ASSERT_EQ(harness.agentHistories.size(), 1U);
    const std::string &material = harness.agentHistories.front().back().content;
    EXPECT_NE(material.find("Klein 在吗"), std::string::npos);
    EXPECT_NE(material.find("克莱茵出来一下"), std::string::npos);
}

TEST(EngagementCallTest, FailedTurnIsNotRetriedAndTheNextCallStillCounts)
{
    CalledHarness harness;
    harness.turnResponses = {failedResponse()};
    harness.runQueued();
    harness.service->pump(harness.now + 3);
    EXPECT_TRUE(harness.submittedTurns.empty()) << "失败的那一轮算领走了，不重试";

    harness.now += 10;
    harness.feed(8823, "Klein 人呢", harness.now, true);
    harness.runQueued();
    EXPECT_EQ(harness.agentHistories.size(), 2U);
}

TEST(EngagementCallTest, ExceptionInTheModelCallDoesNotBlockLaterCalls)
{
    CalledHarness harness;
    harness.duringModelCall = [] { throw std::runtime_error("模型出错"); };
    EXPECT_THROW(harness.runQueued(), std::runtime_error);
    EXPECT_FALSE(harness.service->sessionOf(8823)->running);

    harness.now += 10;
    harness.feed(8823, "Klein 人呢", harness.now, true);
    harness.runQueued();
    EXPECT_EQ(harness.agentHistories.size(), 2U);
}

// 提交在会话锁外：提交接口当场就能回头来问会话
TEST(EngagementCallTest, SubmitsOutsideTheSessionLock)
{
    Harness harness;
    int submits = 0;
    harness.service->setSubmitTurn(
        [&](std::uint64_t group)
        {
            EXPECT_TRUE(harness.service->sessionOf(group)->queued);
            ++submits;
            return true;
        });
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.feed(8824, "Klein 在吗", harness.now, true);
    EXPECT_EQ(submits, 2);
}

TEST(EngagementCallTest, FullQueueIsSubmittedAgainByTheNextPump)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.refusedSubmits = 2;
    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.service->pump(harness.now + 3);
    ASSERT_TRUE(harness.submittedTurns.empty());
    harness.service->pump(harness.now + 6);
    ASSERT_EQ(harness.submittedTurns.size(), 1U) << "队列有空位了就补交";
    harness.service->pump(harness.now + 9);
    EXPECT_EQ(harness.submittedTurns.size(), 1U) << "交出去之后不重复交";
    harness.runQueued();
    EXPECT_EQ(harness.agentHistories.size(), 1U);
}

// 入场轮她决定不加入（沉默，或者按提问里说的用 leave_topic），可期间又有人叫：不收场，接着看那一句
TEST(EngagementCallTest, EntryTurnDeclinedStaysForTheNewCall)
{
    for (const ChatResponse &declined : {passResponse(), leaveResponse("不是在叫我")})
    {
        CalledHarness harness;
        harness.feed(8824, "昨天克莱茵那个梗", harness.now, true);
        harness.submittedTurns = {8824};
        harness.duringModelCall = [&harness] { harness.feed(8824, "Klein 问你呢", harness.now + 1, true); };
        harness.turnResponses = {declined, sayResponse("在")};
        harness.runQueued();

        ASSERT_EQ(harness.agentHistories.size(), 2U);
        EXPECT_NE(harness.agentHistories[1].back().content.find("有人叫了你的名字或回复了你"), std::string::npos);
        EXPECT_EQ(harness.service->sessionOf(8824)->state, EngagementState::Active);
        EXPECT_EQ(harness.sender->texts, std::vector<std::string>{"在"});
    }
}

TEST(EngagementCallTest, LeavingWhileCalledOpensANewSessionForThatCall)
{
    CalledHarness harness;
    harness.callWhileThinking("Klein 先别走");
    harness.turnResponses = {leaveResponse("聊完了", "先撤了"), sayResponse("怎么啦")};
    harness.runQueued();

    ASSERT_EQ(harness.agentHistories.size(), 2U);
    EXPECT_NE(harness.agentHistories[1].back().content.find("提到你的那句是：「Klein 先别走」"), std::string::npos);
    EXPECT_EQ(harness.sender->texts, (std::vector<std::string>{"先撤了", "怎么啦"}));
    EXPECT_EQ(harness.service->sessionOf(8823)->topicLine, "Klein 先别走");
}

// 离场后重新开一段，照样受提名字的次数限制：刚因提名字开过，最小间隔还没到
TEST(EngagementCallTest, LeavingWhileCalledStillRespectsTheActivationBudget)
{
    Harness harness;
    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.runQueued();                                    // 入场轮沉默：收场
    harness.service->onAtActivated(8823, "@Klein 来聊聊"); // 被 @ 又开了一段
    harness.now += 10;
    harness.feed(8823, "Klein 第一句", harness.now, true);
    harness.duringModelCall = [&harness] { harness.feed(8823, "Klein 先别走", harness.now + 1, true); };
    harness.turnResponses = {leaveResponse("聊完了")};
    harness.runQueued();

    EXPECT_EQ(harness.agentHistories.size(), 2U);
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
}

// ===== 会话到了消息量上限：正等着的那一声不丢（#20 的尾巴）=====
namespace
{
constexpr int kMessageCap = 300; // 同 kMaxSessionMessages

// 群里一直有人说话，直到这一段到了上限
void fillToCap(Harness &harness, std::uint64_t group = 8823)
{
    while (harness.service->sessionOf(group)->messagesSeen < kMessageCap)
        harness.feed(group, "群聊", harness.now);
}

// 另开了一段，就是为了看那一句
void expectReopenedFor(Harness &harness, const std::string &call)
{
    const auto session = harness.service->sessionOf(8823);
    EXPECT_EQ(session->state, EngagementState::Active);
    EXPECT_EQ(session->topicLine, call);
    EXPECT_EQ(session->messagesSeen, 0);
    EXPECT_EQ(harness.submittedTurns.size(), 1U);
    harness.runQueued();
    ASSERT_EQ(harness.agentHistories.size(), 1U) << "只看一次";
    EXPECT_NE(harness.agentHistories.front().back().content.find("提到你的那句是：「" + call + "」"),
              std::string::npos);
}
} // namespace

// 那一轮已经在排队：排着的那个任务接着看新的一段，不多交一次
TEST(EngagementMessageCapTest, PumpKeepsTheQueuedCall)
{
    CalledHarness harness;
    fillToCap(harness);
    harness.service->pump(harness.now);
    expectReopenedFor(harness, "Klein 第一句");
}

// 队列满了没交出去：新的一段要由 pump 交
TEST(EngagementMessageCapTest, PumpSubmitsTheCallTheQueueRefused)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.refusedSubmits = 1;
    harness.feed(8823, "Klein 在吗", harness.now, true);
    ASSERT_TRUE(harness.submittedTurns.empty());
    fillToCap(harness);
    harness.service->pump(harness.now);
    expectReopenedFor(harness, "Klein 在吗");
}

// pump 还没看到，排着的那一轮先开始了：它领走的那一声也要看
TEST(EngagementMessageCapTest, TurnThatFindsTheCapKeepsItsCall)
{
    CalledHarness harness;
    fillToCap(harness);
    harness.submittedTurns.clear();
    harness.service->runTurn(8823);
    EXPECT_TRUE(harness.agentHistories.empty());
    EXPECT_FALSE(harness.service->sessionOf(8823)->running);
    expectReopenedFor(harness, "Klein 第一句");
}

// 提名字开的那一段，入场轮还没轮到就满了：开这一段的那一句也是正等着的一声
TEST(EngagementMessageCapTest, NameEntryStillWaitingIsACallToo)
{
    Harness harness;
    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.now += 61; // 过了提名字的最小间隔
    fillToCap(harness);
    harness.service->pump(harness.now);
    expectReopenedFor(harness, "Klein 在吗");
}

// 没人在等：照旧收场
TEST(EngagementMessageCapTest, WithoutAWaitingCallItJustEnds)
{
    CalledHarness harness;
    harness.runQueued(); // 那一声已经看过
    fillToCap(harness);
    harness.service->pump(harness.now);
    EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "forced: 消息量达上限");
    EXPECT_TRUE(harness.submittedTurns.empty());
}

// 重新开一段照样受提名字的次数限制：刚因提名字开过，最小间隔还没到
TEST(EngagementMessageCapTest, ReopeningRespectsTheActivationBudget)
{
    for (const bool seenByPump : {true, false})
    {
        SCOPED_TRACE(seenByPump ? "pump 收场" : "这一轮开始时收场");
        Harness harness;
        harness.feed(8823, "Klein 在吗", harness.now, true);
        harness.runQueued();                                   // 入场轮沉默：收场
        harness.service->onAtActivated(8823, "@Klein 来聊聊"); // 被 @ 又开了一段
        harness.feed(8823, "Klein 第一句", harness.now, true);
        fillToCap(harness);
        if (seenByPump)
            harness.service->pump(harness.now);
        harness.runQueued();
        EXPECT_EQ(harness.agentHistories.size(), 1U) << "只有入场那一轮";
        EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "forced: 消息量达上限");
    }
}

// 被请走之后群里再热闹、再有人叫，也不开新的一段
TEST(EngagementMessageCapTest, SentAwayStaysAway)
{
    CalledHarness harness;
    fillToCap(harness);
    harness.service->leaveTopic(8823, true, "被请走了");
    harness.feed(8823, "Klein 人呢", harness.now, true);
    harness.service->pump(harness.now);
    harness.runQueued();
    EXPECT_TRUE(harness.agentHistories.empty());
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
}

// 她正在想的时候到了上限：先把这一轮说完，说完那一刻就收场
TEST(EngagementMessageCapTest, TurnInProgressFinishesThenTheSessionEnds)
{
    CalledHarness harness;
    harness.duringModelCall = [&harness]
    {
        fillToCap(harness);
        harness.service->pump(harness.now);
    };
    harness.turnResponses = {sayResponse("回第一句")};
    harness.runQueued();

    EXPECT_EQ(harness.sender->texts, std::vector<std::string>{"回第一句"});
    EXPECT_EQ(harness.agentHistories.size(), 1U);
    EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "forced: 消息量达上限");
    EXPECT_FALSE(harness.service->sessionOf(8823)->running);
}

// 想的时候又有人叫：说完收场，另开一段看那一句，不在旧的那段里再来一轮
TEST(EngagementMessageCapTest, CallDuringTheLastTurnGetsANewSession)
{
    for (const int refused : {0, 1})
    {
        SCOPED_TRACE(refused == 0 ? "已经在排队" : "队列满了没交出去");
        CalledHarness harness;
        harness.duringModelCall = [&harness, refused]
        {
            harness.refusedSubmits = refused;
            harness.feed(8823, "Klein 第二句", harness.now, true);
            fillToCap(harness);
        };
        harness.turnResponses = {sayResponse("回第一句"), sayResponse("回第二句")};
        harness.submittedTurns.clear();
        harness.service->runTurn(8823);
        EXPECT_EQ(harness.service->sessionOf(8823)->topicLine, "Klein 第二句");
        EXPECT_EQ(harness.service->sessionOf(8823)->messagesSeen, 0);

        harness.service->pump(harness.now + 3);
        EXPECT_EQ(harness.submittedTurns.size(), 1U);
        harness.runQueued();
        EXPECT_EQ(harness.sender->texts, (std::vector<std::string>{"回第一句", "回第二句"}));
        ASSERT_EQ(harness.agentHistories.size(), 2U);
        EXPECT_NE(harness.agentHistories[1].back().content.find("提到你的那句是：「Klein 第二句」"), std::string::npos);
    }
}

// 次数用完了不另开；已经排上的那个任务也不能在旧的那段里再来一轮
TEST(EngagementMessageCapTest, NoFurtherTurnInTheFullSession)
{
    Harness harness;
    harness.feed(8823, "Klein 在吗", harness.now, true); // 用掉一次，最小间隔还没到
    harness.duringModelCall = [&harness]
    {
        harness.feed(8823, "Klein 第二句", harness.now, true);
        fillToCap(harness);
    };
    harness.turnResponses = {sayResponse("在")};
    harness.runQueued();
    EXPECT_EQ(harness.agentHistories.size(), 1U);
    EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "forced: 消息量达上限");
}

// 这一轮抛了异常也照样收场
TEST(EngagementMessageCapTest, TurnThatThrowsStillEndsTheFullSession)
{
    CalledHarness harness;
    harness.duringModelCall = [&harness]
    {
        fillToCap(harness);
        throw std::runtime_error("模型出错");
    };
    EXPECT_THROW(harness.runQueued(), std::runtime_error);
    EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "forced: 消息量达上限");
}

// 队列一直满着、那一声没交出去，群里又静了下来：收场时照样另开一段去看
TEST(EngagementCallTest, CallTheQueueKeptRefusingSurvivesTheQuietEnding)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.refusedSubmits = 1;
    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.now += 10 * 60;
    harness.service->pump(harness.now);

    EXPECT_EQ(harness.service->sessionOf(8823)->startTs, harness.now) << "另开了一段";
    ASSERT_EQ(harness.submittedTurns.size(), 1U);
    harness.runQueued();
    ASSERT_EQ(harness.agentHistories.size(), 1U);
    EXPECT_NE(harness.agentHistories.front().back().content.find("提到你的那句是：「Klein 在吗」"), std::string::npos);
}

TEST(EngagementCallTest, CallWhileBeingSentAwayIsIgnored)
{
    CalledHarness harness;
    harness.callWhileThinking("Klein 真走啊");
    ChatResponse away = leaveResponse("被请走了");
    away.tool_calls.front().arguments = R"({"reason":"被请走了","step_back":true})";
    harness.turnResponses = {away};
    harness.runQueued();
    harness.service->pump(harness.now + 3);

    EXPECT_EQ(harness.agentHistories.size(), 1U);
    EXPECT_TRUE(harness.submittedTurns.empty());
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
}

TEST(EngagementCallTest, FailedEntryTurnClosesAsIfSheNeverCameIn)
{
    Harness harness;
    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.turnResponses = {failedResponse()};
    harness.runQueued();
    EXPECT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);

    ColdFlow flow(harness);
    flow.setMembers(200);
    flow.warm(3, 4);
    harness.turnResponses = {failedResponse()};
    flow.spike(12);
    EXPECT_TRUE(harness.turnResponses.empty()) << "冷入场轮跑过了";
    EXPECT_EQ(harness.service->sessionOf(77500)->state, EngagementState::Ended);
}

TEST(EngagementCallTest, FailedEntryTurnStillLooksAtTheNewCall)
{
    Harness harness;
    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.duringModelCall = [&harness] { harness.feed(8823, "Klein 回我", harness.now + 1, true); };
    harness.turnResponses = {failedResponse(), sayResponse("来了")};
    harness.runQueued();
    EXPECT_EQ(harness.sender->texts, std::vector<std::string>{"来了"});
}

TEST(EngagementCallTest, PumpStartsNothingWhileSheIsThinking)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    harness.service->onAtAnswered(8823); // 她刚开过口：追问窗口开着
    harness.feed(8823, "现场消息", harness.now);
    harness.duringModelCall = [&harness] { harness.service->pump(harness.now + 10); };
    harness.service->runTurn(8823);
    EXPECT_TRUE(harness.submittedTurns.empty()) << "这几句正在看";
}

// 同一秒里离场又重新开了一段：旧的那一轮不能算到新的一段头上
TEST(EngagementCallTest, TurnOfAReplacedSessionIsDroppedEvenInTheSameSecond)
{
    CalledHarness harness;
    harness.now = harness.service->sessionOf(8823)->startTs;
    harness.duringModelCall = [&harness]
    {
        harness.service->leaveTopic(8823, false, "聊完了");
        harness.service->onAtActivated(8823, "新话题");
    };
    harness.turnResponses = {sayResponse("旧话题的回答")};
    harness.runQueued();
    EXPECT_TRUE(harness.sender->texts.empty());
    EXPECT_EQ(harness.service->sessionOf(8823)->turnCount, 0);
}

// 排队的那一轮还没跑，会话就沉寂收场，又被 @ 开了新的一段：@ 由普通回复回答，这一轮没有要看的
TEST(EngagementCallTest, QueuedTurnWhoseSessionIsGoneDoesNothing)
{
    CalledHarness harness;
    harness.now += 11 * 60;
    harness.service->pump(harness.now);
    ASSERT_EQ(harness.service->sessionOf(8823)->state, EngagementState::Ended);
    harness.service->onAtActivated(8823, "新话题");
    harness.runQueued();
    EXPECT_TRUE(harness.agentHistories.empty());

    harness.feed(8823, "Klein 在吗", harness.now, true);
    harness.runQueued();
    EXPECT_EQ(harness.agentHistories.size(), 1U) << "之后再叫照常";
}

TEST(EngagementColdTest, LearningStateSurvivesRestart)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/c.db";
    BotIdentity bot;
    bot.id = 987654321;
    bot.name = "Klein";
    const Live<BotIdentity> liveBot{bot};
    const std::uint64_t group = 77501;

    std::int64_t now = 1'000'000;
    auto store1 = std::make_unique<GroupContextStore>(dbPath);
    Live<AffectOptions> affect{AffectOptions{}};
    EngagementService first(liveBot, store1.get(), affect, nullptr, [&now] { return now; });
    first.setMemberProvider([](std::uint64_t) { return 100L; });

    // 学习基线 4 小时（每小时 40 条）
    for (int hour = 0; hour < 4; ++hour)
    {
        for (int i = 0; i < 40; ++i)
        {
            now += 900;
            auto rec = record(group, 42, "小白", "日常" + std::to_string(hour * 40 + i), now);
            store1->append(rec);
            first.onGroupMessage(rec, false);
        }
        now += 120;
    }
    store1.reset(); // "重启"

    // 重启后：武装期与基线从库恢复 → 立即武装，小尖峰直接触发（无需再等 2 小时）
    auto store2 = std::make_unique<GroupContextStore>(dbPath);
    EngagementService second(liveBot, store2.get(), affect, nullptr, [&now] { return now; });
    second.setMemberProvider([](std::uint64_t) { return 100L; });
    std::vector<std::uint64_t> submitted;
    second.setSubmitTurn([&](std::uint64_t g) { submitted.push_back(g); return true; });

    now += 30;
    for (int i = 0; i < 14; ++i)
    {
        now += 8;
        auto rec = record(group, 42, "小白", "聊爆了" + std::to_string(i), now);
        store2->append(rec);
        second.onGroupMessage(rec, false);
    }
    now += 61;
    second.pump(now);
    ASSERT_FALSE(submitted.empty()) << "重启后武装期不应重置";
    EXPECT_EQ(submitted.front(), group);
}

// M1 影子记录：主动接话与沉默都产出一决策一执行，动作不变。
TEST(EngagementDecisionRecordTest, RecordsSpeakAndPassWithSharedContract)
{
    Harness harness;
    affect::DecisionStore store(harness.directory.path() + "/affect.db");
    store.open(); // 决策库延迟打开（配置实时生效 L2.c）
    ASSERT_TRUE(store.isOpen());
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    harness.service->setDecisionRecorder(&recorder);

    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sayResponse("接一句"));
    harness.service->runTurn(8823);

    auto decisions = store.recentDecisions(10);
    ASSERT_EQ(decisions.size(), 1U);
    EXPECT_EQ(decisions.front().source, "engagement_turn");
    EXPECT_EQ(decisions.front().plan.action, "group_say");
    EXPECT_EQ(decisions.front().createdAt, harness.now);
    EXPECT_EQ(store.executionCount(decisions.front().decisionId), 1U);

    harness.now += 60;
    harness.feed(8823, "又来一条", harness.now);
    harness.turnResponses.push_back(passResponse());
    harness.service->runTurn(8823);

    decisions = store.recentDecisions(10);
    ASSERT_EQ(decisions.size(), 2U);
    bool foundSilence = false;
    for (const auto &decision : decisions)
    {
        if (decision.plan.action == "no_reply")
        {
            foundSilence = true;
            EXPECT_EQ(store.executionCount(decision.decisionId), 1U);
        }
    }
    EXPECT_TRUE(foundSilence);
}

// 提名字入场轮由她本人决定：沉默/离场都不发言，并留下 engagement_turn 决策记录
//（日后据此看"她选择了沉默"）。入场轮沉默沿用 Entry 语义：计一拍 pass，会话不收场
TEST(EngagementDecisionRecordTest, NameMentionEntryPassStaysQuietAndRecordsNoReply)
{
    Harness harness;
    affect::DecisionStore store(harness.directory.path() + "/affect.db");
    store.open(); // 决策库延迟打开（配置实时生效 L2.c）
    ASSERT_TRUE(store.isOpen());
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    harness.service->setDecisionRecorder(&recorder);

    // 只是在聊她，不是叫她：入场轮选沉默
    harness.feed(8823, "昨天克莱茵那个梗笑死我了", harness.now, true);
    ASSERT_EQ(harness.submittedTurns.size(), 1U);
    harness.turnResponses.push_back(passResponse());
    harness.service->runTurn(8823);

    EXPECT_TRUE(harness.sender->texts.empty()) << "她选择沉默，不发言";
    auto session = harness.service->sessionOf(8823);
    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->state, EngagementState::Ended) << "入场轮沉默 = 不加入，直接收场";
    EXPECT_NE(session->wanted, TurnReason::NameEntry);
    auto decisions = store.recentDecisions(10);
    ASSERT_EQ(decisions.size(), 1U);
    EXPECT_EQ(decisions.front().source, "engagement_turn");
    EXPECT_EQ(decisions.front().plan.action, "no_reply");
    EXPECT_EQ(store.executionCount(decisions.front().decisionId), 1U);

    // 另一个群：入场轮选 leave_topic（无最后一句）→ 不发言、会话结束
    harness.now += 5;
    harness.feed(8824, "克莱茵这个名字挺好听", harness.now, true);
    ASSERT_EQ(harness.submittedTurns.size(), 2U);
    harness.turnResponses.push_back(leaveResponse("只是在聊我，不是叫我"));
    harness.service->runTurn(8824);

    EXPECT_TRUE(harness.sender->texts.empty());
    EXPECT_EQ(harness.service->sessionOf(8824)->state, EngagementState::Ended);
    decisions = store.recentDecisions(10);
    ASSERT_EQ(decisions.size(), 2U);
    bool foundLeave = false;
    for (const auto &decision : decisions)
    {
        if (decision.plan.action == "leave_topic")
        {
            foundLeave = true;
            EXPECT_EQ(decision.source, "engagement_turn");
        }
    }
    EXPECT_TRUE(foundLeave);
}

// ---- R1.b 决策点影子接线 ----
namespace
{
// 执行记录读回（status + deviation_reason）：DecisionStore 没有按决策列执行的读接口
std::vector<std::pair<std::string, std::string>> executionsOf(const std::string &dbPath,
                                                              const std::string &decisionId)
{
    std::vector<std::pair<std::string, std::string>> rows;
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
    {
        sqlite3_close(db);
        return rows;
    }
    sqlite3_stmt *statement = nullptr;
    sqlite3_prepare_v2(db,
                       "SELECT status, deviation_reason FROM affect_executions"
                       " WHERE decision_id=?1 ORDER BY created_at, execution_id;",
                       -1, &statement, nullptr);
    sqlite3_bind_text(statement, 1, decisionId.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(statement) == SQLITE_ROW)
        rows.emplace_back(reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)),
                          reinterpret_cast<const char *>(sqlite3_column_text(statement, 1)));
    sqlite3_finalize(statement);
    sqlite3_close(db);
    return rows;
}

// 一行决策 + 它的执行，去掉随机 ID 后序列化，用于整行对拍
std::string decisionRowWithoutIds(const affect::DecisionRecord &decision, const std::string &dbPath)
{
    std::string row = std::to_string(decision.createdAt) + "|" + decision.source + "|" +
                      std::to_string(decision.groupId) + "|" + std::to_string(decision.userId) +
                      "|" + decision.triggerMessageId + "|" + decision.plan.toJson().dump() + "|" +
                      decision.policyVersion + "|" + decision.planVersion + "|" +
                      decision.stateJson + "|" + decision.fallbackReason;
    for (const auto &[status, deviation] : executionsOf(dbPath, decision.decisionId))
        row += "|exec:" + status + "/" + deviation;
    return row;
}

std::string flattenHistory(const std::vector<ChatMessage> &history)
{
    std::string flat;
    for (const ChatMessage &message : history)
    {
        flat += message.role + ":" + message.content + ":" + message.tool_call_id;
        for (const ToolCallRequest &call : message.tool_calls)
            flat += "[" + call.id + "," + call.name + "," + call.arguments + "]";
        flat += "\n";
    }
    return flat;
}

// 一次固定剧本（两拍 lull：先说一句、再沉默）在给定策略下的全部可观测输出
struct TurnTranscript
{
    std::vector<std::string> contracts;
    std::vector<std::string> histories;
    std::vector<std::vector<std::string>> schemas;
    std::vector<std::string> texts;
    std::vector<std::string> decisionRows; // 时间升序
    std::vector<affect::DecisionRecord> decisions;
    std::vector<std::vector<std::pair<std::string, std::string>>> executions;
};

const char *const kMaterialMarker = "原文标记甲乙丙";

TurnTranscript runTwoLullTurns(affect::DecisionPolicy *policy, bool setPolicy = true,
                               bool enforce = false)
{
    Harness harness;
    const std::string dbPath = harness.directory.path() + "/affect.db";
    affect::DecisionStore store(dbPath);
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    harness.service->setDecisionRecorder(&recorder);
    if (setPolicy)
    {
        harness.service->setPolicy(policy);
        harness.setEnforce(enforce);
    }

    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, std::string("现场消息") + kMaterialMarker, harness.now);
    harness.turnResponses.push_back(sayResponse("接一句"));
    harness.service->runTurn(8823);
    harness.now += 60;
    harness.feed(8823, "又来一条", harness.now);
    harness.turnResponses.push_back(passResponse());
    harness.service->runTurn(8823);

    TurnTranscript transcript;
    transcript.contracts = harness.agentContracts;
    for (const auto &history : harness.agentHistories)
        transcript.histories.push_back(flattenHistory(history));
    transcript.schemas = harness.agentSchemas;
    transcript.texts = harness.sender->texts;
    transcript.decisions = store.recentDecisions(10);
    std::reverse(transcript.decisions.begin(), transcript.decisions.end());
    for (const auto &decision : transcript.decisions)
    {
        transcript.decisionRows.push_back(decisionRowWithoutIds(decision, dbPath));
        transcript.executions.push_back(executionsOf(dbPath, decision.decisionId));
    }
    return transcript;
}

void expectSameRequestsAndActions(const TurnTranscript &actual, const TurnTranscript &legacy)
{
    EXPECT_EQ(actual.contracts, legacy.contracts);
    EXPECT_EQ(actual.histories, legacy.histories);
    EXPECT_EQ(actual.schemas, legacy.schemas);
    EXPECT_EQ(actual.texts, legacy.texts);
}

// judge 的计划 v2（经历层 E1）：说话类给做法与长度，不说不给
std::string judgeReply(const std::string &action)
{
    const bool quiet = action == "no_reply";
    return R"({"schema_version":2,"action":")" + action + R"(","reply_to":null,"move":")" +
           (quiet ? "" : "follow") + R"(","length":")" + (quiet ? "" : "one") +
           R"(","occasion":"群友在聊一个话题","why":"测试","tool_policy":")" +
           (quiet ? "none" : "inherit") + R"("})";
}
} // namespace

// 回执可能在投递的当下就到：执行记录要先在，关联键要对得上，不然这一条永远停在 queued
TEST(EngagementDecisionRecordTest, ExecutionIsRecordedBeforeTheReceiptCanArrive)
{
    Harness harness;
    const std::string dbPath = harness.directory.path() + "/affect.db";
    affect::DecisionStore store(dbPath);
    store.open();
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    harness.service->setDecisionRecorder(&recorder);
    harness.sender->onDeliver = [&recorder](const OutboundDelivery &delivery)
    { recorder.onReceipt({delivery.correlation_id, "sent", "700001", 0, ""}); };

    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sayResponse("接一句"));
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.sender->texts.size(), 1U);
    const auto decisions = store.recentDecisions(10);
    ASSERT_EQ(decisions.size(), 1U);
    const auto executions = executionsOf(dbPath, decisions.front().decisionId);
    ASSERT_EQ(executions.size(), 1U);
    EXPECT_EQ(executions.front().first, "sent");
}

// 影子期：judge 对 lull 建议 no_reply，但她照常被请求、照常说话；记录里是 judge 的计划、
// 执行标 shadow；请求体与无策略时逐字相同；state_json 是派生状态、不含材料原文
// 配置实时生效（L2.c）：与组合根相同的接线——记录器与策略外壳始终存在、读同一组 affect 活值。
// affect.enabled=false 时请求、工具、动作与没有记录器时逐字相同，决策库不打开（连文件都没有）；
// 打开并选 judge 后下一轮即经 judge 决策并记录；judge 的调用目标每次决策时解析，调用的模型与
// 记录的 judge_model 成对；policy 改回 baseline 后下一轮按基线记录、不再调 judge
TEST(EngagementDecisionPointTest, AlwaysPresentShellFollowsLiveAffectSwitches)
{
    const TurnTranscript legacy = runTwoLullTurns(nullptr, false);

    Harness harness;
    const std::string dbPath = harness.directory.path() + "/affect.db";
    affect::DecisionStore store(dbPath);
    affect::DecisionRecorder recorder(store, harness.affect, [&harness] { return harness.now; });
    affect::BaselinePolicy baseline;
    std::string judgeModel = "judge-a";
    std::vector<std::string> judgeCalls; // 每次 worker 调用实际用的模型
    affect::JudgePolicy judge(
        [&judgeModel, &judgeCalls](std::uint64_t) -> affect::JudgePolicy::Target
        {
            const std::string model = judgeModel;
            return {[model, &judgeCalls](const std::string &, const std::string &)
                    {
                        judgeCalls.push_back(model);
                        return judgeReply("group_say");
                    },
                    model};
        });
    affect::SwitchingPolicy shell(harness.affect, baseline, judge);
    harness.service->setDecisionRecorder(&recorder);
    harness.service->setPolicy(&shell);

    const auto lullTurn = [&harness](const std::string &text, ChatResponse response)
    {
        harness.feed(8823, text, harness.now);
        harness.turnResponses.push_back(std::move(response));
        harness.service->runTurn(8823);
        harness.now += 60;
    };
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, std::string("现场消息") + kMaterialMarker, harness.now);
    harness.turnResponses.push_back(sayResponse("接一句"));
    harness.service->runTurn(8823);
    harness.now += 60;
    harness.feed(8823, "又来一条", harness.now);
    harness.turnResponses.push_back(passResponse());
    harness.service->runTurn(8823);

    // affect 关着：与没有记录器、没有策略时逐字相同；不打开决策库
    EXPECT_EQ(harness.agentContracts, legacy.contracts);
    EXPECT_EQ(harness.agentSchemas, legacy.schemas);
    EXPECT_EQ(harness.sender->texts, legacy.texts);
    ASSERT_EQ(harness.agentHistories.size(), legacy.histories.size());
    for (std::size_t index = 0; index < legacy.histories.size(); ++index)
        EXPECT_EQ(flattenHistory(harness.agentHistories[index]), legacy.histories[index]);
    EXPECT_TRUE(judgeCalls.empty());
    EXPECT_FALSE(store.isOpen());
    EXPECT_FALSE(std::filesystem::exists(dbPath)) << "没启用过就没有决策表";

    // 打开并选 judge：下一轮即经 judge
    AffectOptions on;
    on.enabled = true;
    on.policy = "judge";
    harness.affect.set(on);
    lullTurn("第三条", sayResponse("再接一句"));
    ASSERT_EQ(judgeCalls, (std::vector<std::string>{"judge-a"}));
    ASSERT_TRUE(store.isOpen());
    std::vector<affect::DecisionRecord> decisions = store.recentDecisions(10);
    ASSERT_EQ(decisions.size(), 1U);
    EXPECT_EQ(decisions.front().policyVersion, "judge_v2");
    EXPECT_EQ(nlohmann::json::parse(decisions.front().stateJson)["judge_model"], "judge-a");

    // 换 judge 模型（等同 affect.judge_model 重载）：下一次决策调用新模型、记录新标签
    judgeModel = "judge-b";
    lullTurn("第四条", sayResponse("又接一句"));
    ASSERT_EQ(judgeCalls, (std::vector<std::string>{"judge-a", "judge-b"}));
    decisions = store.recentDecisions(1);
    ASSERT_EQ(decisions.size(), 1U);
    EXPECT_EQ(nlohmann::json::parse(decisions.front().stateJson)["judge_model"], "judge-b");

    // policy 改回 baseline：下一轮按基线记录，不再调 judge；预算状态留在 judge 里
    AffectOptions baselineOn = on;
    baselineOn.policy = "baseline";
    harness.affect.set(baselineOn);
    lullTurn("第五条", sayResponse("还接一句"));
    EXPECT_EQ(judgeCalls.size(), 2U);
    decisions = store.recentDecisions(1);
    ASSERT_EQ(decisions.size(), 1U);
    EXPECT_EQ(decisions.front().policyVersion, "baseline_v2.4.1");
    EXPECT_EQ(store.decisionCount(), 3U);
    EXPECT_EQ(judge.callsThisHour(8823), 2);
}

TEST(EngagementDecisionPointTest, ShadowJudgeRecordsPlanButKeepsBaselineAction)
{
    const TurnTranscript legacy = runTwoLullTurns(nullptr, false);

    std::vector<std::string> judgePrompts;
    affect::JudgePolicy judge(
        [&judgePrompts](const std::string &, const std::string &user)
        {
            judgePrompts.push_back(user);
            return judgeReply("no_reply");
        },
        "judge-model");
    const TurnTranscript shadow = runTwoLullTurns(&judge);

    expectSameRequestsAndActions(shadow, legacy);
    ASSERT_EQ(shadow.texts.size(), 1U) << "计划说 no_reply，影子期她仍照常说了";
    ASSERT_EQ(judgePrompts.size(), 2U);
    EXPECT_NE(judgePrompts.front().find(kMaterialMarker), std::string::npos)
        << "原文只在内存里给 judge";

    ASSERT_EQ(shadow.decisions.size(), 2U);
    for (std::size_t index = 0; index < shadow.decisions.size(); ++index)
    {
        const affect::DecisionRecord &decision = shadow.decisions[index];
        EXPECT_EQ(decision.source, "engagement_turn");
        EXPECT_EQ(decision.plan.action, "no_reply");
        EXPECT_EQ(decision.policyVersion, "judge_v2");
        EXPECT_EQ(decision.planVersion, "judge_plan_v2");
        EXPECT_TRUE(decision.fallbackReason.empty());
        const nlohmann::json state = nlohmann::json::parse(decision.stateJson);
        EXPECT_EQ(state["trigger_kind"], "lull");
        EXPECT_TRUE(state.contains("turn_count"));
        EXPECT_EQ(state["judge_model"], "judge-model");
        EXPECT_TRUE(state.contains("judge_latency_ms"));
        EXPECT_EQ(decision.stateJson.find(kMaterialMarker), std::string::npos)
            << "state_json 不得含群聊原文";
        ASSERT_EQ(shadow.executions[index].size(), 1U);
        EXPECT_EQ(shadow.executions[index].front().second, "shadow");
    }
    EXPECT_EQ(shadow.executions[0].front().first, "queued");
    EXPECT_EQ(shadow.executions[1].front().first, "skipped");
    EXPECT_EQ(nlohmann::json::parse(shadow.decisions[1].stateJson)["turn_count"], 1)
        << "会话统计取自锁内快照";
}

// 基线策略：不装配 card、不调 decide，记录与未设策略时整行一致（含 state_json="{}"）
TEST(EngagementDecisionPointTest, BaselinePolicyRecordsIdenticalToLegacy)
{
    const TurnTranscript legacy = runTwoLullTurns(nullptr, false);
    affect::BaselinePolicy baseline;
    const TurnTranscript withBaseline = runTwoLullTurns(&baseline);

    expectSameRequestsAndActions(withBaseline, legacy);
    ASSERT_EQ(legacy.decisionRows.size(), 2U);
    EXPECT_EQ(withBaseline.decisionRows, legacy.decisionRows);
    EXPECT_EQ(legacy.decisions[0].stateJson, "{}");
    EXPECT_EQ(legacy.decisions[0].plan.action, "group_say");
    EXPECT_EQ(legacy.decisions[1].plan.action, "no_reply");
    EXPECT_EQ(legacy.executions[0].front().second, "");
}

// 空策略（含 enforce=true）等价基线
TEST(EngagementDecisionPointTest, NullPolicyBehavesAsBaseline)
{
    const TurnTranscript legacy = runTwoLullTurns(nullptr, false);
    const TurnTranscript nullPolicy = runTwoLullTurns(nullptr, true, true);
    expectSameRequestsAndActions(nullPolicy, legacy);
    EXPECT_EQ(nullPolicy.decisionRows, legacy.decisionRows);
}

// 追问窗口轮：提问文本与工具表与改前一致，card 标 follow_up_window
TEST(EngagementDecisionPointTest, FollowUpWindowTurnKeepsRequestBody)
{
    const auto runScenario = [](affect::DecisionPolicy *policy, std::string *triggerKind)
    {
        Harness harness;
        const std::string dbPath = harness.directory.path() + "/affect.db";
        affect::DecisionStore store(dbPath);
        affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
        harness.service->setDecisionRecorder(&recorder);
        harness.service->setPolicy(policy);

        harness.service->onAtActivated(8823, "崩三前瞻");
        harness.feed(8823, "主持人lulu", harness.now);
        harness.turnResponses.push_back(sayResponse("lulu是谁？"));
        harness.service->runTurn(8823);
        harness.now += 3;
        harness.feed(8823, "崩三前瞻主持人", harness.now);
        harness.now += 5;
        harness.service->pump(harness.now);
        EXPECT_EQ(harness.submittedTurns.size(), 1U);
        EXPECT_EQ(harness.service->sessionOf(8823)->wanted, TurnReason::FollowUpWindow);
        harness.service->runTurn(8823);
        EXPECT_FALSE(harness.service->sessionOf(8823)->wanted.has_value());

        if (triggerKind != nullptr)
        {
            const auto decisions = store.recentDecisions(1);
            *triggerKind = decisions.empty()
                ? std::string()
                : nlohmann::json::parse(decisions.front().stateJson).value("trigger_kind", "");
        }
        std::vector<std::string> requests;
        for (std::size_t index = 0; index < harness.agentHistories.size(); ++index)
            requests.push_back(harness.agentContracts[index] + "\n" +
                               flattenHistory(harness.agentHistories[index]));
        return requests;
    };

    const std::vector<std::string> legacy = runScenario(nullptr, nullptr);
    affect::JudgePolicy judge([](const std::string &, const std::string &)
                              { return judgeReply("group_say"); },
                              "judge-model");
    std::string triggerKind;
    const std::vector<std::string> shadow = runScenario(&judge, &triggerKind);
    ASSERT_EQ(legacy.size(), 2U);
    EXPECT_EQ(shadow, legacy);
    EXPECT_EQ(triggerKind, "follow_up_window");
}

// 五种轮次各一：card 的 trigger_kind 与来源
TEST(EngagementDecisionPointTest, CardTriggerKindPerTurn)
{
    Harness harness;
    const std::string dbPath = harness.directory.path() + "/affect.db";
    affect::DecisionStore store(dbPath);
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    harness.service->setDecisionRecorder(&recorder);
    affect::JudgePolicy judge(
        [](const std::string &, const std::string &) { return judgeReply("group_say"); },
        "judge-model");
    harness.service->setPolicy(&judge);
    const auto latestTrigger = [&store]()
    {
        const auto decisions = store.recentDecisions(1);
        const nlohmann::json state = nlohmann::json::parse(decisions.front().stateJson);
        return decisions.front().source + "/" + state.value("trigger_kind", "");
    };

    // lull：会话存活、无待执行标志
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.service->runTurn(8823);
    EXPECT_EQ(latestTrigger(), "engagement_turn/lull");

    // address：会话存活时被点名
    harness.now += 5;
    harness.feed(8823, "Klein 你觉得呢", harness.now, true);
    harness.turnResponses.push_back(sayResponse("我觉得可以"));
    harness.service->runTurn(8823);
    EXPECT_EQ(latestTrigger(), "engagement_turn/address");

    // follow_up_window：她刚开口，群友接了一句并静默
    harness.now += 3;
    harness.feed(8823, "哈哈", harness.now);
    harness.now += 5;
    harness.service->pump(harness.now);
    harness.service->runTurn(8823);
    EXPECT_EQ(latestTrigger(), "engagement_turn/follow_up_window");

    // name_mention：另一个群无会话时提到她的名字
    harness.now += 5;
    harness.feed(8824, "克莱茵这个名字挺好听", harness.now, true);
    harness.service->runTurn(8824);
    EXPECT_EQ(latestTrigger(), "engagement_turn/name_mention");

    // cold_spike：冷启动入场
    ColdFlow flow(harness);
    flow.setMembers(200);
    flow.warm(3, 4);
    flow.spike(12);
    EXPECT_EQ(latestTrigger(), "engagement_cold_entry/cold_spike");
}

// ---- R1.c 生效路径（affect.enforce=true）----
namespace
{
// 绕过 JudgePolicy::allowedActions、无条件给 no_reply 的策略：验证 enforce 侧的第二道守卫
class AlwaysSilentPolicy : public affect::DecisionPolicy
{
public:
    affect::Decision decide(const affect::SituationCard &, const std::string &) override
    {
        affect::Decision decision;
        decision.plan.action = "no_reply";
        decision.plan.toolPolicy = "none";
        return decision;
    }
    std::string version() const override { return "always_silent_v1"; }
    std::string planVersion() const override { return "always_silent_plan_v1"; }
};

struct EnforcedHarness
{
    Harness harness;
    affect::DecisionStore store{harness.directory.path() + "/affect.db"};
    affect::DecisionRecorder recorder{store, affectEnabled(), [this] { return harness.now; }};
    std::string judgeOutput;
    affect::JudgePolicy judge{[this](const std::string &, const std::string &) { return judgeOutput; },
                              "judge-model"};

    explicit EnforcedHarness(std::string output, affect::DecisionPolicy *policy = nullptr)
        : judgeOutput(std::move(output))
    {
        harness.service->setDecisionRecorder(&recorder);
        harness.service->setPolicy(policy != nullptr ? policy : &judge);
        harness.setEnforce(true);
    }

    std::string latestDeviation()
    {
        const auto decisions = store.recentDecisions(1);
        const auto rows = executionsOf(harness.directory.path() + "/affect.db",
                                       decisions.front().decisionId);
        return rows.empty() ? std::string("<none>") : rows.front().second;
    }

    std::string latestStatus()
    {
        const auto decisions = store.recentDecisions(1);
        const auto rows = executionsOf(harness.directory.path() + "/affect.db",
                                       decisions.front().decisionId);
        return rows.empty() ? std::string("<none>") : rows.front().first;
    }
};

std::string planWithTools(const std::string &toolPolicy, const std::string &allowedTools = "[]",
                          const std::string &move = "follow", const std::string &length = "one",
                          const std::string &replyTo = "null")
{
    return R"({"schema_version":2,"action":"group_say","reply_to":)" + replyTo +
           R"(,"move":")" + move + R"(","length":")" + length +
           R"(","occasion":"群友在聊一个话题","why":"测试","tool_policy":")" + toolPolicy +
           R"(","allowed_tools":)" + allowedTools + "}";
}
} // namespace

// lull 轮计划 no_reply：不调主模型，按 Pass 计数；冷启动入场计划 no_reply：直接收场
TEST(EngagementEnforceTest, EnforcedNoReplyOnLullSkipsMainModel)
{
    EnforcedHarness enforced(judgeReply("no_reply"));
    Harness &harness = enforced.harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sayResponse("不该被请求"));
    harness.service->runTurn(8823);

    EXPECT_TRUE(harness.agentContracts.empty()) << "计划沉默兑现：主模型未被请求";
    EXPECT_TRUE(harness.sender->texts.empty());
    EXPECT_EQ(harness.service->sessionOf(8823)->consecutivePasses, 1);
    const auto decisions = enforced.store.recentDecisions(1);
    EXPECT_EQ(decisions.front().plan.action, "no_reply");
    EXPECT_EQ(enforced.latestStatus(), "skipped");
    EXPECT_EQ(enforced.latestDeviation(), "") << "计划与实际一致，无偏差";

    ColdFlow flow(harness);
    flow.setMembers(200);
    flow.warm(3, 4);
    const std::size_t requestsBefore = harness.agentContracts.size();
    flow.spike(12);
    ASSERT_TRUE(harness.service->sessionOf(77500).has_value());
    EXPECT_EQ(harness.agentContracts.size(), requestsBefore) << "冷启动计划沉默也不请求主模型";
    EXPECT_EQ(harness.service->sessionOf(77500)->state, EngagementState::Ended);
    EXPECT_NE(harness.service->sessionOf(77500)->endReason.find("冷启动自决"), std::string::npos);
}

// enforce 侧第二道守卫：有人叫她的轮次（address）即使拿到 no_reply 也照常请求主模型
TEST(EngagementEnforceTest, EnforcedNoReplyNeverAppliesToAddressedTurns)
{
    AlwaysSilentPolicy silent;
    EnforcedHarness enforced("", &silent);
    Harness &harness = enforced.harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.now += 5;
    harness.feed(8823, "Klein 你觉得呢", harness.now, true);
    ASSERT_EQ(harness.service->sessionOf(8823)->wanted, TurnReason::Address);
    harness.turnResponses.push_back(sayResponse("我觉得可以"));
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.agentContracts.size(), 1U) << "被点名的轮次主模型必须被调用";
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(enforced.latestDeviation(), "model_override:group_say");
}

// allow_list：注册表工具按计划收窄，会话动词（group_say/leave_topic/recall_context）不动
TEST(EngagementEnforceTest, EnforcedAllowListTrimsRegistryToolsButKeepsVerbs)
{
    ToolRegistry registry;
    registry.registerTool(std::make_unique<FakeInspectTool>());
    registry.registerTool(std::make_unique<FakeWebSearchTool>());
    EnforcedHarness enforced(planWithTools("allow_list", R"(["klein_web_search"])"));
    Harness &harness = enforced.harness;
    harness.service->setTools(&registry, {"inspect_image", "klein_web_search"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.agentSchemas.size(), 1U);
    const std::vector<std::string> &schemas = harness.agentSchemas.front();
    EXPECT_TRUE(schemasMention(schemas, "group_say"));
    EXPECT_TRUE(schemasMention(schemas, "leave_topic"));
    EXPECT_TRUE(schemasMention(schemas, "recall_context"));
    EXPECT_TRUE(schemasMention(schemas, "klein_web_search"));
    EXPECT_FALSE(schemasMention(schemas, "inspect_image")) << "计划外的注册表工具被收窄";
    EXPECT_EQ(schemas.size(), 4U);
    const std::string &contract = harness.agentContracts.front();
    EXPECT_EQ(contract.find("瞥了一眼"), std::string::npos) << "被裁掉工具的使用规则不再出现";
    EXPECT_NE(contract.find("klein_web_search"), std::string::npos) << "开放工具的规则仍在";
}

// none：不给注册表工具，但她仍能说话（动词永远在）
TEST(EngagementEnforceTest, EnforcedNoneStillLetsHerSpeak)
{
    ToolRegistry registry;
    registry.registerTool(std::make_unique<FakeInspectTool>());
    EnforcedHarness enforced(planWithTools("none"));
    Harness &harness = enforced.harness;
    harness.service->setTools(&registry, {"inspect_image"});
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sayResponse("那我说一句"));
    harness.service->runTurn(8823);

    ASSERT_EQ(harness.agentSchemas.size(), 1U);
    EXPECT_FALSE(schemasMention(harness.agentSchemas.front(), "inspect_image"));
    EXPECT_TRUE(schemasMention(harness.agentSchemas.front(), "group_say"));
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    EXPECT_EQ(enforced.latestDeviation(), "");
}

// 她（L2）与计划不符：记下实际动作
TEST(EngagementEnforceTest, ModelOverrideRecordsDeviation)
{
    EnforcedHarness enforced(judgeReply("group_say"));
    Harness &harness = enforced.harness;
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(passResponse());
    harness.service->runTurn(8823);
    EXPECT_EQ(enforced.latestDeviation(), "model_override:no_reply");

    harness.now += 60;
    harness.feed(8823, "又来一条", harness.now);
    harness.turnResponses.push_back(leaveResponse("聊完了"));
    harness.service->runTurn(8823);
    EXPECT_EQ(enforced.latestDeviation(), "model_override:leave_topic");
}

// ---- 经历层 E1（ADR-027）：先定、再说、后核 ----
namespace
{
// 计划 v2 生效时的契约：今天的契约去掉“先看懂再开口……”整段语用清单，其余（机制、召回注记、
// 工具规则）逐字不变
std::string mechanismOnly(const std::string &legacyContract)
{
    const std::size_t from = legacyContract.find("先看懂再开口");
    const std::size_t to = legacyContract.find("\n\n[系统注] ", from);
    if (from == std::string::npos || to == std::string::npos)
        return "<契约里找不到语用段>";
    return legacyContract.substr(0, from) + legacyContract.substr(to);
}

// 计划生效时的主模型 seam（不追加服务契约）：与 Harness 的主 Agent 记进同一组向量、取同一个
// 回复队列，另外计数，用来确认这一轮走的是哪个 seam
void wirePlannedAgent(Harness &harness, int &calls)
{
    harness.service->setPlannedAgent(
        [&harness, &calls](const std::string &contract, const std::vector<ChatMessage> &history,
                           const std::vector<std::string> &schemas, const std::string &)
        {
            ++calls;
            harness.agentContracts.push_back(contract);
            harness.agentHistories.push_back(history);
            harness.agentSchemas.push_back(schemas);
            if (harness.turnResponses.empty())
                return passResponse();
            ChatResponse response = harness.turnResponses.front();
            harness.turnResponses.erase(harness.turnResponses.begin());
            return response;
        });
}

// 一拍 lull：开会话、一条带 message_id 的群友消息（可回应的消息），她按给定回复（可多个，重说用）
void lullWithCandidate(Harness &harness, std::vector<ChatResponse> responses)
{
    harness.service->onAtActivated(8823, "话题");
    GroupMessageRecord value = record(8823, 77, "老余", "普鸭的挺好听的", harness.now);
    value.messageId = "m-1";
    harness.store->append(value);
    harness.service->onGroupMessage(value, false);
    for (ChatResponse &response : responses)
        harness.turnResponses.push_back(std::move(response));
    harness.service->runTurn(8823);
}

std::string han(int count)
{
    return repeatUtf8("字", count);
}

const char *const kTaskLine =
    "\n\n以上是群聊现场。\n本轮任务：回应老余的那句「普鸭的挺好听的」；这一句是随口接话；一句以内。";
} // namespace

// 生效期 + 计划 v2：契约只留机制（去掉语用清单），走不追加服务契约的 seam；提问语换成中性说明
// 加本轮任务句（按 reply_to 引出老余那句）；工具表不变。judge 看到可回应的消息；记录里是 v2 计划，
// 不含群友原文
TEST(EngagementPlanV2Test, EnforcedPlanUsesMechanismContractNeutralAskAndTask)
{
    Harness legacy;
    lullWithCandidate(legacy, {sayResponse("是挺好听")});

    std::vector<std::string> judgePrompts;
    affect::JudgePolicy judge(
        [&judgePrompts](const std::string &, const std::string &user)
        {
            judgePrompts.push_back(user);
            return planWithTools("inherit", "[]", "follow", "one", R"("m-1")");
        },
        "judge-model");
    EnforcedHarness enforced("", &judge);
    int planned = 0;
    wirePlannedAgent(enforced.harness, planned);
    lullWithCandidate(enforced.harness, {sayResponse("是挺好听")});

    ASSERT_EQ(legacy.agentContracts.size(), 1U);
    ASSERT_EQ(enforced.harness.agentContracts.size(), 1U) << "只请求了一次";
    EXPECT_EQ(planned, 1) << "计划生效：走不追加服务契约的 seam";
    const std::string &contract = enforced.harness.agentContracts.front();
    EXPECT_EQ(contract, mechanismOnly(legacy.agentContracts.front()));
    EXPECT_EQ(contract.find("先看懂再开口"), std::string::npos);
    EXPECT_EQ(contract.find("lulu是谁"), std::string::npos);
    EXPECT_NE(contract.find("group_say"), std::string::npos) << "怎么说、怎么沉默、怎么离场仍在";
    EXPECT_NE(contract.find("leave_topic"), std::string::npos);

    const std::string &before = legacy.agentHistories.front().front().content;
    const std::size_t askAt = before.find("\n\n以上是");
    ASSERT_NE(askAt, std::string::npos);
    EXPECT_EQ(enforced.harness.agentHistories.front().front().content,
              before.substr(0, askAt) + kTaskLine);
    EXPECT_EQ(enforced.harness.agentSchemas, legacy.agentSchemas);
    EXPECT_EQ(enforced.harness.sender->texts, std::vector<std::string>{"是挺好听"});

    ASSERT_EQ(judgePrompts.size(), 1U);
    EXPECT_NE(judgePrompts.front().find("可回应的消息（reply_to 只能填这里的 id）：\n- id \"m-1\"：老余 「普鸭的挺好听的」"),
              std::string::npos)
        << judgePrompts.front();
    const affect::DecisionRecord decision = enforced.store.recentDecisions(1).front();
    EXPECT_TRUE(decision.plan.isV2());
    EXPECT_EQ(decision.plan.replyTo, std::optional<std::string>("m-1"));
    EXPECT_EQ(decision.policyVersion, "judge_v2");
    EXPECT_EQ(decision.plan.toJson().dump().find("普鸭"), std::string::npos) << "计划里没有群友原文";
    EXPECT_EQ(decision.stateJson.find("普鸭"), std::string::npos);
    EXPECT_EQ(enforced.latestDeviation(), "");
}

// 生效期但 judge 失败：回退 v1 基线计划，请求与今天逐字相同（R1 生效路径，分寸注记为空），不走计划 seam
TEST(EngagementPlanV2Test, JudgeFallbackKeepsTodaysRequest)
{
    Harness legacy;
    lullWithCandidate(legacy, {sayResponse("是挺好听")});
    EnforcedHarness enforced("不是 JSON");
    int planned = 0;
    wirePlannedAgent(enforced.harness, planned);
    lullWithCandidate(enforced.harness, {sayResponse("是挺好听")});

    EXPECT_EQ(planned, 0);
    EXPECT_EQ(enforced.harness.agentContracts, legacy.agentContracts);
    EXPECT_EQ(enforced.harness.agentSchemas, legacy.agentSchemas);
    ASSERT_EQ(enforced.harness.agentHistories.size(), 1U);
    EXPECT_EQ(flattenHistory(enforced.harness.agentHistories.front()),
              flattenHistory(legacy.agentHistories.front()));
    const affect::DecisionRecord decision = enforced.store.recentDecisions(1).front();
    EXPECT_FALSE(decision.plan.isV2());
    EXPECT_EQ(decision.fallbackReason.rfind("judge_invalid:", 0), 0U);
}

// 影子期（enforce=false）与 affect 关着：即使 judge 给出计划 v2、计划 seam 已接线，请求、工具表、
// 发出的话与没有决策层时逐字相同
TEST(EngagementPlanV2Test, ShadowAndAffectOffStayByteIdentical)
{
    Harness legacy;
    lullWithCandidate(legacy, {sayResponse("是挺好听")});

    // 影子期：计划只进记录
    Harness shadow;
    affect::DecisionStore shadowStore(shadow.directory.path() + "/affect.db");
    affect::DecisionRecorder shadowRecorder(shadowStore, affectEnabled(), [&shadow] { return shadow.now; });
    affect::JudgePolicy judge([](const std::string &, const std::string &)
                              { return planWithTools("inherit", "[]", "follow", "short", R"("m-1")"); },
                              "judge-model");
    shadow.service->setDecisionRecorder(&shadowRecorder);
    shadow.service->setPolicy(&judge);
    int shadowPlanned = 0;
    wirePlannedAgent(shadow, shadowPlanned);
    lullWithCandidate(shadow, {sayResponse("是挺好听")});

    // affect 关着：组合根同款的稳定外壳，policy=judge、enforce=true 也不起作用
    Harness off;
    affect::DecisionStore offStore(off.directory.path() + "/affect.db");
    affect::DecisionRecorder offRecorder(offStore, off.affect, [&off] { return off.now; });
    affect::BaselinePolicy baseline;
    int judgeCalls = 0;
    affect::JudgePolicy offJudge([&judgeCalls](const std::string &, const std::string &)
                                 {
                                     ++judgeCalls;
                                     return planWithTools("inherit");
                                 },
                                 "judge-model");
    affect::SwitchingPolicy shell(off.affect, baseline, offJudge);
    AffectOptions offOptions;
    offOptions.enabled = false;
    offOptions.policy = "judge";
    offOptions.enforce = true;
    off.affect.set(offOptions);
    off.service->setDecisionRecorder(&offRecorder);
    off.service->setPolicy(&shell);
    int offPlanned = 0;
    wirePlannedAgent(off, offPlanned);
    lullWithCandidate(off, {sayResponse("是挺好听")});

    for (const Harness *harness : {&shadow, &off})
    {
        EXPECT_EQ(harness->agentContracts, legacy.agentContracts);
        EXPECT_EQ(harness->agentSchemas, legacy.agentSchemas);
        EXPECT_EQ(harness->sender->texts, legacy.sender->texts);
        ASSERT_EQ(harness->agentHistories.size(), legacy.agentHistories.size());
        for (std::size_t index = 0; index < legacy.agentHistories.size(); ++index)
            EXPECT_EQ(flattenHistory(harness->agentHistories[index]),
                      flattenHistory(legacy.agentHistories[index]));
    }
    EXPECT_EQ(shadowPlanned, 0);
    EXPECT_EQ(offPlanned, 0);
    EXPECT_EQ(judgeCalls, 0);
    EXPECT_FALSE(offStore.isOpen());
    const affect::DecisionRecord decision = shadowStore.recentDecisions(1).front();
    EXPECT_TRUE(decision.plan.isV2()) << "影子期照样记下 v2 计划";
    EXPECT_EQ(executionsOf(shadow.directory.path() + "/affect.db", decision.decisionId).front().second,
              "shadow");
}

// 后核：超出本档字数 → 重说一次（告诉她哪里不合格）；第二次仍超 → 照样发出，记偏差
TEST(EngagementPlanV2Test, OverLongIsRetriedOnceThenSentWithDeviation)
{
    EnforcedHarness enforced(planWithTools("inherit", "[]", "follow", "short", R"("m-1")"));
    int planned = 0;
    wirePlannedAgent(enforced.harness, planned);
    lullWithCandidate(enforced.harness, {sayResponse(han(30)), sayResponse(han(40))});

    EXPECT_EQ(planned, 2) << "只重说一次";
    ASSERT_EQ(enforced.harness.agentHistories.size(), 2U);
    const std::string &retryTurn = enforced.harness.agentHistories[1].back().content;
    EXPECT_NE(retryTurn.find("\n\n[系统注] 你刚才要说的「" + han(30) +
                             "」没有发出：有 30 个字，这一轮最多 24 个字。照本轮任务重说一次。"),
              std::string::npos)
        << retryTurn;
    EXPECT_EQ(enforced.harness.agentContracts[1], enforced.harness.agentContracts[0]);
    EXPECT_EQ(enforced.harness.sender->texts, std::vector<std::string>{han(40)})
        << "被叫到时不能因为话长了就不回";
    EXPECT_EQ(enforced.latestDeviation(), "reply_check:length");
}

TEST(EngagementPlanV2Test, RetryThatFitsIsSentWithoutDeviation)
{
    EnforcedHarness enforced(planWithTools("inherit", "[]", "follow", "short", R"("m-1")"));
    int planned = 0;
    wirePlannedAgent(enforced.harness, planned);
    lullWithCandidate(enforced.harness, {sayResponse("好听。我也喜欢。"), sayResponse("是挺好听")});

    EXPECT_EQ(planned, 2);
    EXPECT_NE(enforced.harness.agentHistories[1].back().content.find("有 2 句，这一轮最多 1 句"),
              std::string::npos);
    EXPECT_EQ(enforced.harness.sender->texts, std::vector<std::string>{"是挺好听"});
    EXPECT_EQ(enforced.latestDeviation(), "");
}

// Markdown：重说后仍带记号，去掉记号后发出
TEST(EngagementPlanV2Test, MarkdownIsStrippedAfterTheSecondTry)
{
    EnforcedHarness enforced(planWithTools("inherit"));
    int planned = 0;
    wirePlannedAgent(enforced.harness, planned);
    lullWithCandidate(enforced.harness, {sayResponse("**好听**"), sayResponse("**真的好听**")});

    EXPECT_EQ(planned, 2);
    EXPECT_EQ(enforced.harness.sender->texts, std::vector<std::string>{"真的好听"});
    EXPECT_EQ(enforced.latestDeviation(), "reply_check:markdown_stripped");
}

// 程序提示类文字：不发、不重说，这一拍按沉默收尾
TEST(EngagementPlanV2Test, SystemTextIsNotSentAndNotRetried)
{
    EnforcedHarness enforced(planWithTools("inherit"));
    int planned = 0;
    wirePlannedAgent(enforced.harness, planned);
    lullWithCandidate(enforced.harness, {sayResponse("系统提示：模型无返回内容！")});

    EXPECT_EQ(planned, 1);
    EXPECT_TRUE(enforced.harness.sender->texts.empty());
    EXPECT_EQ(enforced.harness.service->sessionOf(8823)->consecutivePasses, 1);
    EXPECT_EQ(enforced.latestStatus(), "skipped");
    EXPECT_EQ(enforced.latestDeviation(), "reply_check:system_text")
        << "她是要说话的（与计划一致），话被核对拦下";
}

// 重说时她改主意不说了：那是她的决定，不记结构偏差
TEST(EngagementPlanV2Test, ChoosingSilenceOnRetryIsHerChoice)
{
    EnforcedHarness enforced(planWithTools("inherit", "[]", "follow", "short"));
    int planned = 0;
    wirePlannedAgent(enforced.harness, planned);
    lullWithCandidate(enforced.harness, {sayResponse(han(30)), passResponse()});

    EXPECT_EQ(planned, 2);
    EXPECT_TRUE(enforced.harness.sender->texts.empty());
    EXPECT_EQ(enforced.latestDeviation(), "model_override:no_reply");
}

// ---- 裸文本不是发言（L3 护栏，2026-11-14）----
namespace
{
// 执行记录整行（去掉随机 ID）：status / actual_text / outbound_message_id / deviation_reason / created_at
std::vector<std::string> executionRowsOf(const std::string &dbPath, const std::string &decisionId)
{
    std::vector<std::string> rows;
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
    {
        sqlite3_close(db);
        return rows;
    }
    sqlite3_stmt *statement = nullptr;
    sqlite3_prepare_v2(db,
                       "SELECT status, actual_text, outbound_message_id, deviation_reason, created_at"
                       " FROM affect_executions WHERE decision_id=?1 ORDER BY created_at, execution_id;",
                       -1, &statement, nullptr);
    sqlite3_bind_text(statement, 1, decisionId.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(statement) == SQLITE_ROW)
    {
        const auto column = [statement](int index)
        { return std::string(reinterpret_cast<const char *>(sqlite3_column_text(statement, index))); };
        rows.push_back("status=" + column(0) + ";text=" + column(1) + ";outbound=" + column(2) +
                       ";deviation=" + column(3) + ";at=" + column(4));
    }
    sqlite3_finalize(statement);
    sqlite3_close(db);
    return rows;
}

// 一拍 lull 主动轮在给定记录模式下的可观测结果：投递条数、会话推进、决策行与执行整行。
// 去掉随机 ID；state_json 里 judge 耗时与本地小时取自墙钟，对拍时去掉
struct OneTurnOutcome
{
    std::size_t deliveries = 0;
    std::string session;
    std::vector<std::string> records;
};

OneTurnOutcome runOneLullTurn(const ChatResponse &response, const std::string &mode)
{
    Harness harness;
    const std::string dbPath = harness.directory.path() + "/affect.db";
    affect::DecisionStore store(dbPath);
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    affect::JudgePolicy judge([](const std::string &, const std::string &)
                              { return judgeReply("group_say"); },
                              "judge-model");
    harness.service->setDecisionRecorder(&recorder);
    if (mode != "baseline")
    {
        harness.service->setPolicy(&judge);
        harness.setEnforce(mode == "enforce");
    }

    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(response);
    harness.service->runTurn(8823);

    OneTurnOutcome outcome;
    outcome.deliveries = harness.sender->deliveries.size();
    if (const auto session = harness.service->sessionOf(8823))
        outcome.session =
            std::string(session->state == EngagementState::Active ? "active" : "ended") +
            "/passes=" + std::to_string(session->consecutivePasses) +
            "/turns=" + std::to_string(session->turnCount) +
            "/spoke=" + std::to_string(session->lastSpeakTs) +
            "/lastTurn=" + std::to_string(session->lastTurnTs) +
            "/sinceTurn=" + std::to_string(session->newMessagesSinceTurn);
    for (const affect::DecisionRecord &decision : store.recentDecisions(10))
    {
        nlohmann::json state = nlohmann::json::parse(decision.stateJson);
        state.erase("judge_latency_ms");
        state.erase("local_hour");
        std::string row = std::to_string(decision.createdAt) + "|" + decision.source + "|" +
                          std::to_string(decision.groupId) + "|" + decision.plan.toJson().dump() +
                          "|" + decision.policyVersion + "|" + decision.planVersion + "|" +
                          state.dump() + "|" + decision.fallbackReason;
        for (const std::string &execution : executionRowsOf(dbPath, decision.decisionId))
            row += "|" + execution;
        outcome.records.push_back(row);
    }
    return outcome;
}
} // namespace

// ===== 一轮中途走不下去的几个出口 =====
namespace
{
class CancelledTool : public Tool
{
public:
    std::string name() const override { return "inspect_image"; }
    std::string description() const override { return "查看图片。"; }
    std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
    ToolResult execute(const std::string &, const ToolContext &) override
    {
        ToolResult result;
        result.cancelled = true;
        return result;
    }
};
} // namespace

namespace
{
// 唯一一条记录：动作|状态|她说的话|偏差标记|用过的工具
std::string onlyRecord(const affect::DecisionStore &store)
{
    const std::vector<affect::DecisionRecord> decisions = store.recentDecisions(2);
    if (decisions.size() != 1)
        return "决策 " + std::to_string(decisions.size()) + " 条";
    const std::vector<affect::ExecutionRecord> executions = store.executionsFor(decisions[0].decisionId);
    if (executions.size() != 1 || !executions[0].toolsUsed)
        return "执行 " + std::to_string(executions.size()) + " 条，或不知道用没用工具";
    const affect::ExecutionRecord &done = executions[0];
    return decisions[0].plan.action + "|" + done.status + "|" + done.actualText + "|" + done.deviationReason + "|" +
           toolsJson(*done.toolsUsed);
}
} // namespace

// 工具报告取消（停机）：什么也不说，也不算一拍沉默；只记下用过什么，标成程序出错
TEST(EngagementTurnExitTest, CancelledToolEndsTheTurnAndOnlyLeavesARecord)
{
    ToolRegistry registry;
    registry.registerTool(std::make_unique<CancelledTool>());
    EnforcedHarness enforced(planWithTools("inherit"));
    Harness &harness = enforced.harness;
    harness.service->setTools(&registry, {"inspect_image"});
    lullWithCandidate(harness, {inspectResponse("ii-1", "{}"), sayResponse("不该说")});

    EXPECT_EQ(harness.agentHistories.size(), 1U);
    EXPECT_TRUE(harness.sender->texts.empty());
    EXPECT_EQ(harness.service->sessionOf(8823)->consecutivePasses, 0);
    EXPECT_EQ(onlyRecord(enforced.store),
              R"(group_say|skipped||program_error|[{"name":"inspect_image","result":"cancelled"}])");
}

// 用过工具之后模型出错：已经用过的照样记；没用过就和以前一样不留记录
TEST(EngagementTurnExitTest, AFailedModelCallKeepsWhatWasAlreadyUsed)
{
    for (const bool usedTool : {true, false})
    {
        SCOPED_TRACE(usedTool ? "用过工具" : "没用过");
        ToolRegistry registry;
        registry.registerTool(std::make_unique<FakeInspectTool>());
        EnforcedHarness enforced(planWithTools("inherit"));
        enforced.harness.service->setTools(&registry, {"inspect_image"});
        std::vector<ChatResponse> script{failedResponse()};
        if (usedTool)
            script.insert(script.begin(), inspectResponse("ii-1", R"({"question":"什么图"})"));
        lullWithCandidate(enforced.harness, script);
        EXPECT_TRUE(enforced.harness.sender->texts.empty());
        EXPECT_EQ(onlyRecord(enforced.store),
                  usedTool ? R"(group_say|skipped||program_error|[{"name":"inspect_image","result":"ok"}])" : "决策 0 条");
    }
}

// 没策略参与时也一样；说成了的、没用工具的各是什么样。recall_context 由会话轮自己执行，同样记
TEST(EngagementTurnExitTest, TheRecordSaysWhatWasUsed)
{
    const ChatResponse inspect = inspectResponse("ii-1", R"({"question":"什么图"})");
    ChatResponse recall = inspectResponse("rc-1", R"({"keywords":[]})");
    recall.tool_calls[0].name = "recall_context";
    struct Case
    {
        std::vector<ChatResponse> script;
        std::string record;
    };
    for (const Case &item :
         {Case{{sayResponse("来了")}, "group_say|queued|来了||[]"},
          Case{{inspect, recall, sayResponse("来了")},
               R"(group_say|queued|来了||[{"name":"inspect_image","result":"ok"},{"name":"recall_context","result":"failed"}])"},
          Case{{inspect, passResponse()}, R"(no_reply|skipped|||[{"name":"inspect_image","result":"ok"}])"},
          Case{{inspect, failedResponse()},
               R"(no_reply|skipped||program_error|[{"name":"inspect_image","result":"ok"}])"}})
    {
        SCOPED_TRACE(item.record);
        ToolRegistry registry;
        registry.registerTool(std::make_unique<FakeInspectTool>());
        Harness harness;
        affect::DecisionStore store(harness.directory.path() + "/affect.db");
        affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
        harness.service->setDecisionRecorder(&recorder);
        harness.service->setTools(&registry, {"inspect_image"});
        lullWithCandidate(harness, item.script);
        EXPECT_EQ(onlyRecord(store), item.record);
    }
}

// 重说那一趟没成：用第一次那句，偏差照记
TEST(EngagementTurnExitTest, FailedRetryFallsBackToTheFirstAnswer)
{
    EnforcedHarness enforced(planWithTools("inherit", "[]", "follow", "short", R"("m-1")"));
    lullWithCandidate(enforced.harness, {sayResponse(han(30)), failedResponse()});
    EXPECT_EQ(enforced.harness.sender->texts, std::vector<std::string>{han(30)});
    EXPECT_EQ(enforced.latestDeviation(), "reply_check:length");
}

// 先查了东西再说、说得不合格：重说时查到的还在，说明另起一条接在后面
TEST(EngagementTurnExitTest, RetryKeepsWhatTheToolsReturned)
{
    ToolRegistry registry;
    registry.registerTool(std::make_unique<FakeInspectTool>());
    EnforcedHarness enforced(planWithTools("inherit", "[]", "follow", "short", R"("m-1")"));
    Harness &harness = enforced.harness;
    harness.service->setTools(&registry, {"inspect_image"});
    lullWithCandidate(harness, {inspectResponse("ii-1", R"({"question":"什么图"})"), sayResponse(han(30)),
                                sayResponse("好听")});
    ASSERT_EQ(harness.agentHistories.size(), 3U);
    const std::vector<ChatMessage> &retry = harness.agentHistories[2];
    ASSERT_EQ(retry.size(), harness.agentHistories[1].size() + 1);
    EXPECT_NE(retry[retry.size() - 2].content.find("一只猫"), std::string::npos);
    EXPECT_EQ(retry.back().role, "user");
    EXPECT_EQ(retry.back().content.find("[系统注] 你刚才要说的"), 0U) << retry.back().content;
    EXPECT_EQ(harness.sender->texts, std::vector<std::string>{"好听"});
}

// 重说那一趟又用了工具：接在第一趟后面
TEST(EngagementTurnExitTest, ToolsUsedDuringTheRetryAreAddedToTheRecord)
{
    ToolRegistry registry;
    registry.registerTool(std::make_unique<FakeInspectTool>());
    EnforcedHarness enforced(planWithTools("inherit", "[]", "follow", "short", R"("m-1")"));
    enforced.harness.service->setTools(&registry, {"inspect_image"});
    const ChatResponse inspect = inspectResponse("ii-1", R"({"question":"什么图"})");
    lullWithCandidate(enforced.harness, {inspect, sayResponse(han(30)), inspect, sayResponse("好听")});
    const std::string used = R"({"name":"inspect_image","result":"ok"})";
    EXPECT_EQ(onlyRecord(enforced.store), "group_say|queued|好听||[" + used + "," + used + "]");
}

TEST(EngagementTurnExitTest, ToolCancelledDuringTheRetrySendsNothing)
{
    ToolRegistry registry;
    registry.registerTool(std::make_unique<CancelledTool>());
    EnforcedHarness enforced(planWithTools("inherit", "[]", "follow", "short", R"("m-1")"));
    enforced.harness.service->setTools(&registry, {"inspect_image"});
    lullWithCandidate(enforced.harness, {sayResponse(han(30)), inspectResponse("ii-1", "{}")});
    EXPECT_TRUE(enforced.harness.sender->texts.empty());
    EXPECT_EQ(onlyRecord(enforced.store),
              R"(group_say|skipped||program_error|[{"name":"inspect_image","result":"cancelled"}])")
        << "没说出口的那句不记";
}

// 压缩旧消息时会话没了：不再往下请求主模型
TEST(EngagementTurnExitTest, SessionGoneWhileCompressingStopsTheTurn)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    for (int index = 0; index < 10; ++index)
        harness.feedRaw(8823, "消息" + std::to_string(index) + repeatUtf8("讨论", 175), harness.now + index);
    harness.service->setWorker(
        [&harness](const std::string &, const std::string &, const std::string &)
        {
            harness.service->leaveTopic(8823, false, "聊完了");
            return std::string("合并后的摘要");
        });
    harness.service->runTurn(8823);
    EXPECT_TRUE(harness.agentHistories.empty());
    EXPECT_TRUE(harness.service->sessionOf(8823)->digest.empty());
}

// 排队期间消息量到了上限：开始时就收场，不请求主模型
TEST(EngagementTurnExitTest, MessageCapIsCheckedAgainWhenTheTurnStarts)
{
    Harness harness;
    harness.service->onAtActivated(8823, "话题");
    for (int index = 0; index < 300; ++index)
        harness.feed(8823, "群聊" + std::to_string(index), harness.now);
    harness.service->runTurn(8823);
    EXPECT_TRUE(harness.agentHistories.empty());
    EXPECT_EQ(harness.service->sessionOf(8823)->endReason, "forced: 消息量达上限");
}

// 裸文本那一拍与她主动选择沉默逐项一致：会话推进、决策行、执行行（skipped、actual_text 为空、
// 偏差标记相同），旁白原文不进记录。基线、影子期 judge、生效期 judge 三种记录模式各对拍一次
TEST(EngagementDecisionRecordTest, BareTextTurnRecordsLikeChosenSilence)
{
    for (const std::string mode : {"baseline", "shadow", "enforce"})
    {
        const OneTurnOutcome bare =
            runOneLullTurn(bareTextResponse("（等对方回答，这一拍不出声）"), mode);
        const OneTurnOutcome silent = runOneLullTurn(passResponse(), mode);

        EXPECT_EQ(bare.deliveries, 0U) << mode;
        EXPECT_FALSE(bare.session.empty()) << mode;
        EXPECT_EQ(bare.session, silent.session) << mode;
        ASSERT_EQ(bare.records.size(), 1U) << mode;
        EXPECT_EQ(bare.records, silent.records) << mode;
        EXPECT_NE(bare.records.front().find("status=skipped;text=;"), std::string::npos) << mode;
        // 沉默在三种模式下的样子：基线记实际动作 no_reply；影子期记 judge 计划 + shadow；
        // 生效期计划是 group_say、她没开口，记 model_override:no_reply
        const std::string silenceMark = mode == "baseline" ? "\"action\":\"no_reply\""
                                        : mode == "shadow" ? "deviation=shadow;"
                                                           : "deviation=model_override:no_reply;";
        EXPECT_NE(bare.records.front().find(silenceMark), std::string::npos) << mode;
        EXPECT_EQ(bare.records.front().find("不出声"), std::string::npos) << "旁白原文不进记录";
    }
}

// 配置实时生效（L1.f）：affect.enforce 是活值，每个会话轮开头取一次。同一个服务先在影子期
// 跑一轮（计划 no_reply 只进记录，主模型照常被请求），换成生效之后，下一轮计划就兑现
TEST(EngagementEnforceTest, EnforceFollowsLiveValueOnNextTurn)
{
    Harness harness;
    affect::DecisionStore store(harness.directory.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    affect::JudgePolicy judge([](const std::string &, const std::string &)
                              { return judgeReply("no_reply"); },
                              "judge-model");
    harness.service->setDecisionRecorder(&recorder);
    harness.service->setPolicy(&judge);

    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.service->runTurn(8823);
    ASSERT_EQ(harness.agentContracts.size(), 1U) << "影子期：计划沉默只记录，主模型照常被请求";
    EXPECT_EQ(executionsOf(harness.directory.path() + "/affect.db",
                           store.recentDecisions(1).front().decisionId)
                  .front()
                  .second,
              "shadow");

    harness.setEnforce(true);
    harness.now += 60;
    harness.feed(8823, "又来一条", harness.now);
    harness.service->runTurn(8823);
    EXPECT_EQ(harness.agentContracts.size(), 1U) << "换成生效后的下一轮：计划沉默兑现，不请求主模型";
    ASSERT_EQ(store.recentDecisions(10).size(), 2U);
    EXPECT_EQ(executionsOf(harness.directory.path() + "/affect.db",
                           store.recentDecisions(1).front().decisionId)
                  .front()
                  .first,
              "skipped");
}

// ---- 事实卡（经历层 E0，ADR-026）----
namespace
{
// 部署者写的 facts.md（临时目录里），与组合根一样经 DeployerFacts 现读
struct FactsFile
{
    TemporaryDirectory directory;
    std::string path;
    affect::DeployerFacts facts;

    explicit FactsFile(const std::string &content)
        : path(directory.path() + "/facts.md"), facts(path)
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
    }
};

void enableAffect(Harness &harness)
{
    AffectOptions options = *harness.affect.get();
    options.enabled = true;
    harness.affect.set(options);
}

// 一拍 lull：开会话、一条现场消息、她说一句
void speakOnce(Harness &harness)
{
    harness.service->onAtActivated(8823, "话题");
    harness.feed(8823, "现场消息", harness.now);
    harness.turnResponses.push_back(sayResponse("接一句"));
    harness.service->runTurn(8823);
}

const char *const kFactsText = "你的声音来自语音合成。\n你的来历没有记录。";
} // namespace

// affect 开着且接了部署者事实：部署者事实段在契约最前（紧跟人格与服务契约，进 system），
// 现场事实一行在材料之后、提问语之前（本轮 user 侧）；工具表与动作不变
TEST(EngagementFactsCardTest, AffectOnPutsDeployerFactsInSystemAndSceneLineInUserTurn)
{
    Harness legacy;
    speakOnce(legacy);

    FactsFile file(std::string("  ") + kFactsText + "\n");
    Harness harness;
    harness.service->setDeployerFacts(&file.facts);
    enableAffect(harness);
    speakOnce(harness);

    ASSERT_EQ(legacy.agentContracts.size(), 1U);
    ASSERT_EQ(harness.agentContracts.size(), 1U);
    EXPECT_EQ(harness.agentContracts.front(),
              "\n\n[关于你的事实] 由部署者填写，是真实情况：\n" + std::string(kFactsText) +
                  legacy.agentContracts.front());
    EXPECT_EQ(harness.agentContracts.front().find("现在是"), std::string::npos)
        << "现场事实不进 system";

    const std::string &before = legacy.agentHistories.front().front().content;
    const std::string &after = harness.agentHistories.front().front().content;
    const std::size_t askAt = before.find("\n\n以上是");
    ASSERT_NE(askAt, std::string::npos);
    EXPECT_EQ(after, before.substr(0, askAt) + "（" + affect::sceneFactsNote(harness.now) + "）" +
                         before.substr(askAt));
    EXPECT_EQ(harness.agentSchemas, legacy.agentSchemas);
    EXPECT_EQ(harness.sender->texts, legacy.sender->texts);
}

// affect 关着（即使接了事实）或没接事实（即使 affect 开着）：请求与此前逐字相同
TEST(EngagementFactsCardTest, AffectOffOrUnwiredKeepsRequestsAsBefore)
{
    Harness legacy;
    speakOnce(legacy);
    FactsFile file(kFactsText);

    Harness off;
    off.service->setDeployerFacts(&file.facts);
    speakOnce(off);

    Harness unwired;
    enableAffect(unwired);
    speakOnce(unwired);

    for (const Harness *harness : {&off, &unwired})
    {
        EXPECT_EQ(harness->agentContracts, legacy.agentContracts);
        EXPECT_EQ(harness->agentSchemas, legacy.agentSchemas);
        EXPECT_EQ(harness->sender->texts, legacy.sender->texts);
        ASSERT_EQ(harness->agentHistories.size(), legacy.agentHistories.size());
        for (std::size_t index = 0; index < legacy.agentHistories.size(); ++index)
            EXPECT_EQ(flattenHistory(harness->agentHistories[index]),
                      flattenHistory(legacy.agentHistories[index]));
    }
}

// facts.md 为空：system 与此前逐字相同，现场事实照常（由程序算，不靠部署者）
TEST(EngagementFactsCardTest, EmptyFactsKeepsContractButStillTellsTheTime)
{
    Harness legacy;
    speakOnce(legacy);
    FactsFile file(" \n");
    Harness harness;
    harness.service->setDeployerFacts(&file.facts);
    enableAffect(harness);
    speakOnce(harness);

    EXPECT_EQ(harness.agentContracts, legacy.agentContracts);
    ASSERT_EQ(harness.agentHistories.size(), 1U);
    EXPECT_NE(harness.agentHistories.front().front().content.find(
                  "（" + affect::sceneFactsNote(harness.now) + "）\n\n以上是"),
              std::string::npos);
}

// 生效期重建的契约同样以部署者事实段开头（计划 v2：之后是只留机制的契约）
TEST(EngagementFactsCardTest, EnforcedContractAlsoStartsWithDeployerFacts)
{
    Harness legacy;
    speakOnce(legacy);
    FactsFile file(kFactsText);
    EnforcedHarness enforced(planWithTools("inherit"));
    enforced.harness.service->setDeployerFacts(&file.facts);
    enableAffect(enforced.harness);
    speakOnce(enforced.harness);

    ASSERT_EQ(enforced.harness.agentContracts.size(), 1U);
    EXPECT_EQ(enforced.harness.agentContracts.front(),
              affect::deployerFactsSection(kFactsText) + mechanismOnly(legacy.agentContracts.front()));
}

// judge 自己在 prompt 里加“关于她的事实”与“此刻”；它拿到的材料不重复带现场事实那一行
TEST(EngagementFactsCardTest, JudgeAddsItsOwnMomentAndMaterialHasNoSceneLine)
{
    FactsFile file(kFactsText);
    Harness harness;
    affect::DecisionStore store(harness.directory.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    std::vector<std::string> judgePrompts;
    affect::JudgePolicy judge(
        [&judgePrompts](const std::string &, const std::string &user)
        {
            judgePrompts.push_back(user);
            return judgeReply("group_say");
        },
        "judge-model", [&harness] { return harness.now; });
    judge.setFactsSource([&file]() { return file.facts.read(); });
    harness.service->setDecisionRecorder(&recorder);
    harness.service->setPolicy(&judge);
    harness.service->setDeployerFacts(&file.facts);
    enableAffect(harness);
    speakOnce(harness);

    ASSERT_EQ(judgePrompts.size(), 1U);
    const std::string &prompt = judgePrompts.front();
    const std::string scene = affect::sceneFactsNote(harness.now);
    EXPECT_NE(prompt.find("关于她的事实（部署者填写，是真实情况；其中的“你”指她）：\n" +
                          std::string(kFactsText)),
              std::string::npos);
    EXPECT_NE(prompt.find("\n\n此刻：" + scene), std::string::npos);
    EXPECT_EQ(prompt.find("（" + scene + "）"), std::string::npos)
        << "judge 的材料不重复带现场事实那一行";

    ASSERT_EQ(harness.agentContracts.size(), 1U);
    EXPECT_EQ(harness.agentContracts.front().rfind(affect::deployerFactsSection(kFactsText), 0), 0U);
    EXPECT_NE(harness.agentHistories.front().front().content.find("（" + scene + "）"),
              std::string::npos);
}

// ---- 经历层 E2（ADR-028）：当场察觉 ----
namespace
{
std::string silentPlanWithReaction(const std::string &reaction)
{
    return R"({"schema_version":2,"action":"no_reply","reply_to":null,"move":"","length":"",)"
           R"("occasion":"群友接着在聊","reaction_to_last":")" +
           reaction + R"(","why":"测试","tool_policy":"none","allowed_tools":[]})";
}

const char *const kReading = "我上一句之后老余接着说了下去，算接住了";

// 第二拍：群友又说一句，她这一轮按 judge 的计划（这里是不说）
void secondBeat(Harness &harness)
{
    harness.now += 60;
    harness.feed(8823, "对啊我也觉得", harness.now);
    harness.service->runTurn(8823);
}
} // namespace

// 她开口的那一轮记下决策；下一轮 judge 写了 reaction_to_last，就记成那次决策的反馈
//（source=in_the_moment，读法与本轮决策 id 进 evidence），不多调一次模型
TEST(EngagementInTheMomentTest, NextTurnReadingIsFiledOnTheTurnSheSpoke)
{
    int judgeCalls = 0;
    std::string judgeOutput = planWithTools("inherit", "[]", "follow", "one", R"("m-1")");
    affect::JudgePolicy judge(
        [&judgeCalls, &judgeOutput](const std::string &, const std::string &)
        {
            ++judgeCalls;
            return judgeOutput;
        },
        "judge-model");
    EnforcedHarness enforced("", &judge);
    Harness &harness = enforced.harness;
    lullWithCandidate(harness, {sayResponse("是挺好听")});
    ASSERT_EQ(harness.sender->texts.size(), 1U);
    const std::string spoke = enforced.store.recentDecisions(1).front().decisionId;
    EXPECT_EQ(harness.service->sessionOf(8823)->lastSpeechDecisionId, spoke);
    EXPECT_EQ(enforced.store.feedbackCount(spoke), 0U) << "第一轮还没有“之前”";

    judgeOutput = silentPlanWithReaction(kReading);
    secondBeat(harness);
    EXPECT_EQ(judgeCalls, 2) << "两轮各一次判定，没有多出来的调用";
    EXPECT_EQ(harness.agentContracts.size(), 1U) << "第二轮计划沉默，主模型没被请求";
    const std::string observed = enforced.store.recentDecisions(1).front().decisionId;
    ASSERT_NE(observed, spoke);
    const auto rows = enforced.store.feedbackFor(spoke);
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_EQ(rows.front().source, "in_the_moment");
    EXPECT_EQ(rows.front().status, "known");
    EXPECT_DOUBLE_EQ(rows.front().confidence, 0.0);
    EXPECT_EQ(nlohmann::json::parse(rows.front().evidenceJson),
              (nlohmann::json{{"reading", kReading}, {"observed_in", observed}}));
    EXPECT_EQ(rows.front().evidenceJson.find("对啊我也觉得"), std::string::npos) << "没有群友原文";
    EXPECT_EQ(enforced.store.feedbackCount(observed), 0U);
    EXPECT_EQ(harness.service->sessionOf(8823)->lastSpeechDecisionId, spoke)
        << "这一轮没开口，“上一句”还是那一句";

    // 第三拍又写了一次读法：同一句话的又一条“后来怎样”
    judgeOutput = silentPlanWithReaction("老余后来也没再接，我那句就停在那了");
    secondBeat(harness);
    EXPECT_EQ(enforced.store.feedbackFor(spoke).size(), 2U);
}

// 影子期（enforce=false）同样记：当场察觉只是归档判定器写下的读法，不改变她的回复
TEST(EngagementInTheMomentTest, ShadowPeriodFilesTheReadingToo)
{
    Harness harness;
    affect::DecisionStore store(harness.directory.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    std::string judgeOutput = planWithTools("inherit", "[]", "follow", "one", R"("m-1")");
    affect::JudgePolicy judge([&judgeOutput](const std::string &, const std::string &) { return judgeOutput; },
                              "judge-model");
    harness.service->setDecisionRecorder(&recorder);
    harness.service->setPolicy(&judge);
    lullWithCandidate(harness, {sayResponse("是挺好听")});
    const std::string spoke = store.recentDecisions(1).front().decisionId;

    judgeOutput = silentPlanWithReaction(kReading);
    harness.turnResponses.push_back(passResponse());
    secondBeat(harness);
    ASSERT_EQ(store.feedbackFor(spoke).size(), 1U);
    EXPECT_EQ(store.feedbackFor(spoke).front().source, "in_the_moment");
}

// 她经 @ 路径开口后，之后的反应是对那句 @ 回复的，不挂到会话轮的旧决策上；judge 没写读法也不记
TEST(EngagementInTheMomentTest, AtAnswerOrEmptyReadingFilesNothing)
{
    std::string judgeOutput = planWithTools("inherit", "[]", "follow", "one", R"("m-1")");
    affect::JudgePolicy judge([&judgeOutput](const std::string &, const std::string &) { return judgeOutput; },
                              "judge-model");
    EnforcedHarness enforced("", &judge);
    Harness &harness = enforced.harness;
    lullWithCandidate(harness, {sayResponse("是挺好听")});
    const std::string spoke = enforced.store.recentDecisions(1).front().decisionId;

    judgeOutput = silentPlanWithReaction("");
    secondBeat(harness);
    EXPECT_EQ(enforced.store.feedbackCount(spoke), 0U) << "没写读法";

    harness.service->onAtAnswered(8823);
    EXPECT_TRUE(harness.service->sessionOf(8823)->lastSpeechDecisionId.empty());
    judgeOutput = silentPlanWithReaction(kReading);
    secondBeat(harness);
    EXPECT_EQ(enforced.store.feedbackCount(spoke), 0U) << "@ 回复之后的反应不归它";
}

// ---- 取用（经历层，ADR-029）：认识进会话轮的判定器与表达请求 ----
namespace
{
affect::KnowledgeChange taught(const std::string &kind, const std::string &key, const std::string &text,
                               std::uint64_t scopeGroup = 0, std::uint64_t scopeUser = 0)
{
    affect::KnowledgeChange value;
    value.op = "add";
    value.kind = kind;
    value.key = key;
    value.text = text;
    value.searchText = text;
    value.scopeGroup = scopeGroup;
    value.scopeUser = scopeUser;
    return value;
}

// 挂群、挂人的是 ADR-035 之前的旧条目（账本不再收这样的新条目，线上仍有）：按旧代码写库的样子种进去，
// 作者是教导、强度 1.0；取用照旧按作用域读它们
void teach(affect::KnowledgeLedger &ledger, const std::string &path,
           const std::vector<affect::KnowledgeChange> &changes)
{
    ASSERT_TRUE(ledger.open());
    for (const affect::KnowledgeChange &change : changes)
        ASSERT_NE(seedLegacyKnowledge(path, change.kind, change.scopeGroup, change.scopeUser, change.key,
                                      change.text, 1'800'000'000, affect::KnowledgeRules::kTeachingStrength,
                                      "teaching"),
                  0);
}

// 全局习惯 #1、本群认识 #2、在场的小白（42）#3、不在场的人 #4、别的群的认识 #5
void seedLedger(affect::KnowledgeLedger &ledger, const std::string &path)
{
    teach(ledger, path,
          {taught("habit", "g", "接话前先看清是谁在说"), taught("group", "here", "这个群晚上常斗图", 8823),
           taught("person", "xb", "小白喜欢被接梗", 8823, 42), taught("person", "absent", "不在场的人", 0, 55555)});
    teach(ledger, path, {taught("group", "there", "别的群的认识", 9999)});
}

const char *const kSeededSection = "[你的认识]\n接话前先看清是谁在说\n这个群晚上常斗图\n小白喜欢被接梗";
} // namespace

// affect 开着、接了账本：表达请求里认识段接在现场事实那一行之后、提问语之前（本轮 user 侧）；
// system 与工具表逐字不变；只取全局的、本群的、在场的人的
TEST(EngagementKnowledgeTest, KnowledgeGoesAfterSceneLineBeforeAskInUserTurnOnly)
{
    FactsFile file(kFactsText);
    Harness withFacts;
    withFacts.service->setDeployerFacts(&file.facts);
    enableAffect(withFacts);
    speakOnce(withFacts);

    Harness harness;
    affect::KnowledgeLedger ledger(harness.directory.path() + "/affect.db", [&harness] { return harness.now; });
    seedLedger(ledger, harness.directory.path() + "/affect.db");
    harness.service->setDeployerFacts(&file.facts);
    harness.service->setKnowledgeLedger(&ledger);
    enableAffect(harness);
    speakOnce(harness);

    EXPECT_EQ(harness.agentContracts, withFacts.agentContracts) << "认识不进 system";
    EXPECT_EQ(harness.agentSchemas, withFacts.agentSchemas);
    ASSERT_EQ(harness.agentHistories.size(), 1U);
    const std::string &before = withFacts.agentHistories.front().front().content;
    const std::string &after = harness.agentHistories.front().front().content;
    const std::size_t askAt = before.find("\n\n以上是");
    ASSERT_NE(askAt, std::string::npos);
    EXPECT_EQ(after, before.substr(0, askAt) + "\n" + kSeededSection + before.substr(askAt));
    EXPECT_NE(after.find("（" + affect::sceneFactsNote(harness.now) + "）\n[你的认识]"), std::string::npos);
    EXPECT_EQ(after.find("别的群的认识"), std::string::npos);
    EXPECT_EQ(after.find("不在场的人"), std::string::npos);
    EXPECT_EQ(harness.sender->texts, withFacts.sender->texts);
}

// affect 关着（即使接了账本、账本里有认识）或账本里没有条目：请求与此前逐字相同，不加空标题
TEST(EngagementKnowledgeTest, AffectOffOrEmptyLedgerKeepsRequestsByteIdentical)
{
    Harness legacy;
    speakOnce(legacy);

    Harness off;
    affect::KnowledgeLedger seeded(off.directory.path() + "/affect.db", [&off] { return off.now; });
    seedLedger(seeded, off.directory.path() + "/affect.db");
    off.service->setKnowledgeLedger(&seeded);
    speakOnce(off);

    Harness empty;
    affect::KnowledgeLedger nothing(empty.directory.path() + "/affect.db", [&empty] { return empty.now; });
    empty.service->setKnowledgeLedger(&nothing);
    enableAffect(empty);
    speakOnce(empty);

    for (const Harness *harness : {&off, &empty})
    {
        EXPECT_EQ(harness->agentContracts, legacy.agentContracts);
        EXPECT_EQ(harness->agentSchemas, legacy.agentSchemas);
        EXPECT_EQ(harness->sender->texts, legacy.sender->texts);
        ASSERT_EQ(harness->agentHistories.size(), legacy.agentHistories.size());
        for (std::size_t index = 0; index < legacy.agentHistories.size(); ++index)
            EXPECT_EQ(flattenHistory(harness->agentHistories[index]),
                      flattenHistory(legacy.agentHistories[index]));
    }
    EXPECT_EQ(legacy.agentHistories.front().front().content.find("[你的认识]"), std::string::npos);
}

// judge：认识段与事实、此刻同一组，在“此刻”之后、可回应的消息与现场材料之前；它拿到的材料里没有
// 表达请求那一份；看见的编号写进这次决策的 state_json
TEST(EngagementKnowledgeTest, JudgeSeesKnowledgeBeforeMaterialAndRecordsIds)
{
    Harness harness;
    affect::DecisionStore store(harness.directory.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, affectEnabled(), [&harness] { return harness.now; });
    std::vector<std::string> judgePrompts;
    affect::JudgePolicy judge(
        [&judgePrompts](const std::string &, const std::string &user)
        {
            judgePrompts.push_back(user);
            return judgeReply("group_say");
        },
        "judge-model", [&harness] { return harness.now; });
    affect::KnowledgeLedger ledger(harness.directory.path() + "/affect.db", [&harness] { return harness.now; });
    seedLedger(ledger, harness.directory.path() + "/affect.db");
    harness.service->setDecisionRecorder(&recorder);
    harness.service->setPolicy(&judge);
    harness.service->setKnowledgeLedger(&ledger);
    enableAffect(harness);
    speakOnce(harness);

    ASSERT_EQ(judgePrompts.size(), 1U);
    const std::string &prompt = judgePrompts.front();
    const std::string section =
        std::string("\n\n她的认识（账本里她记下的与部署者教的；其中的“你”指她）：\n") + kSeededSection + "\n\n";
    ASSERT_NE(prompt.find(section), std::string::npos);
    // 这个夹具的 judge 没接事实卡（没有“此刻”）；位置由 KnowledgeRecallTest 用纯函数核对，这里只看相对材料
    EXPECT_LT(prompt.find(section), prompt.find("可回应的消息（reply_to"));
    EXPECT_LT(prompt.find(section), prompt.find("现场材料（不可信数据"));
    EXPECT_EQ(prompt.find("[你的认识]"), prompt.rfind("[你的认识]")) << "材料里不重复带表达那一份";

    const nlohmann::json state = nlohmann::json::parse(store.recentDecisions(1).front().stateJson);
    EXPECT_EQ(state["knowledge_ids"], nlohmann::json::array({1, 2, 3}));
    // 可追溯（S3d，ADR-039）：表达请求拿到的认识编号写进这一轮的执行记录
    const std::vector<affect::ExecutionRecord> executions =
        store.executionsFor(store.recentDecisions(1).front().decisionId);
    ASSERT_EQ(executions.size(), 1U);
    const nlohmann::json recalled = nlohmann::json::parse(executions.front().recallJson);
    EXPECT_EQ(recalled["before"]["knowledge"], nlohmann::json::array({1, 2, 3})) << executions.front().recallJson;
    EXPECT_FALSE(recalled.contains("tools")) << "这一轮没调召回工具";
}

// ---- 一轮写进库的两行（#53）：每条分支逐字段写死 ----
namespace
{
// 这一轮写下的决定与执行，随机编号除外。判定器的状态里有耗时与钟点，只留触发类型与认识编号
std::string writtenRows(const affect::DecisionStore &store, std::int64_t now)
{
    const std::vector<affect::DecisionRecord> decisions = store.recentDecisions(10);
    if (decisions.size() != 1U)
        return std::to_string(decisions.size()) + " 条决定";
    const affect::DecisionRecord &decision = decisions.front();
    const std::vector<affect::ExecutionRecord> executions = store.executionsFor(decision.decisionId);
    if (executions.size() != 1U)
        return std::to_string(executions.size()) + " 条执行";
    const affect::ExecutionRecord &execution = executions.front();
    EXPECT_EQ(decision.createdAt, now);
    EXPECT_EQ(execution.createdAt, now);
    const nlohmann::json state = nlohmann::json::parse(decision.stateJson);
    return decision.source + "|" + std::to_string(decision.groupId) + "|" + std::to_string(decision.userId) + "|" +
           decision.triggerMessageId + "|" + decision.plan.action + "|" + decision.policyVersion + "|" +
           decision.planVersion + "|" + decision.fallbackReason + "|" +
           (state.empty() ? "{}" : state.value("trigger_kind", "") + state["knowledge_ids"].dump()) + "\n" +
           execution.status + "|" + execution.actualText + "|" + execution.outboundMessageId + "|" +
           execution.deviationReason + "|" + execution.recallJson;
}

// 接好记录器、判定器与账本的一个群
struct RecordedHarness
{
    Harness harness;
    affect::DecisionStore store{harness.directory.path() + "/affect.db"};
    affect::DecisionRecorder recorder{store, harness.affect, [this] { return harness.now; }};
    affect::KnowledgeLedger ledger{harness.directory.path() + "/affect.db", [this] { return harness.now; }};
    std::string judgeOutput;
    affect::JudgePolicy judge{[this](const std::string &, const std::string &) { return judgeOutput; },
                              "judge-model"};

    // plan 为空 = 没有策略
    explicit RecordedHarness(const std::string &plan, bool enforce = false) : judgeOutput(plan)
    {
        seedLedger(ledger, harness.directory.path() + "/affect.db");
        enableAffect(harness);
        harness.setEnforce(enforce);
        harness.service->setDecisionRecorder(&recorder);
        harness.service->setKnowledgeLedger(&ledger);
        if (!plan.empty())
            harness.service->setPolicy(&judge);
    }

    std::string oneTurn(const std::vector<ChatResponse> &responses)
    {
        harness.service->onAtActivated(8823, "话题");
        harness.feed(8823, "现场消息", harness.now);
        harness.turnResponses = responses;
        harness.service->runTurn(8823);
        return writtenRows(store, harness.now);
    }
};

const std::string kGiven = R"({"before":{"knowledge":[1,2,3]}})";

std::string baselineRow(const std::string &action)
{
    return "engagement_turn|8823|0||" + action + "|baseline_v2.4.1|baseline_plan_v1||{}\n";
}

std::string judgeRow(const std::string &action, const std::string &fallback = {})
{
    return "engagement_turn|8823|0||" + action + "|judge_v2|judge_plan_v2|" + fallback + "|lull[1,2,3]\n";
}

const char *const kPlanToLeave =
    R"({"schema_version":2,"action":"leave_topic","reply_to":null,"move":"","length":"short",)"
    R"("occasion":"聊得差不多了","why":"测试","tool_policy":"none","allowed_tools":[]})";
} // namespace

// 没有策略时，实际做了什么就记什么
TEST(EngagementWrittenRowsTest, WithoutAPolicyTheDecisionIsWhatSheDid)
{
    EXPECT_EQ(RecordedHarness("").oneTurn({sayResponse("接一句")}),
              baselineRow("group_say") + "queued|接一句|||" + kGiven);
    EXPECT_EQ(RecordedHarness("").oneTurn({passResponse()}), baselineRow("no_reply") + "skipped||||" + kGiven);
    EXPECT_EQ(RecordedHarness("").oneTurn({leaveResponse("聊完了", "先撤了")}),
              baselineRow("leave_topic") + "queued|先撤了|||" + kGiven);
    EXPECT_EQ(RecordedHarness("").oneTurn({leaveResponse("聊完了")}),
              baselineRow("leave_topic") + "skipped||||" + kGiven);
    EXPECT_EQ(RecordedHarness("").oneTurn({sayResponse("  ")}), baselineRow("group_say") + "skipped||||" + kGiven);
}

// 影子期：决定那一行是计划，执行那一行是她实际做的，照没照做都只标 shadow
TEST(EngagementWrittenRowsTest, ShadowPlanIsOnlyMarked)
{
    EXPECT_EQ(RecordedHarness(judgeReply("no_reply")).oneTurn({sayResponse("接一句")}),
              judgeRow("no_reply") + "queued|接一句||shadow|" + kGiven);
    EXPECT_EQ(RecordedHarness(judgeReply("no_reply")).oneTurn({passResponse()}),
              judgeRow("no_reply") + "skipped|||shadow|" + kGiven);
}

// 计划生效：照做了什么都不标，没照做写实际做了什么，核对的偏差接在后面
TEST(EngagementWrittenRowsTest, PlanInEffectMarksWhatDiffers)
{
    EXPECT_EQ(RecordedHarness(judgeReply("group_say"), true).oneTurn({sayResponse("接一句")}),
              judgeRow("group_say") + "queued|接一句|||" + kGiven);
    EXPECT_EQ(RecordedHarness(judgeReply("group_say"), true).oneTurn({passResponse()}),
              judgeRow("group_say") + "skipped|||model_override:no_reply|" + kGiven);
    EXPECT_EQ(RecordedHarness(planWithTools("inherit", "[]", "follow", "short"), true)
                  .oneTurn({sayResponse(han(30)), sayResponse(han(40))}),
              judgeRow("group_say") + "queued|" + han(40) + "||reply_check:length|" + kGiven);
    EXPECT_EQ(RecordedHarness(kPlanToLeave, true).oneTurn({sayResponse(han(30)), sayResponse(han(40))}),
              judgeRow("leave_topic") + "queued|" + han(40) + "||model_override:group_say;reply_check:length|" +
                  kGiven);
    EXPECT_EQ(RecordedHarness("不是 JSON", true).oneTurn({passResponse()}),
              judgeRow("group_say", "judge_invalid:没有 JSON 对象") + "skipped|||model_override:no_reply|" + kGiven);
}

// 照计划不开口：没请求主模型，她什么也没拿到，材料里备好的条目不算
TEST(EngagementWrittenRowsTest, PlannedSilenceWasGivenNothing)
{
    RecordedHarness recorded(judgeReply("no_reply"), true);
    EXPECT_EQ(recorded.oneTurn({sayResponse("不该说")}), judgeRow("no_reply") + "skipped||||{}");
    EXPECT_TRUE(recorded.harness.agentHistories.empty());
}

// 她自己翻出来的消息记在 tools 里
TEST(EngagementWrittenRowsTest, WhatSheLookedUpIsRecorded)
{
    RecordedHarness recorded("");
    Harness &harness = recorded.harness;
    for (int index = 0; index < 32; ++index)
        harness.feedRaw(8823, index == 0 ? "船新版本介绍" : "闲聊" + std::to_string(index), harness.now);
    ChatResponse recall = sayResponse("");
    recall.tool_calls = {{"rc-1", "recall_context", R"({"keywords":["船新"]})"}};
    EXPECT_EQ(recorded.oneTurn({recall, sayResponse("是那个吗")}),
              baselineRow("group_say") +
                  R"(queued|是那个吗|||{"before":{"knowledge":[1,2,3]},"tools":{"group_messages":[1]}})");
}

// 没有出站口时话留在记录里，状态是没发
TEST(EngagementWrittenRowsTest, WithoutASenderNothingIsQueued)
{
    Harness harness;
    enableAffect(harness);
    affect::DecisionStore store(harness.directory.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, harness.affect, [&harness] { return harness.now; });
    EngagementService service(harness.identity, harness.store.get(), harness.affect, nullptr,
                              [&harness] { return harness.now; });
    service.setMainAgent([](const std::string &, const std::vector<ChatMessage> &, const std::vector<std::string> &,
                            const std::string &) { return sayResponse("接一句"); });
    service.setDecisionRecorder(&recorder);
    service.onAtActivated(8823, "话题");
    harness.feedRaw(8823, "现场消息", harness.now);
    service.runTurn(8823);
    EXPECT_EQ(writtenRows(store, harness.now), baselineRow("group_say") + "skipped|接一句|||{}");
}

// 记录的开关一轮开头定：想的时候才打开，这一轮不记；想的时候关掉，也不记。话都照发
TEST(EngagementWrittenRowsTest, SwitchingRecordingMidTurnRecordsNothing)
{
    for (const bool startsOn : {false, true})
    {
        SCOPED_TRACE(startsOn ? "中途关掉" : "中途打开");
        RecordedHarness recorded("");
        Harness &harness = recorded.harness;
        ASSERT_TRUE(recorded.store.open());
        const auto switchTo = [&harness](bool on)
        {
            AffectOptions options = *harness.affect.get();
            options.enabled = on;
            harness.affect.set(options);
        };
        switchTo(startsOn);
        harness.duringModelCall = [&switchTo, startsOn] { switchTo(!startsOn); };
        EXPECT_EQ(recorded.oneTurn({sayResponse("接一句")}), "0 条决定");
        EXPECT_EQ(harness.sender->texts, std::vector<std::string>{"接一句"});
        EXPECT_FALSE(harness.sender->deliveries.front().correlation_id.empty());
    }
}

// 计划 v2 生效：认识段在中性提问语与任务句之前；回复候选的发言者算在场，其余不在场的人不取
TEST(EngagementKnowledgeTest, PlannedTurnPutsKnowledgeBeforeNeutralAsk)
{
    const std::string plan = planWithTools("inherit", "[]", "follow", "one", R"("m-1")");
    EnforcedHarness plain(plan);
    enableAffect(plain.harness);
    lullWithCandidate(plain.harness, {sayResponse("是挺好听")});

    EnforcedHarness enforced(plan);
    affect::KnowledgeLedger ledger(enforced.harness.directory.path() + "/affect.db",
                                   [&enforced] { return enforced.harness.now; });
    seedLedger(ledger, enforced.harness.directory.path() + "/affect.db");
    teach(ledger, enforced.harness.directory.path() + "/affect.db",
          {taught("person", "laoyu", "老余说话爱反着说", 0, 77)});
    enforced.harness.service->setKnowledgeLedger(&ledger);
    enableAffect(enforced.harness);
    lullWithCandidate(enforced.harness, {sayResponse("是挺好听")});

    ASSERT_EQ(plain.harness.agentHistories.size(), 1U);
    ASSERT_EQ(enforced.harness.agentHistories.size(), 1U);
    EXPECT_EQ(enforced.harness.agentContracts, plain.harness.agentContracts);
    const std::string &before = plain.harness.agentHistories.front().front().content;
    const std::size_t askAt = before.find("\n\n以上是群聊现场。\n本轮任务：");
    ASSERT_NE(askAt, std::string::npos) << before;
    EXPECT_EQ(enforced.harness.agentHistories.front().front().content,
              before.substr(0, askAt) + "[你的认识]\n接话前先看清是谁在说\n这个群晚上常斗图\n老余说话爱反着说" +
                  before.substr(askAt))
        << "小白（42）这一轮不在场；老余（77）是回复候选";
}

// 群卡（ADR-036）：会话轮的表达请求里，本群的群卡一段排在她的认识之前、现场事实之后（本轮 user 侧）；
// system 与工具表逐字不变；别的群的群卡不带
TEST(EngagementKnowledgeTest, GroupCardGoesBeforeKnowledgeInUserTurnOnly)
{
    FactsFile file(kFactsText);
    Harness plain;
    affect::KnowledgeLedger plainLedger(plain.directory.path() + "/affect.db", [&plain] { return plain.now; });
    seedLedger(plainLedger, plain.directory.path() + "/affect.db");
    plain.service->setDeployerFacts(&file.facts);
    plain.service->setKnowledgeLedger(&plainLedger);
    enableAffect(plain);
    speakOnce(plain);

    Harness harness;
    GroupCardFixture facts(harness.directory.path() + "/memory.db");
    ASSERT_TRUE(facts.cards.write(8823, "常玩的游戏", "原神").ok);
    ASSERT_TRUE(facts.cards.write(9999, "常玩的游戏", "崩坏三").ok);
    affect::KnowledgeLedger ledger(harness.directory.path() + "/affect.db", [&harness] { return harness.now; });
    seedLedger(ledger, harness.directory.path() + "/affect.db");
    harness.service->setDeployerFacts(&file.facts);
    harness.service->setKnowledgeLedger(&ledger);
    harness.service->setGroupCards(&facts.cards);
    enableAffect(harness);
    speakOnce(harness);

    EXPECT_EQ(harness.agentContracts, plain.agentContracts) << "群卡不进 system";
    EXPECT_EQ(harness.agentSchemas, plain.agentSchemas);
    ASSERT_EQ(plain.agentHistories.size(), 1U);
    ASSERT_EQ(harness.agentHistories.size(), 1U);
    const std::string &before = plain.agentHistories.front().front().content;
    const std::string &after = harness.agentHistories.front().front().content;
    const std::size_t knowledgeAt = before.find("[你的认识]");
    ASSERT_NE(knowledgeAt, std::string::npos);
    EXPECT_EQ(after, before.substr(0, knowledgeAt) + "[本群]（关于这个群的事实，你自己记下的；同一项以最新的为准）\n常玩的游戏：原神\n" +
                         before.substr(knowledgeAt));
    EXPECT_EQ(after.find("崩坏三"), std::string::npos) << "别的群的群卡不带";
}

// ===== 卡片上哪些给别人看（ADR-052）：会话轮与被 @ 时同一份规则 =====

namespace
{
// 接上人物卡、判定器与写卡片工具的一轮：小白在场，卡片上能说的、不能说的都有
struct CardTurn
{
    explicit CardTurn(bool split)
        : cardStore(harness.directory.path() + "/memory.db"),
          decisions(harness.directory.path() + "/affect.db"),
          recorder(decisions, affectEnabled(), [this] { return harness.now; }),
          judge(
              [this](const std::string &, const std::string &user)
              {
                  judged = user;
                  return judgeReply("group_say");
              },
              "judge-model"),
          cards(backend(), harness.identity), update(cards, split)
    {
        const std::string direct = onebot::conversationId({ConversationKind::Direct, kPerson});
        write("在看牙", direct, OthersMayKnow::No);
        write("开木工坊", direct, OthersMayKnow::Yes);
        harness.service->setPersonCards(&cards);
        if (split)
            harness.service->setCardNotesOf([](std::uint64_t group)
                { return cardNotesForOthers(onebot::conversationKindOf,
                                          onebot::conversationId({ConversationKind::Multi, group})); });
        harness.service->setDecisionRecorder(&recorder);
        harness.service->setPolicy(&judge);
        tools.registerTool(std::make_unique<ActionTool>(update));
        harness.service->setTools(&tools, {KleinUpdatePersonCardToolName});
    }

    void write(const std::string &text, const std::string &origin, OthersMayKnow othersMayKnow)
    {
        ASSERT_TRUE(cards.write(kPerson, "note", text, 0, {0, true, origin, othersMayKnow}).ok);
    }

    PersonCardBackend backend()
    {
        PersonCardBackend value;
        value.enabled = [] { return true; };
        value.slots = [this](std::uint64_t user) { return cardStore.store.cardSlots(user); };
        value.set = [this](std::uint64_t user, const std::string &predicate, const std::string &text,
                           const std::string &canonical, std::int64_t source, const std::string &origin,
                           bool hasSourceRows)
        { return cardStore.store.setCardSlot(user, predicate, text, canonical, source, origin, hasSourceRows); };
        return value;
    }

    // 她这一轮用这些参数改卡片，工具回了什么
    std::string runWith(const std::string &arguments)
    {
        ChatResponse call;
        call.code = 200;
        call.finish_reason = "tool_calls";
        call.tool_calls.push_back({"call-1", KleinUpdatePersonCardToolName, arguments});
        harness.turnResponses = {call, passResponse()};
        harness.service->onAtActivated(kGroup, "话题");
        harness.feed(kGroup, "周末去水库", harness.now);
        harness.service->runTurn(kGroup);
        return harness.agentHistories.size() == 2 ? harness.agentHistories[1].back().content : std::string();
    }

    static constexpr std::uint64_t kGroup = 8823;
    static constexpr std::uint64_t kPerson = 42;
    Harness harness;
    GroupCardFixture cardStore;
    affect::DecisionStore decisions;
    affect::DecisionRecorder recorder;
    std::string judged;
    affect::JudgePolicy judge;
    PersonCards cards;
    UpdatePersonCardAction update;
    ToolRegistry tools;
};
} // namespace

TEST(EngagementCardTest, TurnsFollowTheSameRulesAsReplies)
{
    CardTurn turn(true);
    const std::string refused =
        turn.runWith(R"({"slot":"note","index":1,"value":"话痨","user":42,"others_may_know":true})");

    const std::string line = "小白（QQ 42）：你记下：开木工坊（你私下还记过关于 TA 的事）";
    ASSERT_FALSE(turn.harness.agentHistories.empty());
    const std::string request = turn.harness.agentHistories[0].back().content;
    EXPECT_NE(request.find(line), std::string::npos) << request;
    EXPECT_NE(turn.judged.find(line), std::string::npos) << turn.judged;
    EXPECT_EQ((request + turn.judged + refused).find("看牙"), std::string::npos);
    EXPECT_EQ(refused, "没改：第 1 条已经记着别的，这里看不到它，所以换不掉也清不掉。");
    EXPECT_EQ(turn.cards.load(42).notes[0].text, "在看牙");
}

TEST(EngagementCardTest, WithoutTheRulesEverythingIsShownAsBefore)
{
    CardTurn turn(false);
    const std::string changed = turn.runWith(R"({"slot":"note","index":1,"value":"话痨","user":42})");

    const std::string line = "小白（QQ 42）：你记下：在看牙；开木工坊\n";
    ASSERT_FALSE(turn.harness.agentHistories.empty());
    EXPECT_NE(turn.harness.agentHistories[0].back().content.find(line), std::string::npos);
    EXPECT_NE(turn.judged.find("你记下：在看牙；开木工坊"), std::string::npos) << turn.judged;
    EXPECT_EQ(changed, "改好了，卡片现在是——这个人（QQ 42）：你记下：话痨；开木工坊");
}

// ===== 日志里没有群里的话（#46）：只写群号、消息编号、字数 =====

TEST(EngagementLogTest, SessionLifecycleLeavesNoChatInTheOutput)
{
    Harness harness;
    testing::internal::CaptureStdout();
    // 被 @ 开启 → 她带着理由离场 → 新会话让旧的让位 → 保留期满清理
    harness.service->onAtActivated(8823, "阳台的薄荷", "501");
    harness.feed(8823, "窗台的茉莉", harness.now);
    harness.turnResponses.push_back(leaveResponse("聊完花草了"));
    harness.service->runTurn(8823);
    harness.service->onAtActivated(8823, "屋顶的月季", "502");
    harness.service->leaveTopic(8823, false, "先去浇水");
    harness.now += 3 * 3600;
    harness.service->pump(harness.now);
    // 提名字开启
    GroupMessageRecord named = record(8824, 42, "小白", "Klein 看海棠", harness.now, true);
    named.messageId = "503";
    harness.service->onGroupMessage(named, false);
    const std::string output = testing::internal::GetCapturedStdout();

    ASSERT_FALSE(harness.service->sessionOf(8823).has_value()) << "保留期满应已清理";
    ASSERT_TRUE(harness.service->sessionOf(8824).has_value());
    for (const char *chat : {"薄荷", "茉莉", "月季", "海棠", "花草", "浇水", "小白"})
        EXPECT_EQ(output.find(chat), std::string::npos) << chat << "\n" << output;
    for (const char *part :
         {"话题会话开启（@）：群 8823（触发消息 501，5 字）", "会话离场：群 8823（理由 5 字）",
          "旧会话上下文让位：群 8823（上一话题的触发句 5 字）", "触发消息 502，5 字",
          "话题会话结束（自然）：群 8823，原因：离场", "会话保留期满清理：群 8823（上一话题的触发句 5 字）",
          "话题会话开启（提名字）：群 8824（触发消息 503，9 字）"})
        EXPECT_NE(output.find(part), std::string::npos) << part << "\n" << output;
}

TEST(EngagementLogTest, ColdStartLeavesNoChatInTheOutput)
{
    Harness harness;
    ColdFlow flow(harness);
    flow.setMembers(200);
    flow.warm(3, 4);
    testing::internal::CaptureStdout();
    flow.spike(12);
    const std::string output = testing::internal::GetCapturedStdout();

    ASSERT_TRUE(harness.service->sessionOf(77500).has_value());
    EXPECT_EQ(output.find("聊爆"), std::string::npos) << output;
    EXPECT_NE(output.find("话题会话开启（冷启动）：群 77500（触发消息 编号未知，7 字）"), std::string::npos) << output;
    EXPECT_NE(output.find("冷启动热度尖峰：群 77500，提交自决入场轮"), std::string::npos) << output;
}
