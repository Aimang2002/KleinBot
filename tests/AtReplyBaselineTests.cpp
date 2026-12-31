// 群里被 @ 后回复：现状基线。
// 会话历史、滚动摘要、召回、长期记忆、人格和模型现在都按“人”存取，不分私聊和群，所以私聊内容会进群。
// 这是已知的问题，之后把群会话和私聊会话分开时会有意改掉；这里先照现状写断言，改的时候才看得清改掉了哪一条。
// 名字以 WhenSplit 结尾的是同一件事在会话拆分打开后的样子（ADR-050，开关默认关），紧跟在对应的现状后面

#include <gtest/gtest.h>

#include "MessageFixture.h"

#include "Command/RemoveContextCommand.h"
#include "Command/ResetChatCommand.h"
#include "Command/ResetContextCommand.h"
#include "Command/SetSoulCommand.h"
#include "Command/SwitchModelCommand.h"

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using Lines = std::vector<std::string>;

// 提问者与甲群沿用 groupAt 里的号码
constexpr std::uint64_t kAsker = 7;
constexpr std::uint64_t kOtherPerson = 8;
constexpr std::uint64_t kGroupA = 8823;
constexpr std::uint64_t kGroupB = 8824;

// 等另一个线程的上限：正常远用不到，只防止出错时一直卡住
constexpr std::chrono::seconds kWaitLimit{10};

InboundMessage atInGroup(std::uint64_t group, std::uint64_t user, const std::string &text)
{
    InboundMessage at = groupAt(text);
    at.group_id = group;
    at.user_id = user;
    return at;
}

// 请求里的对话逐句列出，如“user：在吗”
Lines linesOf(const ChatRequest &request)
{
    Lines lines;
    for (const ChatMessage &message : request.history)
        lines.push_back(message.role + "：" + message.content);
    return lines;
}

// 会话库里这个人的历史，写法同上
Lines storedLines(PrivateMessageFixture &fixture, std::uint64_t user)
{
    Lines lines;
    for (const TimestampedMessage &message : fixture.store.loadAll(user))
        lines.push_back(message.role + "：" + message.content);
    return lines;
}

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

// system 与对话里任何一处出现过这句话
bool mentions(const ChatRequest &request, const std::string &words)
{
    if (contains(request.system_prompt, words))
        return true;
    for (const ChatMessage &message : request.history)
        if (contains(message.content, words))
            return true;
    return false;
}

ChatResponse answer(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.content = content;
    response.finish_reason = "stop";
    return response;
}

// 回复由用例当场决定的假主模型；夹具自带的那个看不到模型名，也不能在多个线程里用
class CustomChatPort final : public LLMPort
{
public:
    using Answer = std::function<ChatResponse(const std::string &modelName, const ChatRequest &request)>;

    explicit CustomChatPort(Answer answer) : answer(std::move(answer)) {}
    ChatResponse request_chat(const ChatModel &, const std::string &modelName, const ChatRequest &request) override
    {
        return answer(modelName, request);
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override
    {
        return {};
    }

private:
    Answer answer;
};
} // namespace

// ---------- 会话历史 ----------

// 为什么要钉住：私聊内容就是从这里进群的（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, AtRequestCarriesAskersPrivateHistory)
{
    PrivateMessageFixture fixture;
    fixture.script = {"薄荷好养", "两天一次", "在的"};
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));
    fixture.message.handleMessage(privateText(kAsker, "多久浇一次水"));

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "在吗"));

    ASSERT_EQ(fixture.captured.size(), 3U);
    EXPECT_EQ(linesOf(fixture.captured[2]),
              (Lines{"user：我在阳台养了薄荷", "assistant：薄荷好养", "user：多久浇一次水",
                     "assistant：两天一次", "user：在吗"}));
}

TEST(AtReplyBaselineTest, AtRequestLeavesPrivateHistoryOutWhenSplit)
{
    SplitMessageFixture fixture;
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));
    fixture.message.handleMessage(privateText(kAsker, "多久浇一次水"));

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "在吗"));

    ASSERT_EQ(fixture.captured.size(), 3U);
    ASSERT_EQ(fixture.captured[2].history.size(), 1U) << "只有当前这一句";
    EXPECT_EQ(fixture.captured[2].history[0].role, "user");
    EXPECT_EQ(fixture.captured[2].history[0].content.rfind("在吗", 0), 0U);
    EXPECT_FALSE(mentions(fixture.captured[2], "薄荷"));
    EXPECT_FALSE(mentions(fixture.captured[2], "浇一次水"));
}

// 为什么要钉住：群里的一轮记进了个人会话，私聊时她会接着群里的话说（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, AtTurnIsWrittenToAskersPersonalHistory)
{
    PrivateMessageFixture fixture;
    fixture.script = {"周六下午", "记得带伞"};
    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "什么时候去爬山"));
    EXPECT_EQ(storedLines(fixture, kAsker), (Lines{"user：什么时候去爬山", "assistant：周六下午"}));

    fixture.message.handleMessage(privateText(kAsker, "要带什么"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_EQ(linesOf(fixture.captured[1]),
              (Lines{"user：什么时候去爬山", "assistant：周六下午", "user：要带什么"}));
}

TEST(AtReplyBaselineTest, AtTurnStaysOutOfPersonalHistoryWhenSplit)
{
    SplitMessageFixture fixture;
    fixture.script = {"周六下午", "记得带伞"};
    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "什么时候去爬山"));
    EXPECT_EQ(storedLines(fixture, kAsker), Lines{});
    EXPECT_TRUE(fixture.session.getUserConfig(kAsker).user_chatHistory.empty());

    fixture.message.handleMessage(privateText(kAsker, "要带什么"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_EQ(linesOf(fixture.captured[1]), Lines{"user：要带什么"});
}

// 为什么要钉住：一个群里说的话会跟着人进另一个群（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, AtTurnInOneGroupShowsUpInAnotherGroup)
{
    PrivateMessageFixture fixture;
    fixture.script = {"周六下午", "在的"};
    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "什么时候去爬山"));
    fixture.message.handleMessage(atInGroup(kGroupB, kAsker, "在吗"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_EQ(linesOf(fixture.captured[1]),
              (Lines{"user：什么时候去爬山", "assistant：周六下午", "user：在吗"}));
}

TEST(AtReplyBaselineTest, TwoGroupsDoNotMixWhenSplit)
{
    ObservedGroup observed;
    observed.state.setMonitored(kGroupB, true);
    SplitMessageFixture fixture(&observed.service);
    fixture.script = {"周六下午", "在的"};
    const InboundMessage inA = atInGroup(kGroupA, kAsker, "什么时候去爬山");
    observed.service.observe(inA);
    fixture.message.handleMessage(inA);
    const InboundMessage inB = atInGroup(kGroupB, kAsker, "在吗");
    observed.service.observe(inB);
    fixture.message.handleMessage(inB);

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_EQ(fixture.captured[1].history.size(), 1U);
    EXPECT_FALSE(mentions(fixture.captured[1], "爬山"));
    EXPECT_FALSE(mentions(fixture.captured[1], "周六下午"));
}

// 为什么要钉住：个人历史不串给别人，这一条改完也要保持。同群的人能看到的只有群背景，
// 它附在当前这句话后面，不是会话历史
TEST(AtReplyBaselineTest, OtherPersonInSameGroupSeesOnlyGroupBackground)
{
    ObservedGroup observed;
    PrivateMessageFixture fixture(nullptr, nullptr, nullptr, nullptr, &observed.service);
    fixture.script = {"薄荷好养", "周六下午", "带上水"};
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));

    // 与组合根同样的顺序：先进群缓冲，再处理
    const InboundMessage askerAt = atInGroup(kGroupA, kAsker, "什么时候去爬山");
    observed.service.observe(askerAt);
    fixture.message.handleMessage(askerAt);
    const InboundMessage otherAt = atInGroup(kGroupA, kOtherPerson, "爬山要带什么");
    observed.service.observe(otherAt);
    fixture.message.handleMessage(otherAt);

    ASSERT_EQ(fixture.captured.size(), 3U);
    const ChatRequest &request = fixture.captured[2];
    EXPECT_FALSE(mentions(request, "我在阳台养了薄荷"));
    EXPECT_FALSE(mentions(request, "薄荷好养"));

    ASSERT_EQ(request.history.size(), 1U) << "前一个人的那一轮不在会话历史里";
    const std::string &onlyMessage = request.history[0].content;
    const std::size_t backgroundAt = onlyMessage.find("[系统注] 这是群聊。");
    ASSERT_NE(backgroundAt, std::string::npos) << onlyMessage;
    EXPECT_EQ(onlyMessage.substr(0, backgroundAt), "爬山要带什么\n");
    const std::string background = onlyMessage.substr(backgroundAt);
    EXPECT_TRUE(contains(background, "什么时候去爬山")) << background;
    EXPECT_TRUE(contains(background, "周六下午")) << background;

    EXPECT_EQ(storedLines(fixture, kOtherPerson), (Lines{"user：爬山要带什么", "assistant：带上水"}));
}

TEST(AtReplyBaselineTest, OtherPersonStillSeesOnlyGroupBackgroundWhenSplit)
{
    ObservedGroup observed;
    SplitMessageFixture fixture(&observed.service);
    fixture.script = {"薄荷好养", "周六下午", "带上水"};
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));
    InboundMessage askerAt = atInGroup(kGroupA, kAsker, "什么时候去爬山");
    observed.service.observe(askerAt);
    fixture.message.handleMessage(askerAt);
    InboundMessage otherAt = atInGroup(kGroupA, kOtherPerson, "爬山要带什么");
    otherAt.message_id = 2;
    observed.service.observe(otherAt);
    fixture.message.handleMessage(otherAt);

    ASSERT_EQ(fixture.captured.size(), 3U);
    EXPECT_FALSE(mentions(fixture.captured[2], "薄荷"));
    EXPECT_TRUE(mentions(fixture.captured[2], "什么时候去爬山"));
    EXPECT_TRUE(mentions(fixture.captured[2], "周六下午"));
    EXPECT_EQ(storedLines(fixture, kOtherPerson), Lines{});
}

// ---------- 滚动摘要与召回 ----------

// 为什么要钉住：私聊太长被压成摘要后，摘要同样会带进群（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, AtRequestCarriesAskersPersonalDigest)
{
    const std::string digest = "摘要：他在阳台养了薄荷";
    // 预置的历史合起来刚超过窗口上限，下一次请求就要压缩
    constexpr std::size_t kSeededMessages = 16;
    std::string filler;
    for (std::size_t count = 0; count < UserSessionService::kContextHighTokens / kSeededMessages; ++count)
        filler += "字";

    PrivateMessageFixture fixture;
    Lines digestInputs;
    fixture.chat.setContextDigestWorker([&](const std::string &, const std::string &input, const std::string &)
    {
        digestInputs.push_back(input);
        return digest;
    });
    for (std::size_t index = 0; index < kSeededMessages; ++index)
        fixture.session.appendMessage(kAsker, index % 2 == 0 ? "user" : "assistant",
                                      "私聊第" + std::to_string(index + 1) + "句" + filler);

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "在吗"));
    ASSERT_EQ(digestInputs.size(), 1U);
    EXPECT_TRUE(contains(digestInputs[0], "用户: 私聊第1句")) << "被压缩的是他的私聊原文";
    EXPECT_EQ(fixture.session.getContextDigest(kAsker), digest);

    fixture.message.handleMessage(privateText(kAsker, "还在吗"));
    fixture.message.handleMessage(atInGroup(kGroupA, kOtherPerson, "你好"));

    ASSERT_EQ(fixture.captured.size(), 3U);
    EXPECT_TRUE(mentions(fixture.captured[0], digest)) << "群里 @ 的这一轮";
    EXPECT_TRUE(mentions(fixture.captured[1], digest)) << "群里压出来的摘要，私聊接着用";
    EXPECT_FALSE(mentions(fixture.captured[2], digest)) << "别人的请求里没有";
    EXPECT_EQ(fixture.session.getContextDigest(kOtherPerson), "");
}

TEST(AtReplyBaselineTest, AtRequestLeavesPersonalDigestOutWhenSplit)
{
    SplitMessageFixture fixture;
    fixture.session.setContextDigest(kAsker, "摘要：他在阳台养了薄荷");

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "在吗"));
    fixture.message.handleMessage(privateText(kAsker, "还在吗"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_FALSE(mentions(fixture.captured[0], "薄荷"));
    EXPECT_TRUE(mentions(fixture.captured[1], "薄荷")) << "私聊照旧";
    EXPECT_EQ(fixture.session.getContextDigest(kAsker), "摘要：他在阳台养了薄荷") << "群里不改它";
}

// 为什么要钉住：就算会话历史分开了，召回仍会把私聊原话带进群（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, AtRequestRecallsAskersPrivateWords)
{
    PrivateMessageFixture fixture;
    fixture.message.handleMessage(privateText(kAsker, "我的猫叫年糕"));
    // 轻重置后原话只留在库里，请求里再出现就只能是召回带来的
    fixture.session.resetChat(kAsker);

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "我以前说过我的猫叫什么吗"));
    fixture.message.handleMessage(atInGroup(kGroupA, kOtherPerson, "我以前说过我的猫叫什么吗"));

    ASSERT_EQ(fixture.captured.size(), 3U);
    ASSERT_EQ(fixture.captured[1].history.size(), 1U);
    const std::string &askerMessage = fixture.captured[1].history[0].content;
    EXPECT_TRUE(contains(askerMessage, "retrieved_memory")) << askerMessage;
    EXPECT_TRUE(contains(askerMessage, "[原始对话/user] 我的猫叫年糕")) << askerMessage;
    EXPECT_FALSE(mentions(fixture.captured[2], "年糕")) << "召回按提问者查，别人问不出来";
}

TEST(AtReplyBaselineTest, AutomaticRecallLeavesPrivateWordsOutWhenSplit)
{
    SplitMessageFixture fixture;
    fixture.message.handleMessage(privateText(kAsker, "我的猫叫年糕"));

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "我以前说过我的猫叫什么吗"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_FALSE(mentions(fixture.captured[1], "年糕"));
    EXPECT_FALSE(mentions(fixture.captured[1], "retrieved_memory"));
}

// ---------- 长期记忆 ----------

// 为什么要钉住：群里说的话会变成这个人的长期记忆，以后私聊和别的群都会用到（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, AtTurnIsSentToAskersMemoryExtraction)
{
    std::mutex mutex;
    std::condition_variable extractionSeen;
    Lines extractionInputs;

    PrivateMessageFixture fixture;
    // 提取在后台线程里请求同一个假模型，靠 system 区分
    fixture.dock.registerStandard("Fake", std::make_unique<CustomChatPort>(
        [&](const std::string &, const ChatRequest &request)
        {
            if (!contains(request.system_prompt, "你是长期记忆提取器"))
                return answer("山顶见");
            std::lock_guard<std::mutex> lock(mutex);
            extractionInputs.push_back(request.history.back().content);
            extractionSeen.notify_all();
            return answer(R"({"memories":[]})");
        }));
    MemoryOptions memory = *fixture.liveMemory.get();
    memory.enabled = true;
    memory.batchTurns = 1; // 一轮就提取，不等攒批
    fixture.liveMemory.set(memory);

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "我周六去爬山"));

    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(extractionSeen.wait_for(lock, kWaitLimit, [&] { return !extractionInputs.empty(); }));
    const std::string &input = extractionInputs[0];
    EXPECT_TRUE(contains(input, "不要写入记忆：" + std::to_string(kAsker) + "\n")) << input;
    EXPECT_TRUE(contains(input, "我周六去爬山")) << input;
    EXPECT_TRUE(contains(input, "山顶见")) << input;
}

TEST(AtReplyBaselineTest, AtTurnIsStillSentToAskersMemoryExtractionWhenSplit)
{
    std::mutex mutex;
    std::condition_variable extractionSeen;
    Lines extractionInputs;

    SplitMessageFixture fixture;
    fixture.dock.registerStandard("Fake", std::make_unique<CustomChatPort>(
        [&](const std::string &, const ChatRequest &request)
        {
            if (!contains(request.system_prompt, "你是长期记忆提取器"))
                return answer("山顶见");
            std::lock_guard<std::mutex> lock(mutex);
            extractionInputs.push_back(request.history.back().content);
            extractionSeen.notify_all();
            return answer(R"({"memories":[]})");
        }));
    MemoryOptions memory = *fixture.liveMemory.get();
    memory.enabled = true;
    memory.batchTurns = 1; // 一轮就提取，不等攒批
    fixture.liveMemory.set(memory);

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "我周六去爬山"));

    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(extractionSeen.wait_for(lock, kWaitLimit, [&] { return !extractionInputs.empty(); }));
    EXPECT_TRUE(contains(extractionInputs[0], "不要写入记忆：" + std::to_string(kAsker) + "\n")) << extractionInputs[0];
    EXPECT_TRUE(contains(extractionInputs[0], "我周六去爬山")) << extractionInputs[0];
    EXPECT_TRUE(contains(extractionInputs[0], "山顶见")) << extractionInputs[0];
}

// ---------- 人格与模型 ----------

// 为什么要钉住：同一个群里，谁 @ 她，她就用谁设的人格（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, AtReplyUsesAskersPersona)
{
    PrivateMessageFixture fixture;
    fixture.commands.registryCommand(std::make_unique<SetSoulCommand>(fixture.session));
    fixture.message.handleMessage(privateText(kAsker, "#设置人格:你是爱讲冷笑话的船长"));
    ASSERT_EQ(fixture.sender.texts, Lines{"人格更新成功。"});

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "在吗"));
    fixture.message.handleMessage(atInGroup(kGroupA, kOtherPerson, "在吗"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_EQ(fixture.captured[0].system_prompt.find("你是爱讲冷笑话的船长"), 0U);
    EXPECT_FALSE(mentions(fixture.captured[1], "你是爱讲冷笑话的船长"));
}

TEST(AtReplyBaselineTest, EveryoneInAGroupGetsTheManagersPersonaWhenSplit)
{
    MessageOptions options = PrivateMessageFixture::messageOptions();
    options.bot.managerId = 1;
    SplitMessageFixture fixture(nullptr, {}, options);
    fixture.session.setPersonality(kAsker, "你是爱讲冷笑话的船长");
    fixture.session.setPersonality(1, "你是小满");

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "在吗"));
    fixture.message.handleMessage(atInGroup(kGroupA, kOtherPerson, "在吗"));
    fixture.message.handleMessage(privateText(kAsker, "在吗"));

    ASSERT_EQ(fixture.captured.size(), 3U);
    EXPECT_EQ(fixture.captured[0].system_prompt.rfind("你是小满", 0), 0U);
    EXPECT_EQ(fixture.captured[1].system_prompt.rfind("你是小满", 0), 0U);
    EXPECT_EQ(fixture.captured[2].system_prompt.rfind("你是爱讲冷笑话的船长", 0), 0U) << "私聊照旧";
}

// 为什么要钉住：同一个群里，谁 @ 她，她就用谁选的模型（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, AtReplyUsesAskersChosenModel)
{
    PrivateMessageFixture fixture;
    std::ofstream(fixture.directory.path() + "/models.json")
        << R"({"Models":[{"ModelName":["test-model","chosen-model"],"api_key":"k",)"
           R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
    ASSERT_TRUE(fixture.registry.reload());
    Lines usedModels;
    fixture.dock.registerStandard("Fake", std::make_unique<CustomChatPort>(
        [&](const std::string &modelName, const ChatRequest &)
        {
            usedModels.push_back(modelName);
            return answer("在的");
        }));
    fixture.commands.registryCommand(std::make_unique<SwitchModelCommand>(fixture.session, fixture.registry));
    fixture.message.handleMessage(privateText(kAsker, "#切换模型:chosen-model"));
    ASSERT_EQ(fixture.sender.texts, Lines{"模型切换成功。"});

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "在吗"));
    fixture.message.handleMessage(atInGroup(kGroupA, kOtherPerson, "在吗"));

    EXPECT_EQ(usedModels, (Lines{"chosen-model", "test-model"}));
}

TEST(AtReplyBaselineTest, EveryoneInAGroupGetsTheManagersModelWhenSplit)
{
    MessageOptions options = PrivateMessageFixture::messageOptions();
    options.bot.managerId = 1;
    SplitMessageFixture fixture(nullptr, {}, options);
    std::ofstream(fixture.directory.path() + "/models.json")
        << R"({"Models":[{"ModelName":["test-model","asker-model","manager-model"],"api_key":"k",)"
           R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
    ASSERT_TRUE(fixture.registry.reload());
    Lines usedModels;
    fixture.dock.registerStandard("Fake", std::make_unique<CustomChatPort>(
        [&](const std::string &modelName, const ChatRequest &)
        {
            usedModels.push_back(modelName);
            return answer("在的");
        }));
    fixture.session.switchModel(kAsker, "asker-model");
    fixture.session.switchModel(1, "manager-model");

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "在吗"));
    fixture.message.handleMessage(atInGroup(kGroupA, kOtherPerson, "在吗"));
    fixture.message.handleMessage(privateText(kAsker, "在吗"));

    EXPECT_EQ(usedModels, (Lines{"manager-model", "manager-model", "asker-model"}));
}

// ---------- 并发 ----------

// 为什么要钉住：两人同时 @ 时，Message 与 ChatService 不让后一个等前一个；会话改成按群存之后，
// 这样并行会同时读写同一份历史（现状基线，之后可能有意改掉）。
// 消息按谁分线程排队写在 main.cpp 里，这条用例管不到
TEST(AtReplyBaselineTest, TwoPeopleInSameGroupAreAnsweredInParallel)
{
    std::mutex mutex;
    std::condition_variable changed;
    int requestsStarted = 0;
    int requestsThatMetTheOther = 0;
    bool askerFinished = false;

    PrivateMessageFixture fixture;
    fixture.dock.registerStandard("Fake", std::make_unique<CustomChatPort>(
        [&](const std::string &, const ChatRequest &request)
        {
            std::unique_lock<std::mutex> lock(mutex);
            ++requestsStarted;
            changed.notify_all();
            // 排队处理时，先到的这个等不到另一个
            if (changed.wait_for(lock, kWaitLimit, [&] { return requestsStarted == 2; }))
                ++requestsThatMetTheOther;
            // 夹具的出口不能两个线程同时用，让提问者先发完
            if (request.history.back().content == "第二个人问")
                changed.wait_for(lock, kWaitLimit, [&] { return askerFinished; });
            return answer("在的");
        }));

    std::thread asker([&]
    {
        fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "第一个人问"));
        std::lock_guard<std::mutex> lock(mutex);
        askerFinished = true;
        changed.notify_all();
    });
    std::thread other([&] { fixture.message.handleMessage(atInGroup(kGroupA, kOtherPerson, "第二个人问")); });
    asker.join();
    other.join();

    EXPECT_EQ(requestsThatMetTheOther, 2);
    EXPECT_EQ(fixture.sender.texts, (Lines{"在的", "在的"}));
}

// 拆分后没有共用的历史可抢，照旧并行
TEST(AtReplyBaselineTest, TwoPeopleInSameGroupAreStillAnsweredInParallelWhenSplit)
{
    std::mutex mutex;
    std::condition_variable changed;
    int requestsStarted = 0;
    int requestsThatMetTheOther = 0;
    bool askerFinished = false;

    SplitMessageFixture fixture;
    fixture.dock.registerStandard("Fake", std::make_unique<CustomChatPort>(
        [&](const std::string &, const ChatRequest &request)
        {
            std::unique_lock<std::mutex> lock(mutex);
            ++requestsStarted;
            changed.notify_all();
            if (changed.wait_for(lock, kWaitLimit, [&] { return requestsStarted == 2; }))
                ++requestsThatMetTheOther;
            // 夹具的出口不能两个线程同时用，让提问者先发完
            if (contains(request.history.back().content, "第二个人问"))
                changed.wait_for(lock, kWaitLimit, [&] { return askerFinished; });
            return answer("在的");
        }));

    std::thread asker([&]
    {
        fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "第一个人问"));
        std::lock_guard<std::mutex> lock(mutex);
        askerFinished = true;
        changed.notify_all();
    });
    std::thread other([&] { fixture.message.handleMessage(atInGroup(kGroupA, kOtherPerson, "第二个人问")); });
    asker.join();
    other.join();

    EXPECT_EQ(requestsThatMetTheOther, 2);
    EXPECT_EQ(fixture.sender.texts, (Lines{"在的", "在的"}));
}

// ---------- 命令的范围 ----------

// 为什么要钉住：在群里重置，清掉的是自己的私聊上下文（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, ResetChatInGroupClearsSendersPrivateContext)
{
    PrivateMessageFixture fixture;
    fixture.commands.registryCommand(std::make_unique<ResetChatCommand>(fixture.session));
    fixture.script = {"薄荷好养", "你好", "在的", "也在"};
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));
    fixture.message.handleMessage(privateText(kOtherPerson, "你好呀"));

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "#重置对话"));
    EXPECT_EQ(fixture.sender.texts.back(), "对话重置成功。");
    fixture.message.handleMessage(privateText(kAsker, "在吗"));
    fixture.message.handleMessage(privateText(kOtherPerson, "在吗"));

    ASSERT_EQ(fixture.captured.size(), 4U);
    EXPECT_EQ(linesOf(fixture.captured[2]), Lines{"user：在吗"});
    EXPECT_EQ(linesOf(fixture.captured[3]), (Lines{"user：你好呀", "assistant：你好", "user：在吗"}))
        << "别人的会话不动";
    EXPECT_EQ(storedLines(fixture, kAsker),
              (Lines{"user：我在阳台养了薄荷", "assistant：薄荷好养", "user：在吗", "assistant：在的"}))
        << "轻重置不删库里的原话";
}

TEST(AtReplyBaselineTest, ResetChatInGroupDoesNothingWhenSplit)
{
    SplitMessageFixture fixture;
    fixture.commands.registryCommand(std::make_unique<ResetChatCommand>(fixture.session));
    fixture.script = {"薄荷好养", "在的"};
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "#重置对话"));
    EXPECT_TRUE(contains(fixture.sender.texts.back(), "在群里不执行")) << fixture.sender.texts.back();
    fixture.message.handleMessage(privateText(kAsker, "在吗"));

    ASSERT_EQ(fixture.captured.size(), 2U) << "命令不请求模型";
    EXPECT_EQ(linesOf(fixture.captured[1]), (Lines{"user：我在阳台养了薄荷", "assistant：薄荷好养", "user：在吗"}));
    fixture.message.handleMessage(privateText(kAsker, "#重置对话"));
    EXPECT_EQ(fixture.sender.texts.back(), "对话重置成功。") << "私聊里照旧";
}

// 为什么要钉住：在群里彻底重置，会把自己的私聊原话和长期记忆一起删掉，找不回来（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, ResetContextInGroupDeletesSendersHistoryAndMemory)
{
    PrivateMessageFixture fixture;
    fixture.session.setMemoryService(&fixture.memory);
    fixture.commands.registryCommand(std::make_unique<ResetContextCommand>(fixture.session));
    fixture.script = {"薄荷好养", "你好"};
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));
    fixture.message.handleMessage(privateText(kOtherPerson, "你好呀"));
    for (const std::uint64_t user : {kAsker, kOtherPerson})
        ASSERT_TRUE(fixture.memory.setCardSlot(user, "card.call_name", "阿星", "称呼：阿星", 0));

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "#重置上下文"));

    EXPECT_EQ(fixture.sender.texts.back(), "上下文已彻底重置，对话、长期记忆与图片资源全部删除。");
    EXPECT_TRUE(storedLines(fixture, kAsker).empty());
    EXPECT_TRUE(fixture.memory.cardSlots(kAsker).value().empty());
    EXPECT_EQ(storedLines(fixture, kOtherPerson), (Lines{"user：你好呀", "assistant：你好"})) << "别人的不动";
    EXPECT_EQ(fixture.memory.cardSlots(kOtherPerson).value().size(), 1U) << "别人的不动";
}

TEST(AtReplyBaselineTest, ResetContextInGroupDeletesNothingWhenSplit)
{
    SplitMessageFixture fixture;
    fixture.session.setMemoryService(&fixture.memory);
    fixture.commands.registryCommand(std::make_unique<ResetContextCommand>(fixture.session));
    fixture.script = {"薄荷好养"};
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));
    ASSERT_TRUE(fixture.memory.setCardSlot(kAsker, "card.call_name", "阿星", "称呼：阿星", 0));

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "#重置上下文"));

    EXPECT_TRUE(contains(fixture.sender.texts.back(), "在群里不执行")) << fixture.sender.texts.back();
    EXPECT_EQ(storedLines(fixture, kAsker), (Lines{"user：我在阳台养了薄荷", "assistant：薄荷好养"}));
    EXPECT_EQ(fixture.memory.cardSlots(kAsker).value().size(), 1U);
}

// 为什么要钉住：删的是这个人最近的一轮，不管在哪说的；在群里发，删掉的可能是私聊（现状基线，之后会有意改掉）
TEST(AtReplyBaselineTest, UndoInGroupRemovesSendersLatestTurnEvenIfPrivate)
{
    PrivateMessageFixture fixture;
    fixture.commands.registryCommand(std::make_unique<RemoveContextCommand>(fixture.session));
    fixture.script = {"周六下午", "薄荷好养"};
    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "什么时候去爬山"));
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));

    fixture.message.handleMessage(atInGroup(kGroupA, kAsker, "#删除上条对话"));

    EXPECT_EQ(fixture.sender.texts.back(), "上条对话已被删除！");
    EXPECT_EQ(storedLines(fixture, kAsker), (Lines{"user：什么时候去爬山", "assistant：周六下午"}));
}

TEST(AtReplyBaselineTest, UndoInGroupRemovesNothingWhenSplit)
{
    SplitMessageFixture fixture;
    fixture.commands.registryCommand(std::make_unique<RemoveContextCommand>(fixture.session));
    fixture.script = {"薄荷好养"};
    fixture.message.handleMessage(privateText(kAsker, "我在阳台养了薄荷"));

    for (const char *command : {"#删除上条对话", "#undo", "#rewind"})
    {
        fixture.message.handleMessage(atInGroup(kGroupA, kAsker, command));
        EXPECT_TRUE(contains(fixture.sender.texts.back(), "在群里不执行")) << command;
    }

    EXPECT_EQ(storedLines(fixture, kAsker), (Lines{"user：我在阳台养了薄荷", "assistant：薄荷好养"}));
}
