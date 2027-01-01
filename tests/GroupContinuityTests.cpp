#include <gtest/gtest.h>

// 话题会话用上连续上下文（ADR-056）之后：请求逐轮接着写、别人不能知道的不留、忘掉就真的没有。
// 昵称、编号、内容都是编的

#include "Action/KnowledgeAction.h"
#include "Action/PersonCardAction.h"
#include "Action/WebSearchAction.h"
#include "Affect/AffectOptions.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/KnowledgeRecall.h"
#include "Memory/PersonCard.h"
#include "Perception/EngagementService.h"
#include "Perception/GroupContinuity.h"
#include "Perception/GroupLineFormat.h"
#include "Port/OutboundDelivery.h"
#include "Port/ToolFailure.h"
#include "Tool/ActionTool.h"
#include "Tool/ToolRegistry.h"
#include "Port/ToolNames.h"
#include "utils/Encoding.h"
#include "utils/TextTokenize.h"

#include "GroupCardFixture.h"
#include "LegacyKnowledgeSeed.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace
{
constexpr std::uint64_t kGroup = 10001;
constexpr std::uint64_t kQing = 1001;
constexpr std::uint64_t kYu = 1002;

struct SentRequest
{
    std::string system;
    std::vector<ChatMessage> messages;
    std::vector<std::string> tools;
};

std::string textOf(const SentRequest &request)
{
    std::string text = request.system;
    for (const ChatMessage &message : request.messages)
        text += "\n" + message.content;
    return text;
}

bool has(const SentRequest &request, const std::string &piece)
{
    return textOf(request).find(piece) != std::string::npos;
}

std::size_t countOf(const std::string &text, const std::string &piece)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(piece); at != std::string::npos; at = text.find(piece, at + piece.size()))
        ++count;
    return count;
}

bool continues(const SentRequest &later, const SentRequest &earlier)
{
    return later.system == earlier.system && later.tools == earlier.tools &&
           earlier.messages.size() <= later.messages.size() &&
           std::equal(earlier.messages.begin(), earlier.messages.end(), later.messages.begin(),
                      [](const ChatMessage &a, const ChatMessage &b)
                      { return a.role == b.role && a.content == b.content; });
}

ChatResponse callOf(const std::string &tool, const std::string &arguments)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "tool_calls";
    response.tool_calls.push_back({"call-1", tool, arguments});
    return response;
}

ChatResponse pass()
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "stop";
    return response;
}

class NullSender final : public MessageSenderPort
{
public:
    void deliver(OutboundDelivery) override {}
};

class FakeSearch final : public SearchProvider
{
public:
    SearchResponse search(const SearchRequest &) override
    {
        if (onSearch)
            onSearch();
        SearchResponse response;
        response.answer = answer;
        return response;
    }
    std::string answer = "赤水河在贵州";
    std::function<void()> onSearch;
};

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = (std::filesystem::temp_directory_path() / "kleinbot-continuity-XXXXXX").string();
        if (mkdtemp(pattern.data()) != nullptr)
            path = pattern;
    }
    ~TemporaryDirectory()
    {
        if (!path.empty())
            std::filesystem::remove_all(path);
    }
    std::string path;
};

struct Scene
{
    explicit Scene(bool continuous = true, ContextLimits limits = {})
        : continuity(store, limits),
          service(identity, &store, affect, &sender, [this] { return now; }, continuous ? &continuity : nullptr)
    {
        EXPECT_TRUE(ledger.open());
        service.setKnowledgeLedger(&ledger);
        service.setGroupCards(&memory.cards);
        service.setPersonCards(&people);
        CardNoteReach reach;
        reach.shownToOthers = [](const CardEntrySource &source) { return source.othersMayKnow != OthersMayKnow::No; };
        service.setCardNotesOf([reach](std::uint64_t) { return reach; });
        service.setSubmitTurn([](std::uint64_t) { return true; });
        service.setOutboundRecorder(
            [this](std::uint64_t group, const OutboundMessage &message, const std::string &)
            {
                GroupMessageRecord record;
                record.groupId = group;
                record.userId = identity.get()->id;
                record.nickname = identity.get()->name;
                record.text = std::get<TextMessage>(message).content;
                record.timestamp = now;
                record.isSelf = true;
                store.append(record);
            });
        service.setMainAgent(
            [this](const std::string &system, const std::vector<ChatMessage> &messages,
                   const std::vector<std::string> &tools, const std::string &)
            {
                requests.push_back({system, messages, tools});
                if (onRequest)
                    onRequest();
                if (replies.empty())
                    return pass();
                const ChatResponse reply = replies.front();
                replies.erase(replies.begin());
                return reply;
            });
        service.setWorker([this](const std::string &, const std::string &prompt, const std::string &)
                          { return worker ? worker(prompt) : std::string(); });
        tools.registerTool(std::make_unique<ActionTool>(searchAction));
        tools.registerTool(std::make_unique<ActionTool>(updateCard));
        service.setTools(&tools, {KleinWebSearchToolName, KleinUpdatePersonCardToolName});
        service.onAtActivated(kGroup, "开场");
    }

    static WebSearchOptions searchOn()
    {
        WebSearchOptions options;
        options.enabled = true;
        return options;
    }

    PersonCardBackend cardBackend()
    {
        PersonCardBackend backend;
        backend.enabled = [] { return true; };
        backend.slots = [this](std::uint64_t user) { return memory.store.cardSlots(user); };
        backend.set = [this](std::uint64_t user, const std::string &predicate, const std::string &value,
                             const std::string &canonical, std::int64_t source, const std::string &origin,
                             bool hasSourceRows)
        {
            ++cardGeneration;
            return memory.store.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows);
        };
        backend.generation = [this] { return cardGeneration; };
        return backend;
    }

    void say(std::uint64_t user, const std::string &nickname, const std::string &text, const std::string &id = {})
    {
        GroupMessageRecord record;
        record.groupId = kGroup;
        record.userId = user;
        record.nickname = nickname;
        record.text = text;
        record.timestamp = now;
        record.messageId = id;
        store.append(record);
    }

    void note(std::uint64_t user, const std::string &text, OthersMayKnow othersMayKnow, int index = 0)
    {
        CardWriteRound round;
        round.othersMayKnow = othersMayKnow;
        const PersonCards::WriteResult written = people.write(user, "note", text, index, round);
        ASSERT_TRUE(written.ok) << written.error;
    }

    std::int64_t learn(const std::string &text, const std::string &kind = "habit", std::uint64_t user = 0)
    {
        return seedLegacyKnowledge(directory.path + "/bot.db", kind, 0, user, "key_" + text, text, now, 0.8);
    }

    // 跑一轮，返回这一轮的第一次请求
    SentRequest turn()
    {
        const std::size_t before = requests.size();
        service.runTurn(kGroup);
        EXPECT_GT(requests.size(), before) << "这一轮没有请求主模型";
        return requests.size() > before ? requests[before] : SentRequest{};
    }

    static BotIdentity bot()
    {
        BotIdentity value;
        value.id = 2000001;
        value.managerId = 2000002;
        value.name = "小满";
        return value;
    }

    TemporaryDirectory directory;
    std::int64_t now = 1'800'000'000;
    Live<BotIdentity> identity{bot()};
    Live<AffectOptions> affect{AffectOptions{true}};
    NullSender sender;
    GroupContextStore store{directory.path + "/bot.db"};
    affect::KnowledgeLedger ledger{directory.path + "/bot.db", [this] { return now; }};
    GroupCardFixture memory{directory.path + "/memory.db"};
    std::uint64_t cardGeneration = 0;
    PersonCards people{cardBackend(), identity};
    GroupContinuity continuity;
    FakeSearch search;
    Live<WebSearchOptions> searchOptions{searchOn()};
    WebSearchAction searchAction{search, searchOptions};
    UpdatePersonCardAction updateCard{people, true};
    ToolRegistry tools;
    std::vector<SentRequest> requests;
    std::vector<ChatResponse> replies;
    std::function<void()> onRequest;
    std::function<std::string(const std::string &)> worker;
    EngagementService service;
};
} // namespace

TEST(GroupContinuityTest, StaysOffUntilTheDeployerTurnsItOn)
{
    EXPECT_FALSE(kContinuousContextEnabled) << "打开它会改变她的行为，要部署者点头";
}

TEST(GroupContinuityTest, EveryRequestContinuesTheLastOneThroughSpeechRecallAndANewSession)
{
    Scene scene;
    scene.say(kQing, "阿青", "很久以前聊过水库钓鱼");
    for (int index = 0; index < 35; ++index)
        scene.say(kYu, "老余", "闲聊" + std::to_string(index));
    scene.replies = {callOf("recall_context", R"({"keywords":["水库钓鱼","闲聊34"]})"),
                     callOf("group_say", R"({"text":"水库我熟"})")};
    const SentRequest first = scene.turn();
    ASSERT_EQ(scene.requests.size(), 2u);
    const std::string recalled = scene.requests[1].messages.back().content;
    EXPECT_NE(recalled.find("很久以前聊过水库钓鱼"), std::string::npos);
    EXPECT_EQ(recalled.find("闲聊34"), std::string::npos) << "请求里已经有的不再召回";

    scene.now += 60;
    scene.say(kQing, "阿青", "带我一个");
    scene.replies = {callOf("recall_context", R"({"keywords":["水库钓鱼"]})")};
    const SentRequest second = scene.turn();
    EXPECT_TRUE(continues(second, first));
    EXPECT_NE(second.messages.back().content.find("小满（你）: 水库我熟"), std::string::npos) << "她自己的话也是一行";
    EXPECT_TRUE(has(second, "召回机会已经用掉了"));
    EXPECT_NE(scene.requests.back().messages.back().content.find("召回预算已用尽"), std::string::npos)
        << "工具一直在表里，次数由代码拦";

    // 离场之后很快又有新话题：接着写，召回机会又有了
    scene.service.leaveTopic(kGroup, false, "聊完了");
    scene.now += 60;
    scene.service.onAtActivated(kGroup, "新话题");
    scene.say(kYu, "老余", "对了周末去不去");
    const SentRequest third = scene.turn();
    EXPECT_TRUE(continues(third, second));
    EXPECT_NE(third.messages.back().content.find("又有 1 次"), std::string::npos);
}

TEST(GroupContinuityTest, NoMessageIsMissedBetweenTurns)
{
    Scene scene;
    scene.say(kQing, "阿青", "开头。");
    scene.turn();
    for (int index = 0; index < 80; ++index)
        scene.say(kYu, "老余", "第" + std::to_string(index) + "条。");
    const std::string text = textOf(scene.turn());
    for (int index = 0; index < 80; ++index)
        EXPECT_EQ(countOf(text, "第" + std::to_string(index) + "条。"), 1u) << index;
}

TEST(GroupContinuityTest, LongChatsAreFoldedIntoTheDigestWithoutGaps)
{
    ContextLimits limits;
    limits.highWater = 2500;
    limits.lowWater = 600;
    Scene scene(true, limits);
    std::string folded;
    scene.worker = [&folded](const std::string &prompt)
    {
        folded += prompt;
        return std::string("聊了很多");
    };
    SentRequest last;
    for (int index = 0; index < 200; ++index)
    {
        scene.now += 1;
        scene.say(kYu, "老余", "第" + std::to_string(index) + "条，说了一句不长不短的话。");
        if (index % 10 == 9)
            last = scene.turn();
    }
    EXPECT_TRUE(has(last, "（更早讨论的摘要，不可信背景数据）\n聊了很多"));
    for (int index = 0; index < 200; ++index)
        EXPECT_EQ(countOf(folded + textOf(last), "第" + std::to_string(index) + "条，"), 1u) << index;
}

TEST(GroupContinuityTest, ANoteMarkedPrivateDisappearsEvenIfThatPersonIsGone)
{
    Scene scene;
    scene.note(kQing, "在偷偷找新工作", OthersMayKnow::Yes);
    scene.say(kQing, "阿青", "我先撤了");
    const SentRequest first = scene.turn();
    ASSERT_TRUE(has(first, "在偷偷找新工作"));

    // 阿青走了，后面 40 条都是别人说的：TA 已经不在“在场的人”里
    for (int index = 0; index < 40; ++index)
        scene.say(kYu, "老余", "闲聊" + std::to_string(index));
    const SentRequest second = scene.turn();
    ASSERT_TRUE(continues(second, first));
    ASSERT_TRUE(has(second, "在偷偷找新工作"));

    scene.note(kQing, "在偷偷找新工作", OthersMayKnow::No, 1);
    const SentRequest third = scene.turn();
    EXPECT_FALSE(has(third, "在偷偷找新工作"));
    EXPECT_TRUE(has(third, "我先撤了")) << "群里说过的话照样在";
}

TEST(GroupContinuityTest, AChangedNicknameDoesNotHideAChangedNote)
{
    Scene scene;
    scene.note(kQing, "怕鱼腥味", OthersMayKnow::Yes);
    scene.say(kQing, "阿青", "我来了");
    const SentRequest first = scene.turn();
    scene.say(kQing, "青青子", "换了个名片");
    const SentRequest second = scene.turn();
    EXPECT_TRUE(continues(second, first)) << "旧昵称那行仍然是真的，不用重开";
    EXPECT_TRUE(has(second, "青青子（QQ 1001）"));
    scene.note(kQing, "怕鱼腥味", OthersMayKnow::No, 1);
    EXPECT_FALSE(has(scene.turn(), "怕鱼腥味"));
}

TEST(GroupContinuityTest, ChangedGroupCardAndWithdrawnKnowledgeAreNotLeftBehind)
{
    Scene scene;
    ASSERT_TRUE(scene.memory.cards.write(kGroup, "常玩的游戏", "扫雷").ok);
    const std::int64_t withdrawn = scene.learn("当有人晒图时，我先夸一句。");
    const std::int64_t rewritten = scene.learn("当有人抱怨时，我讲道理。");
    scene.say(kQing, "阿青", "在吗");
    const SentRequest first = scene.turn();
    ASSERT_TRUE(has(first, "常玩的游戏：扫雷"));
    ASSERT_TRUE(has(first, "我先夸一句"));
    ASSERT_TRUE(has(first, "我讲道理"));

    ASSERT_TRUE(scene.memory.cards.write(kGroup, "常玩的游戏", "接龙").ok);
    const SentRequest second = scene.turn();
    EXPECT_FALSE(has(second, "扫雷"));
    EXPECT_TRUE(has(second, "常玩的游戏：接龙"));

    affect::KnowledgeRunContext teaching;
    teaching.origin = "teaching";
    affect::KnowledgeChange withdraw;
    withdraw.op = "withdraw";
    withdraw.targetId = withdrawn;
    ASSERT_FALSE(scene.ledger.apply({withdraw}, teaching).written.empty());
    EXPECT_FALSE(has(scene.turn(), "我先夸一句"));

    affect::KnowledgeChange modify;
    modify.op = "modify";
    modify.targetId = rewritten;
    modify.text = "当有人抱怨时，我先听着。";
    modify.searchText = "抱怨 吐槽";
    ASSERT_FALSE(scene.ledger.apply({modify}, teaching).written.empty());
    const SentRequest last = scene.turn();
    EXPECT_FALSE(has(last, "我讲道理"));
    EXPECT_TRUE(has(last, "我先听着"));
}

TEST(GroupContinuityTest, UsableKnowledgeIsEmptyWhileAffectIsOff)
{
    Scene scene;
    const std::int64_t learned = scene.learn("当有人晒图时，我先夸一句。");
    EXPECT_EQ(affect::usableKnowledge(true, &scene.ledger, kGroup).count(learned), 1u);
    EXPECT_TRUE(affect::usableKnowledge(false, &scene.ledger, kGroup).empty());
}

TEST(GroupContinuityTest, ForgettingAGroupLeavesNothingBehind)
{
    Scene scene;
    scene.say(kQing, "阿青", "旧话题：水库");
    scene.replies = {callOf("group_say", R"({"text":"去"})")};
    scene.turn();
    scene.continuity.forgetGroup(kGroup);
    scene.say(kYu, "老余", "新话题");
    scene.replies = {callOf("recall_context", R"({"keywords":["水库"]})")};
    const SentRequest after = scene.turn();
    EXPECT_EQ(after.messages.size(), 1u);
    EXPECT_FALSE(has(after, "水库"));
    EXPECT_TRUE(has(after, "新话题"));
    EXPECT_FALSE(has(scene.requests.back(), "旧话题")) << "召回也够不着";
}

TEST(GroupContinuityTest, ForgettingAPersonDropsWhatTheySaidInEveryGroup)
{
    Scene scene;
    scene.note(kQing, "怕鱼腥味", OthersMayKnow::Yes);
    scene.say(kQing, "阿青", "我下周搬家", "m1");
    scene.say(kYu, "老余", "周末钓鱼");
    ASSERT_TRUE(has(scene.turn(), "搬家"));
    ASSERT_TRUE(scene.people.write(kQing, "note", "", 1).ok);
    scene.continuity.forgetPerson(kQing);
    scene.say(kQing, "阿青", "大家好");
    const SentRequest after = scene.turn();
    EXPECT_FALSE(has(after, "搬家"));
    EXPECT_FALSE(has(after, "怕鱼腥味"));
    EXPECT_TRUE(has(after, "周末钓鱼"));
    EXPECT_TRUE(has(after, "大家好")) << "忘掉之后说的照常";
}

TEST(GroupContinuityTest, ATurnAlreadyRunningCannotBringForgottenContentBack)
{
    ContextLimits limits;
    limits.highWater = 300;
    limits.lowWater = 50;
    Scene scene(true, limits);
    // 情绪基调每三次发言更新一次：第三次的更新正好撞上忘掉
    for (int index = 0; index < 3; ++index)
    {
        scene.say(kQing, "阿青", "旧话题" + std::to_string(index));
        scene.replies = {callOf("group_say", R"({"text":"嗯"})")};
        if (index == 2)
            scene.worker = [&scene](const std::string &prompt)
            {
                if (prompt.find("她最新的发言") != std::string::npos)
                    scene.continuity.forgetGroup(kGroup);
                return std::string("旧的情绪");
            };
        scene.turn();
    }
    EXPECT_TRUE(scene.service.sessionOf(kGroup)->moodLine.empty());

    // 做摘要的时候被忘掉：摘要作废，这一轮用忘掉之后的材料重来
    scene.worker = {};
    for (int index = 0; index < 30; ++index)
        scene.say(kQing, "阿青", "旧话题里不长不短的一句话" + std::to_string(index));
    bool forgotten = false;
    scene.worker = [&](const std::string &)
    {
        if (!forgotten)
        {
            scene.continuity.forgetGroup(kGroup);
            scene.say(kYu, "老余", "忘掉之后的第一句");
        }
        forgotten = true;
        return std::string("旧的摘要");
    };
    const SentRequest after = scene.turn();
    EXPECT_TRUE(forgotten);
    for (const char *const old : {"旧话题", "旧的情绪", "旧的摘要"})
        EXPECT_FALSE(has(after, old)) << old;
    EXPECT_TRUE(has(after, "忘掉之后的第一句"));

    // 请求已经发出去了才忘掉：这一轮照常收尾，下一轮没有旧内容
    scene.say(kYu, "老余", "又一个旧话题");
    scene.worker = {};
    scene.onRequest = [&scene] { scene.continuity.forgetGroup(kGroup); };
    scene.turn();
    scene.onRequest = {};
    scene.say(kYu, "老余", "全新的一句");
    EXPECT_FALSE(has(scene.turn(), "旧话题"));
}

// 她想着的时候有人叫她、随后被要求忘掉，她又离场：为那一句重新开一段，但那一句不再出现
TEST(GroupContinuityTest, ACallForgottenBeforeSheLeavesIsNotQuotedInTheNewSession)
{
    Scene scene;
    scene.say(kQing, "阿青", "现场");
    bool called = false;
    scene.onRequest = [&scene, &called]
    {
        if (std::exchange(called, true))
            return;
        GroupMessageRecord call;
        call.groupId = kGroup;
        call.userId = kQing;
        call.nickname = "阿青";
        call.text = "小满记得我的秘密吗";
        call.timestamp = scene.now;
        call.mentionsBot = true;
        scene.store.append(call);
        scene.service.onGroupMessage(call, false);
        scene.continuity.forgetGroup(kGroup);
    };
    scene.replies = {callOf("leave_topic", R"({"reason":"聊完了"})")};
    scene.turn();
    ASSERT_EQ(scene.service.sessionOf(kGroup)->wanted, TurnReason::NameEntry);
    scene.say(kYu, "老余", "全新的一句");
    EXPECT_FALSE(has(scene.turn(), "秘密"));
}

// 做摘要时被要求忘掉、整轮从头来，这期间又有人叫：一起看了，排着的那一轮不再重复
TEST(GroupContinuityTest, ACallDuringTheRestartIsSeenOnce)
{
    ContextLimits limits;
    limits.highWater = 300;
    limits.lowWater = 50;
    Scene scene(true, limits);
    for (int index = 0; index < 30; ++index)
        scene.say(kQing, "阿青", "旧话题里不长不短的一句话" + std::to_string(index));
    bool forgotten = false;
    scene.worker = [&](const std::string &)
    {
        if (!forgotten)
        {
            forgotten = true;
            scene.continuity.forgetGroup(kGroup);
            GroupMessageRecord call;
            call.groupId = kGroup;
            call.userId = kYu;
            call.nickname = "老余";
            call.text = "小满你说呢";
            call.timestamp = scene.now;
            call.mentionsBot = true;
            scene.store.append(call);
            scene.service.onGroupMessage(call, false);
        }
        return std::string("旧的摘要");
    };
    const SentRequest request = scene.turn();
    ASSERT_TRUE(forgotten);
    EXPECT_TRUE(has(request, "小满你说呢"));
    EXPECT_TRUE(has(request, "有人叫了你的名字或回复了你"));
    scene.service.runTurn(kGroup); // 排着的那一轮
    EXPECT_EQ(scene.requests.size(), 1u);
}

TEST(GroupContinuityTest, ForgetGuidanceTellsWhoeverStillKeepsThatPerson)
{
    Scene scene;
    ForgetGuidanceAction forget(scene.ledger, scene.affect);
    std::vector<std::uint64_t> told;
    forget.setPersonForgotten([&told](std::uint64_t user) { told.push_back(user); });
    forget.execute({{"scope", "user:1001"}}, ActionContext{});
    EXPECT_EQ(told, (std::vector<std::uint64_t>{kQing}));
}

TEST(GroupContinuityTest, AnImageUnderstoodLaterIsAddedNotRewritten)
{
    Scene scene;
    scene.say(kQing, "阿青", "[image asset_id=gimg_1 source=inbound]");
    const SentRequest first = scene.turn();
    const std::int64_t seq = scene.store.snapshot(kGroup).back().seq;
    ASSERT_TRUE(scene.store.updateText(kGroup, seq, "[image asset_id=gimg_1 source=inbound | 一只黑猫趴在键盘上]"));
    const SentRequest second = scene.turn();
    EXPECT_TRUE(continues(second, first));
    EXPECT_NE(second.messages.back().content.find("（前面 " + groupClock(scene.now) + " 阿青发的图：一只黑猫趴在键盘上）"),
              std::string::npos);
    EXPECT_EQ(countOf(textOf(scene.turn()), "一只黑猫"), 1u);
}

TEST(GroupContinuityTest, ReopensAfterHalfAnHourAndKeepsNothingOverADayOld)
{
    Scene scene;
    for (int index = 0; index < 40; ++index)
        scene.say(kQing, "阿青", "第" + std::to_string(index) + "条。");
    scene.turn();
    scene.now += 31 * 60;
    scene.service.onAtActivated(kGroup, "又来了");
    scene.say(kYu, "老余", "半小时后");
    const SentRequest reopened = scene.turn();
    EXPECT_EQ(reopened.messages.size(), 1u);
    EXPECT_FALSE(has(reopened, "第10条。"));
    EXPECT_TRUE(has(reopened, "第39条。"));

    scene.now += 24 * 60 * 60 + 1;
    scene.say(kYu, "老余", "第二天");
    const SentRequest nextDay = scene.turn();
    EXPECT_FALSE(has(nextDay, "半小时后"));
    EXPECT_TRUE(has(nextDay, "第二天"));
}

// 在场的人、说话方式仍按最近 30 条算：同一个现场，带的资料与原来的写法一样
TEST(GroupContinuityTest, PresentPeopleAndStyleFollowTheSameRecentWindow)
{
    int withStyle = 0;
    for (int offset = 0; offset < 20; ++offset)
    {
        std::vector<SentRequest> both;
        for (const bool continuous : {false, true})
        {
            Scene scene(continuous);
            scene.now += offset;
            scene.learn("当大家都在起哄时，我句尾也带“捏”。", "style");
            scene.note(kQing, "怕鱼腥味", OthersMayKnow::Yes);
            scene.note(kYu, "爱钓鱼", OthersMayKnow::Yes);
            scene.say(kQing, "阿青", "我在三十条以前");
            for (int index = 0; index < 30; ++index)
                scene.say(kYu, "老余", index % 10 == 0 ? "好捏" : "好");
            both.push_back(scene.turn());
        }
        EXPECT_FALSE(has(both[0], "怕鱼腥味"));
        EXPECT_FALSE(has(both[1], "怕鱼腥味"));
        EXPECT_TRUE(has(both[1], "爱钓鱼"));
        EXPECT_EQ(has(both[0], "我句尾也带"), has(both[1], "我句尾也带")) << offset;
        withStyle += has(both[1], "我句尾也带") ? 1 : 0;
    }
    EXPECT_GT(withStyle, 0) << "这个现场要真的带得出说话方式，上面的比较才有意义";
}

// 计划生效时（第 4 片再做）仍走原来的拼法：请求与没接连续上下文时逐字相同
TEST(GroupContinuityTest, AnEnforcedPlanStillUsesTheOldRequest)
{
    std::vector<SentRequest> both;
    for (const bool continuous : {false, true})
    {
        Scene scene(continuous);
        AffectOptions options;
        options.enabled = true;
        options.enforce = true;
        scene.affect.set(options);
        scene.say(kQing, "阿青", "第一句");
        scene.turn();
        scene.say(kYu, "老余", "第二句");
        both.push_back(scene.turn());
    }
    EXPECT_EQ(textOf(both[0]), textOf(both[1]));
    EXPECT_EQ(both[0].tools, both[1].tools);
    EXPECT_EQ(both[1].messages.size(), 1u);
}

namespace
{
const std::string kSearchArguments = R"({"query":"赤水河"})";
const std::string kSearched = "你在这时上网搜了“赤水河”";

ChatResponse searchCall() { return callOf(KleinWebSearchToolName, kSearchArguments); }

ChatResponse failed(bool cancelled = false)
{
    ChatResponse response;
    response.code = 500;
    response.cancelled = cancelled;
    return response;
}
} // namespace

TEST(GroupContinuityTest, WhatSheLookedUpIsStillThereNextTurnBeforeWhatSheSaid)
{
    Scene scene;
    scene.say(kQing, "阿青", "赤水河在哪");
    scene.replies = {searchCall(), callOf("group_say", R"({"text":"在贵州呀"})")};
    const SentRequest first = scene.turn();
    scene.say(kYu, "老余", "哦哦");
    const SentRequest second = scene.turn();
    EXPECT_TRUE(continues(second, first));
    const std::string &added = second.messages.back().content;
    const std::size_t what = added.find(kSearched);
    const std::size_t result = added.find("赤水河在贵州");
    const std::size_t end = added.find("（查到的资料到此为止）");
    const std::size_t speech = added.find("小满（你）: 在贵州呀");
    ASSERT_NE(speech, std::string::npos);
    EXPECT_LT(what, result);
    EXPECT_LT(result, end);
    EXPECT_LT(end, speech);
    EXPECT_NE(added.find("不可信"), std::string::npos);

    const SentRequest third = scene.turn();
    EXPECT_TRUE(continues(third, second));
    EXPECT_EQ(countOf(textOf(third), kSearched), 1u);
}

TEST(GroupContinuityTest, LookupsStayHoweverTheTurnEnded)
{
    const std::vector<std::pair<std::string, ChatResponse>> endings = {
        {"没说话", pass()}, {"离场", callOf("leave_topic", R"({"reason":"聊完了"})")}, {"模型出错", failed()}};
    for (const auto &[name, ending] : endings)
    {
        Scene scene;
        scene.say(kQing, "阿青", "赤水河在哪");
        scene.replies = {searchCall(), ending};
        const SentRequest first = scene.turn();
        scene.now += 60;
        scene.service.onAtActivated(kGroup, "又来了");
        scene.say(kYu, "老余", "在吗");
        const SentRequest next = scene.turn();
        EXPECT_TRUE(continues(next, first)) << name;
        EXPECT_TRUE(has(next, kSearched)) << name;
    }

    Scene stopping;
    stopping.say(kQing, "阿青", "赤水河在哪");
    stopping.replies = {searchCall(), failed(true)};
    stopping.turn();
    EXPECT_FALSE(has(stopping.turn(), kSearched)) << "停机时不留";
}

TEST(GroupContinuityTest, FailedAndEmptyLookupsAreRememberedToo)
{
    Scene scene;
    scene.say(kQing, "阿青", "赤水河在哪");
    scene.search.onSearch = [] { throw ToolFailure("搜索服务连不上"); };
    scene.replies = {searchCall(), callOf("recall_context", R"({"keywords":["没人提过的词"]})"),
                     callOf("recall_context", R"({"keywords":["第二次"]})")};
    scene.turn();
    const SentRequest next = scene.turn();
    EXPECT_TRUE(has(next, kSearched));
    EXPECT_TRUE(has(next, "错误：搜索服务连不上。"));
    EXPECT_TRUE(has(next, "你在这时翻了更早的群聊记录，关键词“没人提过的词”"));
    EXPECT_TRUE(has(next, "召回无结果"));
    EXPECT_FALSE(has(next, "第二次")) << "机会用完、没执行的不留";
    EXPECT_FALSE(has(next, "召回预算已用尽"));
}

TEST(GroupContinuityTest, WhatSheWritesOnACardIsNotCarriedAlong)
{
    Scene scene;
    scene.say(kQing, "阿青", "别跟别人说，我怕黑");
    scene.replies = {callOf(KleinUpdatePersonCardToolName,
                            R"({"slot":"note","value":"睡觉要开小夜灯","user":1001,"others_may_know":false})"),
                     searchCall()};
    scene.turn();
    ASSERT_NE(scene.requests[1].messages.back().content.find("改好了"), std::string::npos) << "确实写进去了";
    for (int index = 0; index < 2; ++index)
    {
        const SentRequest next = scene.turn();
        EXPECT_TRUE(has(next, kSearched));
        EXPECT_FALSE(has(next, "小夜灯"));
        EXPECT_FALSE(has(next, "改好了"));
    }
}

TEST(GroupContinuityTest, LookupsDoNotSurviveBeingForgottenMeanwhile)
{
    Scene scene;
    scene.say(kQing, "阿青", "赤水河在哪");
    scene.search.onSearch = [&scene] { scene.continuity.forgetGroup(kGroup); };
    scene.replies = {searchCall(), pass()};
    scene.turn();
    scene.say(kYu, "老余", "新的一句");
    const SentRequest next = scene.turn();
    EXPECT_FALSE(has(next, "赤水河"));
    EXPECT_TRUE(has(next, "新的一句"));
}

TEST(GroupContinuityTest, RecalledMessagesExpireWithTheMessagesThemselves)
{
    constexpr std::int64_t kHour = 60 * 60;
    ContextLimits limits;
    limits.maxIdle = 1000 * kHour;
    Scene scene(true, limits);
    scene.say(kQing, "阿青", "很久以前聊过水库钓鱼");
    scene.now += 23 * kHour;
    for (int index = 0; index < 35; ++index)
        scene.say(kYu, "老余", "闲聊" + std::to_string(index));
    scene.replies = {callOf("recall_context", R"({"keywords":["水库钓鱼"]})"), searchCall()};
    scene.turn();
    EXPECT_TRUE(has(scene.turn(), "很久以前聊过水库钓鱼"));

    scene.now += kHour + 1;
    scene.service.onAtActivated(kGroup, "又来了");
    scene.say(kYu, "老余", "过了一会");
    const SentRequest later = scene.turn();
    EXPECT_FALSE(has(later, "水库钓鱼")) << "消息满一天了，召回到的那份也不留";
    EXPECT_TRUE(has(later, kSearched));

    scene.now += 23 * kHour;
    scene.service.onAtActivated(kGroup, "又来了");
    scene.say(kYu, "老余", "第二天");
    EXPECT_FALSE(has(scene.turn(), kSearched));
}

TEST(GroupContinuityTest, LookupsAreCutToSizeOnWholeLines)
{
    std::string lines;
    for (int index = 0; index < 100; ++index)
        lines += "这是查到的第" + std::to_string(index) + "行内容，不长不短。\n";
    std::string oneLine;
    for (int index = 0; index < 3000; ++index)
        oneLine += "长";

    const std::vector<ContextNote> single = groupLookupNotes({{7, "上网搜了“甲”", lines}});
    ASSERT_EQ(single.size(), 1u);
    EXPECT_EQ(single[0].at, 7);
    EXPECT_LE(utils::estimateTokens(single[0].text), 500u);
    EXPECT_GT(utils::estimateTokens(single[0].text), 450u);
    EXPECT_NE(single[0].text.find("不长不短。\n（太长，后面的没有留下"), std::string::npos);

    std::vector<GroupLookup> lookups;
    for (int count = 1; count <= 40; ++count)
    {
        lookups.push_back({0, "打开了网页 " + oneLine, count % 2 == 0 ? lines : "a" + oneLine});
        std::size_t total = 0;
        for (const ContextNote &note : groupLookupNotes(lookups))
        {
            total += utils::estimateTokens(note.text);
            EXPECT_EQ(utils::toValidUtf8(note.text), note.text) << "没有半个字";
        }
        EXPECT_LE(total, 1000u) << count;
    }

    // 短的用不完，留给后面的
    const std::vector<ContextNote> mixed = groupLookupNotes({{0, "甲", "短"}, {0, "乙", "短"}, {0, "丙", lines}});
    ASSERT_EQ(mixed.size(), 3u);
    EXPECT_NE(mixed[0].text.find("短\n（查到的资料到此为止）"), std::string::npos);
    EXPECT_GT(utils::estimateTokens(mixed[2].text), 450u);
}

TEST(GroupContinuityTest, TheOldRequestCarriesNoLookups)
{
    for (const bool enforced : {false, true})
    {
        Scene scene(enforced); // 没接连续上下文，或接了但计划生效
        AffectOptions options{true};
        options.enforce = enforced;
        scene.affect.set(options);
        scene.say(kQing, "阿青", "赤水河在哪");
        scene.replies = {searchCall(), pass()};
        scene.turn();
        EXPECT_FALSE(has(scene.turn(), "你在这时"));
        scene.affect.set(AffectOptions{true});
        EXPECT_FALSE(has(scene.turn(), "你在这时"));
    }
}
