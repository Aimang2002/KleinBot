// 一次回复的边界（ConversationScope）：谁在说话、历史取谁的、人格与模型取谁的，三者各填各的，互不串

#include <gtest/gtest.h>

#include "ConversationScopeFixture.h"
#include "MessageFixture.h"

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace
{
using Lines = std::vector<std::string>;

// 夹具里的管理员是 1
constexpr std::uint64_t kManager = 1;
constexpr std::uint64_t kSpeaker = 21;
constexpr std::uint64_t kHistoryOwner = 22;
constexpr std::uint64_t kPersonaOwner = 23;

ConversationScope threePeople()
{
    ConversationScope scope;
    scope.speaker = kSpeaker;
    scope.historyOf = kHistoryOwner;
    scope.personaOf = kPersonaOwner;
    return scope;
}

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

ChatResponse answer(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.content = content;
    response.finish_reason = "stop";
    return response;
}

ChatResponse callTool(const std::string &name)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "tool_calls";
    response.tool_calls = {{"call", name, "{}"}};
    return response;
}

// 回复由用例当场决定的假主模型，同时能看到用的是哪个模型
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
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    Answer answer;
};

// 记下是替谁调用的；只有管理员能用
class AdminOnlyTool final : public Tool
{
public:
    explicit AdminOnlyTool(std::vector<std::uint64_t> &calledFor) : calledFor(calledFor) {}
    std::string name() const override { return "admin_only"; }
    std::string description() const override { return "测试用"; }
    std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
    bool requiresAdmin() const override { return true; }
    ToolResult execute(const std::string &, const ToolContext &context) override
    {
        calledFor.push_back(context.user_id);
        return {"好了", {}, {}};
    }

private:
    std::vector<std::uint64_t> &calledFor;
};

void writeModels(PrivateMessageFixture &fixture, const std::string &names)
{
    std::ofstream(fixture.directory.path() + "/models.json")
        << R"({"Models":[{"ModelName":[)" << names
        << R"(],"api_key":"k","api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
    ASSERT_TRUE(fixture.registry.reload());
}
} // namespace

TEST(ConversationScopeTest, HistoryAndPersonaComeFromTheirOwnPeople)
{
    PrivateMessageFixture fixture;
    for (const std::uint64_t user : {kSpeaker, kHistoryOwner, kPersonaOwner})
    {
        fixture.session.appendMessage(user, "user", "旧话" + std::to_string(user));
        fixture.session.setPersonality(user, "人格" + std::to_string(user));
    }

    fixture.chat.reply(threePeople(), "在吗");

    ASSERT_EQ(fixture.captured.size(), 1U);
    const ChatRequest &request = fixture.captured[0];
    EXPECT_EQ(request.system_prompt.rfind("人格23", 0), 0U);
    ASSERT_EQ(request.history.size(), 2U);
    EXPECT_EQ(request.history[0].content, "旧话22");
    EXPECT_EQ(request.history[1].content, "在吗");
    // 这一轮只记进历史那个人的，另外两个人的不动
    EXPECT_EQ(storedLines(fixture, kHistoryOwner), (Lines{"user：旧话22", "user：在吗", "assistant：回复1"}));
    EXPECT_EQ(storedLines(fixture, kSpeaker), Lines{"user：旧话21"});
    EXPECT_EQ(storedLines(fixture, kPersonaOwner), Lines{"user：旧话23"});
}

TEST(ConversationScopeTest, RollingDigestBelongsToTheHistoryOwner)
{
    PrivateMessageFixture fixture;
    std::vector<std::string> digestInputs;
    fixture.chat.setContextDigestWorker([&](const std::string &, const std::string &input, const std::string &)
    {
        digestInputs.push_back(input);
        return std::string("新摘要");
    });
    // 三个人的历史都刚好超过窗口上限，压缩的只该是历史那个人的
    constexpr std::size_t kSeededMessages = 16;
    std::string filler;
    for (std::size_t count = 0; count < UserSessionService::kContextHighTokens / kSeededMessages; ++count)
        filler += "字";
    for (const std::uint64_t user : {kSpeaker, kHistoryOwner, kPersonaOwner})
        for (std::size_t index = 0; index < kSeededMessages; ++index)
            fixture.session.appendMessage(user, index % 2 == 0 ? "user" : "assistant", std::to_string(user) + filler);
    fixture.session.setContextDigest(kPersonaOwner, "人格那个人的旧摘要");

    fixture.chat.reply(threePeople(), "在吗");

    ASSERT_EQ(digestInputs.size(), 1U);
    EXPECT_TRUE(contains(digestInputs[0], "用户: 22字"));
    EXPECT_FALSE(contains(digestInputs[0], "旧摘要"));
    EXPECT_EQ(fixture.session.getContextDigest(kHistoryOwner), "新摘要");
    EXPECT_EQ(fixture.session.getContextDigest(kPersonaOwner), "人格那个人的旧摘要");
    EXPECT_EQ(fixture.session.getContextDigest(kSpeaker), "");
    ASSERT_EQ(fixture.captured.size(), 1U);
    EXPECT_TRUE(contains(fixture.captured[0].history.front().content, "新摘要"));
}

// 所选模型跟着人格走；它从注册表里删掉时，清空的也是人格那个人的选择，历史那个人的不动
TEST(ConversationScopeTest, ModelAndItsFallbackFollowThePersonaOwner)
{
    PrivateMessageFixture fixture;
    writeModels(fixture, R"("test-model","model-22","model-23")");
    std::vector<std::string> usedModels;
    fixture.dock.registerStandard("Fake", std::make_unique<CustomChatPort>(
        [&](const std::string &modelName, const ChatRequest &)
        {
            usedModels.push_back(modelName);
            return answer("在的");
        }));
    fixture.session.switchModel(kHistoryOwner, "model-22");
    fixture.session.switchModel(kPersonaOwner, "model-23");
    fixture.chat.reply(threePeople(), "在吗");

    writeModels(fixture, R"("test-model")");
    fixture.chat.reply(threePeople(), "还在吗");

    EXPECT_EQ(usedModels, (std::vector<std::string>{"model-23", "test-model"}));
    EXPECT_FALSE(fixture.session.getUserConfig(kPersonaOwner).current_model.has_value());
    EXPECT_EQ(fixture.session.getUserConfig(kHistoryOwner).current_model, "model-22");
}

TEST(ConversationScopeTest, AutomaticRecallSearchesTheSpeaker)
{
    PrivateMessageFixture fixture;
    fixture.session.appendMessage(kSpeaker, "user", "我的猫叫年糕");
    fixture.session.appendMessage(kPersonaOwner, "user", "我的猫叫花生");

    fixture.chat.reply(threePeople(), "我以前说过我的猫叫什么吗");

    ASSERT_EQ(fixture.captured.size(), 1U);
    const std::string &question = fixture.captured[0].history.back().content;
    EXPECT_TRUE(contains(question, "[原始对话/user] 我的猫叫年糕")) << question;
    EXPECT_FALSE(contains(question, "花生")) << question;
}

TEST(ConversationScopeTest, MemoryExtractionIsFiledUnderTheSpeaker)
{
    // 等后台线程的上限：正常远用不到，只防止出错时一直卡住
    constexpr std::chrono::seconds kWaitLimit{10};
    std::mutex mutex;
    std::condition_variable extractionSeen;
    Lines extractionInputs;

    PrivateMessageFixture fixture;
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

    fixture.chat.reply(threePeople(), "我周六去爬山");

    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(extractionSeen.wait_for(lock, kWaitLimit, [&] { return !extractionInputs.empty(); }));
    EXPECT_TRUE(contains(extractionInputs[0], "不要写入记忆：" + std::to_string(kSpeaker) + "\n")) << extractionInputs[0];
}

// 权限看谁在说话：借管理员的历史或人格都不会变成管理员
TEST(ConversationScopeTest, PermissionsAndToolsGoByTheSpeaker)
{
    PrivateMessageFixture fixture;
    std::vector<std::uint64_t> calledFor;
    fixture.tools.registerTool(std::make_unique<AdminOnlyTool>(calledFor));
    fixture.dock.registerStandard("Fake", std::make_unique<CustomChatPort>(
        [](const std::string &, const ChatRequest &request)
        {
            return request.history.back().role == "tool" ? answer("好的") : callTool("admin_only");
        }));

    ConversationScope borrowed = threePeople();
    borrowed.historyOf = kManager;
    borrowed.personaOf = kManager;
    EXPECT_EQ(fixture.chat.reply(borrowed, "试试").text, "权限不足：该操作仅限管理员。");
    EXPECT_TRUE(calledFor.empty());

    ConversationScope managerSpeaks = threePeople();
    managerSpeaks.speaker = kManager;
    EXPECT_EQ(fixture.chat.reply(managerSpeaks, "试试").text, "好的");
    EXPECT_EQ(calledFor, std::vector<std::uint64_t>{kManager});
}
