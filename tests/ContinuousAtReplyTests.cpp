// 群里被 @ 的回复接在群聊的连续上下文后面（ADR-056）：留着的部分全群可见，只给这一轮用的不留。
// 主动接话走真实的 EngagementService，和被 @ 用同一个 GroupContinuity。昵称、编号、内容都是编的

#include <gtest/gtest.h>

#include "GroupCardFixture.h"
#include "SplitWorld.h"

#include "Action/ListRemindersAction.h"
#include "Action/WebSearchAction.h"
#include "Affect/DecisionStore.h"
#include "Affect/JudgePolicy.h"
#include "Perception/EngagementService.h"
#include "Perception/GroupContinuity.h"
#include "Tool/ActionTool.h"
#include "Tool/InspectImageTool.h"
#include "Tool/RecallConversationTool.h"

#include <algorithm>
#include <atomic>
#include <fstream>

namespace
{
using namespace split_tests;

constexpr std::uint64_t kThird = 9;
const std::string kSearched = "你在这时上网搜了“赤水河”";
const std::string kFixedPrivateNote = "你和 @ 你的人可能私聊过";

std::string textOf(const ChatRequest &request)
{
    std::string text = request.system_prompt;
    for (const ChatMessage &message : request.history)
        text += "\n" + message.content;
    return text;
}

bool sameMessage(const ChatMessage &a, const ChatMessage &b)
{
    return a.role == b.role && a.content == b.content && a.images.size() == b.images.size();
}

// 后一次请求是不是以前一次请求的消息开头
bool continues(const std::vector<ChatMessage> &later, const std::vector<ChatMessage> &earlier)
{
    return earlier.size() <= later.size() && std::equal(earlier.begin(), earlier.end(), later.begin(), sameMessage);
}

bool continues(const ChatRequest &later, const ChatRequest &earlier)
{
    return later.system_prompt == earlier.system_prompt && later.tools == earlier.tools &&
           continues(later.history, earlier.history);
}

class FakeSearch final : public SearchProvider
{
public:
    SearchResponse search(const SearchRequest &) override
    {
        SearchResponse response;
        response.answer = "赤水河在贵州";
        return response;
    }
};

struct ContinuousWorld : CardWorld
{
    explicit ContinuousWorld(ContextLimits limits = {}, bool wired = true)
        : continuity(observed.store, limits),
          engagement(observed.bot, &observed.store, bot.liveAffect, nullptr, [this] { return now; }, &continuity)
    {
        bot.message.setGroupCards(&groupCards.cards);
        const DigestWorker worker = [this](const std::string &, const std::string &material, const std::string &)
        {
            folded.push_back(material);
            return std::string("合并后的摘要");
        };
        if (wired)
            bot.message.setContinuity(&continuity, observed.bot, worker);

        observed.service.setEngagement(&engagement);
        engagement.setPersonCards(&cards);
        engagement.setGroupCards(&groupCards.cards);
        engagement.setCardNotesOf([](std::uint64_t) { return cardNotesForOthers(onebot::conversationKindOf, kHere); });
        engagement.setSubmitTurn([](std::uint64_t) { return true; });
        engagement.setWorker(worker);
        engagement.setMainAgent([this](const std::string &system, const std::vector<ChatMessage> &messages,
                                       const std::vector<std::string> &tools, const std::string &)
        {
            ChatRequest request;
            request.system_prompt = system;
            request.history = messages;
            request.tools = tools;
            joined.push_back(request);
            ChatResponse silent;
            silent.code = 200;
            silent.finish_reason = "stop";
            return silent;
        });
    }

    void askAs(std::uint64_t user, const std::string &nickname, const std::string &text, const std::string &replyTo = {})
    {
        InboundMessage at = inGroup(user, nickname, text);
        at.mentioned_ids = {10086};
        at.reply_to_message_id_raw = replyTo;
        observed.service.observe(at);
        bot.message.handleMessage(at);
    }
    // 跑一轮，返回这一轮的第一次请求
    ChatRequest askAndSee(std::uint64_t user, const std::string &nickname, const std::string &text)
    {
        const std::size_t before = seen.chats.size();
        askAs(user, nickname, text);
        return seen.chats.at(before);
    }
    ChatRequest joinIn()
    {
        const std::size_t before = joined.size();
        engagement.onAtActivated(kGroup, "接着聊");
        engagement.runTurn(kGroup);
        return joined.at(before);
    }
    // 之后任何一轮都不该再有：同一个人再 @、别人 @、主动接话
    void expectGoneAfterwards(const std::vector<std::string> &pieces)
    {
        chat = [](const ChatRequest &) { return answer("嗯"); };
        for (const ChatRequest &request : {askAndSee(kAsker, "阿青", "在吗"), askAndSee(kThird, "栗子", "在吗"), joinIn()})
            for (const std::string &piece : pieces)
                EXPECT_FALSE(contains(textOf(request), piece)) << piece;
        for (const std::string &material : folded)
            for (const std::string &piece : pieces)
                EXPECT_FALSE(contains(material, piece)) << piece;
    }
    // 依次调用这些工具，然后开口
    void useTools(std::vector<std::pair<std::string, std::string>> calls)
    {
        chat = [calls, next = std::make_shared<std::size_t>(0)](const ChatRequest &)
        {
            if (*next == calls.size())
                return answer("好");
            const auto &[name, arguments] = calls[(*next)++];
            return callTool(name, arguments);
        };
    }
    void withSearch() { bot.tools.registerTool(std::make_unique<ActionTool>(searchAction)); }

    static WebSearchOptions searchOn()
    {
        WebSearchOptions options;
        options.enabled = true;
        return options;
    }

    GroupCardFixture groupCards{observed.directory.path() + "/cards.db"};
    GroupContinuity continuity;
    EngagementService engagement;
    FakeSearch search;
    Live<WebSearchOptions> searchOptions{searchOn()};
    WebSearchAction searchAction{search, searchOptions};
    std::vector<ChatRequest> joined; // 主动接话的请求
    Lines folded;                    // 交去做摘要的材料
};

const std::pair<std::string, std::string> kSearchCall = {KleinWebSearchToolName, R"({"query":"赤水河"})"};
} // namespace

// ---------- 接着往后写 ----------

TEST(ContinuousAtReplyTest, EachRequestContinuesTheLastOneWhoeverAsksAndWhateverComesBetween)
{
    ContinuousWorld world;
    world.withSearch();
    world.note(kOtherPerson, "爱钓鱼", kHere, OthersMayKnow::Yes);
    ASSERT_TRUE(world.groupCards.cards.write(kGroup, "常聊", "钓鱼").ok);

    const ChatRequest first = world.askAndSee(kAsker, "阿青", "你去不去");
    ASSERT_EQ(first.history.size(), 1U) << "没有尾巴";
    const std::string opening = first.history[0].content;
    EXPECT_TRUE(contains(opening, "阿青: 你去不去")) << opening;
    EXPECT_TRUE(contains(opening, "你记下：爱钓鱼")) << opening;
    EXPECT_TRUE(contains(opening, "常聊")) << opening;
    EXPECT_TRUE(contains(opening, "这次是 阿青（QQ 7）在 ")) << opening;
    EXPECT_TRUE(contains(opening, " @ 了你，那句是「你去不去」。直接写出你的回复。")) << opening;

    world.now += 30;
    const ChatRequest joined = world.joinIn();
    EXPECT_TRUE(continues(joined.history, first.history)) << "主动接话接着写";
    EXPECT_EQ(countOf(textOf(joined), "（你）: 好"), 1U) << "她对 @ 的回复是群聊里的一行";

    world.now += 30;
    world.say(kOtherPerson, "老余", "那我带鱼竿");
    const ChatRequest second = world.askAndSee(kThird, "栗子", "几点出发");
    EXPECT_TRUE(continues(second, first)) << "中间夹着主动接话，别人 @ 也一样";
    EXPECT_TRUE(continues(second.history, joined.history));

    world.now += 30;
    const ChatRequest third = world.askAndSee(kAsker, "阿青", "行");
    EXPECT_TRUE(continues(third, second));
    EXPECT_TRUE(continues(world.joinIn(), joined)) << "主动接话前后也一样";
    EXPECT_EQ(countOf(textOf(third), "（你）: 好"), 2U) << "不重不漏";
    EXPECT_EQ(countOf(textOf(third), "你记下：爱钓鱼"), 1U) << "资料写过就不再写";
}

TEST(ContinuousAtReplyTest, StayingSilentLeavesNoTrace)
{
    ContinuousWorld world;
    world.chat = [](const ChatRequest &) { return answer("[不回应]"); };
    world.askAs(kAsker, "阿青", "在吗");
    EXPECT_TRUE(world.bot.sender.texts.empty());
    const std::string next = world.askAndSee(kThird, "栗子", "人呢").history.back().content;
    EXPECT_FALSE(contains(next, "[不回应]")) << next;
}

TEST(ContinuousAtReplyTest, BareAndLongAndReplyingQuestionsAreAskedInFull)
{
    ContinuousWorld world;
    std::string request = world.askAndSee(kAsker, "阿青", "").history.back().content;
    EXPECT_TRUE(contains(request, "@ 了你。（对方只是@了你，没有附带任何文字）直接写出你的回复。")) << request;

    std::string longText;
    for (int index = 0; index < 400; ++index)
        longText += "第" + std::to_string(index) + "件事，";
    request = world.askAndSee(kAsker, "阿青", longText).history.back().content;
    EXPECT_TRUE(contains(request, "全文是：\n" + longText)) << "群聊里那一行截短了";
}

TEST(ContinuousAtReplyTest, SystemStaysTheSameForEveryoneAndSaysHowToLookBack)
{
    ContinuousWorld world;
    const std::string without = world.askAndSee(kAsker, "阿青", "在吗").system_prompt;
    EXPECT_FALSE(contains(without, kFixedPrivateNote)) << "翻以前对话的工具没开放";

    world.bot.tools.registerTool(std::make_unique<RecallConversationTool>(world.bot.memory));
    world.bot.store.append(kAsker, "user", "我在做相册", world.now, kPrivate);
    const ChatRequest talked = world.askAndSee(kAsker, "阿青", "在吗");
    const ChatRequest stranger = world.askAndSee(kThird, "栗子", "在吗");
    EXPECT_EQ(countOf(talked.system_prompt, kFixedPrivateNote), 1U);
    EXPECT_TRUE(contains(talked.system_prompt, KleinRecallConversationToolName));
    EXPECT_TRUE(contains(talked.system_prompt, "像本来就在群里的人那样自然接话。\n\n[系统注] 你和 @ 你的人可能私聊过，"
                                               "私聊的内容不在这里；想知道的话，可以自己用 recall_conversation 去翻。"));
    EXPECT_EQ(talked.system_prompt, stranger.system_prompt) << "私聊过没有，system 都一样";
    EXPECT_FALSE(contains(textOf(talked), "最近一次是")) << textOf(talked);
}

// ---------- 用完就丢的尾巴 ----------

TEST(ContinuousAtReplyTest, RecalledEvidenceIsOnlyForThisTurn)
{
    ContextLimits small;
    small.highWater = 300;
    small.lowWater = 60;
    ContinuousWorld world(small);
    world.bot.store.append(kAsker, "user", "我的猫叫花生", world.now, kHere);
    world.askAs(kAsker, "阿青", "我以前说过我的猫叫什么吗");

    const ChatRequest &request = world.lastRequest();
    ASSERT_GE(request.history.size(), 2U);
    const std::string tail = request.history.back().content;
    EXPECT_TRUE(contains(tail, "我的猫叫花生")) << tail;
    EXPECT_FALSE(contains(tail, "当前用户问题")) << "提问在前一条里";
    EXPECT_FALSE(contains(request.history[request.history.size() - 2].content, "花生"));
    for (int index = 0; index < 12; ++index)
        world.say(kOtherPerson, "老余", "闲聊几句，凑够长度好让旧的并进摘要，第" + std::to_string(index) + "句");
    world.expectGoneAfterwards({"花生", "retrieved_memory"});
    EXPECT_FALSE(world.folded.empty()) << "确实做过摘要";
}

TEST(ContinuousAtReplyTest, EarlierRelatedLinesComeInTheTailOnlyWhenNotAlreadyThere)
{
    ContinuousWorld world;
    world.say(kOtherPerson, "老余", "水库钓鱼要办证");
    const std::string repliedId = std::to_string(world.lastMessageId);
    world.say(kThird, "栗子", "楼下新开了家面馆");
    for (int index = 0; index < 35; ++index)
        world.say(kThird, "栗子", "闲聊" + std::to_string(index));

    world.askAs(kAsker, "阿青", "水库钓鱼要什么手续");
    std::string tail = world.lastQuestion();
    EXPECT_TRUE(contains(tail, "老余: 水库钓鱼要办证")) << tail;
    EXPECT_FALSE(contains(tail, "面馆")) << "对不上的不带";
    EXPECT_FALSE(contains(tail, "闲聊")) << "请求里已经有的不带";

    world.askAs(kAsker, "阿青", "真的假的", repliedId);
    EXPECT_TRUE(contains(world.lastQuestion(), "老余: 水库钓鱼要办证\n")) << "回复的那条不在请求里，也带上";
    world.expectGoneAfterwards({"老余: 水库钓鱼要办证", "可能和这次有关"});
}

namespace
{
// 主模型看得懂图；还要能换成“说自己看不懂”
void letTheModelSee(ContinuousWorld &world)
{
    std::ofstream(world.bot.directory.path() + "/models.json")
        << R"({"Models":[{"ModelName":["test-model"],"api_key":"k","Capabilities":{"vision":true},)"
           R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
    ASSERT_TRUE(world.bot.registry.reload());
}
} // namespace

// 从入口走：图只在这一轮的尾巴里，以后只剩群聊那一行里的编号
TEST(ContinuousAtReplyTest, AnAttachedImageIsSentOnceAndLeavesOnlyItsPlaceholder)
{
    ContinuousWorld world;
    letTheModelSee(world);
    ImageAssetStore shared(world.dbPath(), world.bot.directory.path() + "/group-images", "group_image_assets", "gimg_");
    Message message(world.bot.session, world.bot.chat, world.bot.sender, world.bot.assets, world.bot.commands,
                    world.bot.liveMessage, world.bot.liveAffect, nullptr, nullptr, &world.observed.service, nullptr,
                    &shared, nullptr, nullptr, nullptr, [&world] { return world.now; }, true);
    message.setConversationIdOf(testConversationIdOf);
    message.setConversationKindOf(onebot::conversationKindOf);
    message.setContinuity(&world.continuity, world.observed.bot, {});
    InboundMessage at = world.inGroup(kAsker, "阿青", "看看这张");
    at.mentioned_ids = {10086};
    at.message_data_url = "https://example.test/cat.png";
    // 观察路径已先入库，按消息编号认出来，不用下载
    const auto image = shared.saveBase64(kGroup, "aGVsbG8=", "inbound", "", at.message_id);
    ASSERT_TRUE(image);
    world.observed.service.setImageImporter([&image](std::uint64_t, const std::string &, std::int64_t) { return image; });
    world.observed.service.observe(at);
    message.handleMessage(at);

    const ChatRequest first = world.lastRequest();
    ASSERT_EQ(first.history.size(), 2U);
    EXPECT_TRUE(first.history[0].images.empty());
    EXPECT_TRUE(contains(first.history[0].content, "那句是「看看这张")) << first.history[0].content;
    EXPECT_EQ(first.history[1].images.size(), 1U);

    const ChatRequest next = world.askAndSee(kThird, "栗子", "什么图");
    ASSERT_EQ(next.history.size(), 2U);
    EXPECT_TRUE(sameMessage(next.history[0], first.history[0]));
    EXPECT_TRUE(next.history[1].images.empty());
    EXPECT_TRUE(contains(textOf(next), image->asset_id));
}

TEST(ContinuousAtReplyTest, AModelThatRefusesTheImageOnlyChangesTheTail)
{
    ContinuousWorld world;
    letTheModelSee(world);
    ChatImageContent image{"gimg_1", "image/png", encodedImage("aGVsbG8=")};
    ConversationScope scope;
    scope.speaker = kAsker;
    ReplyExtras extras;
    extras.readyHistory = std::vector<ChatMessage>{{"user", "留着的一段"}};
    extras.currentImage = image;
    bool refused = false;
    world.chat = [&refused](const ChatRequest &)
    {
        ChatResponse response = answer("好");
        if (!refused)
        {
            refused = true;
            response = {};
            response.code = 400;
            response.multimodal_unsupported = true;
        }
        return response;
    };
    world.bot.chat.reply(scope, "看看这张", extras);

    ASSERT_EQ(world.seen.chats.size(), 2U);
    const ChatRequest &first = world.seen.chats[0];
    ASSERT_EQ(first.history.size(), 2U);
    EXPECT_TRUE(first.history[0].images.empty());
    EXPECT_EQ(first.history[0].content, "留着的一段");
    EXPECT_EQ(first.history[1].images.size(), 1U);
    EXPECT_TRUE(contains(first.history[1].content, "inspect_image"));
    const ChatRequest &retried = world.seen.chats[1];
    EXPECT_EQ(retried.history[0].content, "留着的一段") << "模型说看不懂图，改的也只是尾巴";
    EXPECT_TRUE(retried.history[1].images.empty());
    EXPECT_TRUE(contains(retried.history[1].content, "未能直接附上"));
}

TEST(ContinuousAtReplyTest, AReadyHistoryWithNothingToAddIsSentAsIs)
{
    ContinuousWorld world;
    ConversationScope scope;
    scope.speaker = kAsker;
    ReplyExtras extras;
    extras.readyHistory = std::vector<ChatMessage>{{"user", "甲"}, {"user", "乙"}};
    world.bot.chat.reply(scope, "乙", extras);
    ASSERT_EQ(world.lastRequest().history.size(), 2U);
    EXPECT_EQ(world.lastQuestion(), "乙");
}

TEST(ContinuousAtReplyTest, FollowUpsAreMentionedOnlyThisTurn)
{
    ContinuousWorld world;
    InboundMessage at = world.inGroup(kAsker, "阿青", "在吗");
    at.mentioned_ids = {10086};
    world.observed.service.observe(at);
    world.bot.message.handleMessage(at, "后面还有两条");
    EXPECT_EQ(world.lastQuestion(), "[系统注] 后面还有两条");
    world.expectGoneAfterwards({"后面还有两条"});
}

// ---------- 只给说话人看的 ----------

TEST(ContinuousAtReplyTest, WhatOnlyTheSpeakerMaySeeNeverStays)
{
    ContinuousWorld world;
    world.note(kAsker, "在看心理咨询", kPrivate, OthersMayKnow::No);
    world.note(kAsker, "爱吃面", kHere, OthersMayKnow::Yes);
    world.useTools({{KleinReadPersonCardToolName, "{}"}});
    const ChatRequest first = world.askAndSee(kAsker, "阿青", "你记得我什么");
    EXPECT_TRUE(contains(textOf(first), "你记下：爱吃面")) << textOf(first);
    EXPECT_FALSE(contains(textOf(first), "心理咨询")) << "本人 @ 也不自动写进留着的部分";
    EXPECT_TRUE(contains(world.lastQuestion(), "在看心理咨询")) << "自己去看才有";
    world.expectGoneAfterwards({"心理咨询"});
    EXPECT_TRUE(continues(world.lastRequest(), first)) << "两条路看到的资料一样，没有因此重开";
}

TEST(ContinuousAtReplyTest, OrdinaryLookupsStayForLaterTurns)
{
    ContinuousWorld world;
    world.withSearch();
    world.useTools({kSearchCall});
    const ChatRequest first = world.askAndSee(kAsker, "阿青", "赤水河在哪");
    world.chat = [](const ChatRequest &) { return answer("嗯"); };
    const ChatRequest next = world.askAndSee(kThird, "栗子", "哪里的河");
    EXPECT_TRUE(continues(next, first));
    const std::string added = next.history.back().content;
    ASSERT_TRUE(contains(added, kSearched)) << added;
    EXPECT_TRUE(contains(added, "赤水河在贵州"));
    EXPECT_LT(added.find(kSearched), added.find("（你）: 好")) << "先查到，后开口";
    EXPECT_EQ(countOf(textOf(world.joinIn()), kSearched), 1U);
}

TEST(ContinuousAtReplyTest, LookupsAreDroppedWhenTheTurnTouchedAnythingPersonal)
{
    const std::pair<std::string, std::string> recall = {KleinRecallConversationToolName, R"({"queries":["相册"]})"};
    const std::pair<std::string, std::string> card = {KleinReadPersonCardToolName, "{}"};
    const std::pair<std::string, std::string> update = {
        KleinUpdatePersonCardToolName, R"({"slot":"note","value":"怕黑","others_may_know":false})"};
    const std::pair<std::string, std::string> reminders = {KleinListRemindersToolName, "{}"};
    struct Case
    {
        std::string name;
        std::vector<std::pair<std::string, std::string>> calls;
        std::string albumOrigin; // 相册那句是在哪说的
        bool kept;
    };
    for (const Case &item : std::vector<Case>{
             {"翻到私聊的，再去搜", {recall, kSearchCall}, kPrivate, false},
             {"先搜，再翻到私聊的", {kSearchCall, recall}, kPrivate, false},
             {"来源不明的按私聊算", {recall, kSearchCall}, "", false},
             {"翻到的都是群里说的", {recall, kSearchCall}, kHere, true},
             {"看过卡片", {card, kSearchCall}, kHere, false},
             {"写过卡片", {update, kSearchCall}, kHere, false},
             {"列过提醒", {reminders, kSearchCall}, kHere, false}})
    {
        ContinuousWorld world;
        world.withSearch();
        world.bot.tools.registerTool(std::make_unique<RecallConversationTool>(world.bot.memory));
        world.bot.tools.registerTool(std::make_unique<ActionTool>(world.update));
        ReminderStore reminderStore(world.dbPath());
        ReminderService reminderService(reminderStore);
        ListRemindersAction list(reminderService);
        world.bot.tools.registerTool(std::make_unique<ActionTool>(list));
        reminderService.add(kAsker, "复诊", kNoon + 600, "none", kPrivate);
        world.note(kAsker, "爱吃面", kHere, OthersMayKnow::Yes);
        world.bot.store.append(kAsker, "user", "相册做好了一半", world.now, item.albumOrigin);

        world.useTools(item.calls);
        world.askAs(kAsker, "阿青", "那个我弄好了");
        ASSERT_EQ(world.seen.chats.size(), item.calls.size() + 1) << item.name;
        world.chat = [](const ChatRequest &) { return answer("嗯"); };
        const std::string next = textOf(world.askAndSee(kThird, "栗子", "在吗"));
        EXPECT_EQ(contains(next, kSearched), item.kept) << item.name;
        EXPECT_FALSE(contains(next, "相册做好了一半")) << item.name;
        EXPECT_FALSE(contains(next, "复诊")) << item.name;
        EXPECT_FALSE(contains(next, "怕黑")) << item.name;
    }
}

namespace
{
// 看图的模型：固定说看到一只猫
class CatVisionPort final : public LLMPort
{
public:
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &) override { return {}; }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &, const std::string &) override
    {
        VisionResponse response;
        response.code = 200;
        response.content = "一只橘猫";
        return response;
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }
};
} // namespace

TEST(ContinuousAtReplyTest, OnlyImagesFromTheGroupAreRemembered)
{
    for (const bool fromGroup : {true, false})
    {
        ContinuousWorld world;
        world.bot.dock.registerStandard("Cat", std::make_unique<CatVisionPort>());
        ImageAssetStore shared(world.dbPath(), world.bot.directory.path() + "/group-images", "group_image_assets", "gimg_");
        ModelEndpointOptions vision;
        vision.model = "cat";
        vision.apiKey = "k";
        vision.endpoint = "https://example.test/vision";
        vision.apiStandard = "Cat";
        world.bot.tools.registerTool(std::make_unique<InspectImageTool>(world.bot.dock, world.bot.assets, vision, &shared));
        const auto image = fromGroup ? shared.saveBase64(kGroup, "aGVsbG8=", "inbound", "", 1)
                                     : world.bot.assets.saveBase64(kAsker, "aGVsbG8=", "inbound", "", 1);
        ASSERT_TRUE(image);

        world.useTools({{KleinInspectImageToolName, R"({"question":"这是什么","asset_id":")" + image->asset_id + "\"}"}});
        world.askAs(kAsker, "阿青", "看看那张");
        ASSERT_TRUE(contains(world.lastQuestion(), "一只橘猫")) << world.lastQuestion();
        world.chat = [](const ChatRequest &) { return answer("嗯"); };
        const std::string next = textOf(world.askAndSee(kThird, "栗子", "在吗"));
        EXPECT_EQ(contains(next, "一只橘猫"), fromGroup) << next;
        EXPECT_EQ(contains(next, "你在这时看了一张图"), fromGroup) << next;
    }
}

// ---------- 同时进行、途中被要求忘掉 ----------

namespace
{
// 等到 count 个人都到了再放行；有人一直不来就自己放行，用例随后会失败
class Gate
{
public:
    explicit Gate(int count) : waiting(count) {}
    void arrive()
    {
        --waiting;
        waitUntil([this] { return waiting <= 0; });
    }

private:
    std::atomic<int> waiting;
};
} // namespace

TEST(ContinuousAtReplyTest, TwoPeopleAskingAtOnceBothGetAnswered)
{
    ContinuousWorld world;
    Gate bothAsking(2);
    // 谁的请求：最后一条提问里写着
    world.chat = [&bothAsking](const ChatRequest &request)
    {
        bothAsking.arrive();
        const bool fromAsker = contains(request.history.back().content.substr(
            request.history.back().content.rfind("这次是")), "阿青");
        return answer(fromAsker ? "答阿青" : "答栗子");
    };
    const auto question = [&world](std::uint64_t user, const std::string &nickname, const std::string &text)
    {
        InboundMessage at = world.inGroup(user, nickname, text);
        at.mentioned_ids = {10086};
        world.observed.service.observe(at);
        return at;
    };
    const InboundMessage one = question(kAsker, "阿青", "甲问题");
    const InboundMessage two = question(kThird, "栗子", "乙问题");
    std::thread first([&] { world.bot.message.handleMessage(one); });
    std::thread second([&] { world.bot.message.handleMessage(two); });
    first.join();
    second.join();

    Lines said = world.observed.herWords();
    std::sort(said.begin(), said.end());
    EXPECT_EQ(said, (Lines{"答栗子", "答阿青"}));
    world.chat = [](const ChatRequest &) { return answer("嗯"); };
    const std::string next = textOf(world.askAndSee(kAsker, "阿青", "收到"));
    for (const char *line : {"阿青: 甲问题", "栗子: 乙问题", "（你）: 答阿青", "（你）: 答栗子"})
        EXPECT_EQ(countOf(next, line), 1U) << line << "\n" << next;
}

TEST(ContinuousAtReplyTest, AskingWhileSheIsJoiningInLosesNothing)
{
    ContinuousWorld world;
    Gate bothRunning(2);
    world.chat = [&bothRunning](const ChatRequest &)
    {
        bothRunning.arrive();
        return answer("在的");
    };
    world.engagement.onAtActivated(kGroup, "开场");
    world.engagement.setMainAgent([&](const std::string &, const std::vector<ChatMessage> &,
                                      const std::vector<std::string> &, const std::string &)
    {
        bothRunning.arrive();
        ChatResponse silent;
        silent.code = 200;
        silent.finish_reason = "stop";
        return silent;
    });
    std::thread joining([&] { world.engagement.runTurn(kGroup); });
    world.askAs(kAsker, "阿青", "在吗");
    joining.join();

    world.chat = [](const ChatRequest &) { return answer("嗯"); };
    const std::string next = textOf(world.askAndSee(kThird, "栗子", "收到"));
    for (const char *line : {"老余: 周末水库有人去吗", "阿青: 在吗", "（你）: 在的"})
        EXPECT_EQ(countOf(next, line), 1U) << line << "\n" << next;
}

// 读完材料、正在做摘要时被要求忘掉：重新读一遍，忘掉的不再出现，眼前这句照样要答
TEST(ContinuousAtReplyTest, ForgettingWhileTheMaterialIsBeingReadStartsOver)
{
    ContextLimits small;
    small.highWater = 200;
    small.lowWater = 40;
    ContinuousWorld world(small);
    world.withSearch();
    bool forgotten = false;
    world.bot.message.setContinuity(&world.continuity, world.observed.bot,
        [&](const std::string &, const std::string &, const std::string &)
        {
            if (!forgotten)
                world.continuity.forgetGroup(kGroup);
            forgotten = true;
            return std::string("摘要里有老余的秘密");
        });
    for (int index = 0; index < 15; ++index)
        world.say(kOtherPerson, "老余", "要忘掉的话，说得长一点好让它触发摘要" + std::to_string(index));
    world.useTools({kSearchCall});
    const ChatRequest request = world.askAndSee(kAsker, "阿青", "赤水河在哪");

    ASSERT_TRUE(forgotten);
    EXPECT_FALSE(contains(textOf(request), "要忘掉的话")) << textOf(request);
    EXPECT_FALSE(contains(textOf(request), "秘密")) << textOf(request);
    ASSERT_EQ(request.history.size(), 2U);
    EXPECT_FALSE(contains(request.history[0].content, "赤水河")) << "忘掉的那句不写进留着的部分";
    EXPECT_FALSE(contains(request.history[0].content, "阿青"));
    EXPECT_TRUE(contains(request.history[1].content, "@ 你的是 阿青（QQ 7），说的是：\n赤水河在哪"));
    world.expectGoneAfterwards({"赤水河"});
}

TEST(ContinuousAtReplyTest, LookupsAreDroppedWhenForgottenMeanwhile)
{
    ContinuousWorld world;
    world.withSearch();
    int round = 0;
    world.chat = [&](const ChatRequest &)
    {
        if (round++ == 0)
            return callTool(kSearchCall.first, kSearchCall.second);
        world.continuity.forgetPerson(kAsker);
        return answer("在贵州");
    };
    world.askAs(kAsker, "阿青", "那条河在哪");
    world.expectGoneAfterwards({kSearched, "那条河在哪"});
}

// ---------- 判定器与执行记录 ----------

TEST(ContinuousAtReplyTest, TheJudgeAndTheRecordSeeEverythingInTheRequest)
{
    ContinuousWorld world;
    AffectOptions affect;
    affect.enabled = true;
    const Live<AffectOptions> recording{affect};
    affect::DecisionStore store(world.bot.directory.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, recording, [] { return std::int64_t(1000); });
    std::string judged;
    affect::JudgePolicy judge([&judged](const std::string &, const std::string &material)
    {
        judged = material;
        return std::string("{}");
    }, "judge-model");
    Message message(world.bot.session, world.bot.chat, world.bot.sender, world.bot.assets, world.bot.commands,
                    world.bot.liveMessage, recording, nullptr, nullptr, &world.observed.service, &recorder, nullptr,
                    &judge, nullptr, nullptr, [&world] { return world.now; }, true);
    message.setConversationIdOf(testConversationIdOf);
    message.setConversationKindOf(onebot::conversationKindOf);
    message.setPersonCards(&world.cards);
    message.setGroupCards(&world.groupCards.cards);
    message.setContinuity(&world.continuity, world.observed.bot, {});
    world.note(kOtherPerson, "爱钓鱼", kHere, OthersMayKnow::Yes);
    ASSERT_TRUE(world.groupCards.cards.write(kGroup, "常聊", "钓鱼").ok);
    world.bot.store.append(kAsker, "user", "我以前说过水库钓鱼要办证", world.now, kHere);
    for (int index = 0; index < 35; ++index)
        world.say(kThird, "栗子", "闲聊" + std::to_string(index));
    world.joinIn(); // 老余的卡片这一轮就写了；下面不再写，但仍在请求里

    InboundMessage at = world.inGroup(kAsker, "阿青", "我以前说过周末水库的事吗");
    at.mentioned_ids = {10086};
    world.observed.service.observe(at);
    message.handleMessage(at);

    EXPECT_TRUE(contains(judged, "闲聊34")) << judged;
    EXPECT_TRUE(contains(judged, "老余: 周末水库有人去吗")) << "尾巴里更早的那条也给判定器看";
    EXPECT_TRUE(contains(judged, "触发句：我以前说过周末水库的事吗")) << judged;
    EXPECT_TRUE(contains(judged, "常聊")) << judged;
    const Lines recorded = runSql(world.bot.directory.path() + "/affect.db", "SELECT recall_json FROM affect_executions;");
    ASSERT_EQ(recorded.size(), 1U);
    const auto before = nlohmann::json::parse(recorded[0]).at("before");
    EXPECT_EQ(before.at("group_cards"), nlohmann::json({kGroup}));
    EXPECT_EQ(before.at("group_messages").size(), 1U) << recorded[0];
    EXPECT_EQ(before.at("conversations").size(), 1U) << recorded[0];
    EXPECT_FALSE(before.contains("origins")) << "来源只给程序判断用";
}

// ---------- 什么时候不走这条路 ----------

// 接了连续上下文但条件不齐：和没接时逐字相同
TEST(ContinuousAtReplyTest, WithoutEverythingInPlaceTheRequestIsTheOldOne)
{
    enum class Missing { Observation, Plan };
    for (const Missing missing : {Missing::Observation, Missing::Plan})
    {
        Lines both;
        for (const bool wired : {false, true})
        {
            ContinuousWorld world({}, wired);
            world.note(kOtherPerson, "爱钓鱼", kHere, OthersMayKnow::Yes);
            world.bot.store.append(kAsker, "user", "我在做相册", world.now, kPrivate);
            if (missing == Missing::Observation)
                world.observed.state.setMonitored(kGroup, false);
            else
            {
                AffectOptions affect;
                affect.enforce = true;
                world.bot.liveAffect.set(affect);
            }
            const ChatRequest request = world.askAndSee(kAsker, "阿青", "水库去不去");
            EXPECT_EQ(request.history.size(), 1U);
            both.push_back(textOf(request));
        }
        EXPECT_EQ(both[0], both[1]);
        EXPECT_TRUE(contains(both[1], "私聊过，最近一次是今天"));
        EXPECT_FALSE(contains(both[1], kFixedPrivateNote));
    }
}

TEST(ContinuousAtReplyTest, WithoutTheSplitTheRequestIsTheOldOne)
{
    Lines both;
    for (const bool wired : {false, true})
    {
        ObservedGroup observed([] { return kNoon; });
        PrivateMessageFixture bot(nullptr, nullptr, nullptr, nullptr, &observed.service, [] { return kNoon; });
        GroupContinuity continuity(observed.store);
        if (wired)
            bot.message.setContinuity(&continuity, observed.bot, {});
        InboundMessage at = groupAt("周末去水库吗");
        at.message_timestamp = kNoon;
        observed.service.observe(at);
        bot.message.handleMessage(at);
        both.push_back(textOf(bot.captured.back()));
    }
    EXPECT_EQ(both[0], both[1]);
}
