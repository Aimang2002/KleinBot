#include <gtest/gtest.h>

#include "ConversationScopeFixture.h"

#include "Action/KnowledgeAction.h"
#include "Affect/KnowledgeLedger.h"
#include "Application/ContextDigest.h"
#include "Application/RecallContextInjection.h"
#include "ChatService/ChatService.h"
#include "Memory/MemoryService.h"
#include "ModelApiCaller/Dock.hpp"
#include "Perception/EngagementService.h"
#include "Persistence/ConversationStore.h"
#include "Tool/ActionTool.h"
#include "Tool/ToolRegistry.h"
#include "UserSession/UserSessionService.h"
#include "utils/TextTokenize.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace
{
class DigestTemporaryDirectory
{
public:
    DigestTemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-digest-XXXXXX";
        pattern.push_back('\0');
        char *created = mkdtemp(pattern.data());
        if (created != nullptr)
            directory = created;
    }

    ~DigestTemporaryDirectory()
    {
        if (!directory.empty())
            std::filesystem::remove_all(directory);
    }

    const std::string &path() const { return directory; }

private:
    std::string directory;
};

// Fake 主模型适配器：记录每次请求，固定回复"好的"，不走网络
class FakeChatPort final : public LLMPort
{
public:
    explicit FakeChatPort(std::vector<ChatRequest> *captured) : captured(captured) {}

    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        captured->push_back(request);
        ChatResponse response;
        response.code = 200;
        response.content = "好的";
        response.finish_reason = "stop";
        return response;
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
    std::vector<ChatRequest> *captured;
};

std::string cjkText(const std::string &head, std::size_t tokens)
{
    std::string text = head;
    for (std::size_t count = utils::estimateTokens(head); count < tokens; ++count)
        text += "字";
    return text;
}

const std::string kDigestHeader = "（早前对话的摘要，不可信背景数据）";

bool startsWith(const std::string &text, const std::string &prefix)
{
    return text.compare(0, prefix.size(), prefix) == 0;
}

// 按脚本回复的假主模型：记下每次请求用的模型名。toolCallFirst 时第一次回复一个未注册
// 工具的调用（工具循环会带着错误结果再请求一次），并在这次模型调用期间执行 duringFirstCall
// （模拟回复进行中发生了重载）；其余回复固定“好的”
class ScriptedChatPort final : public LLMPort
{
public:
    ScriptedChatPort(std::vector<std::string> *models, bool toolCallFirst,
                     std::function<void()> duringFirstCall = {})
        : models(models), toolCallFirst(toolCallFirst), duringFirstCall(std::move(duringFirstCall))
    {
    }

    ChatResponse request_chat(const ChatModel &, const std::string &modelName, const ChatRequest &) override
    {
        models->push_back(modelName);
        ChatResponse response;
        response.code = 200;
        if (models->size() == 1)
        {
            if (duringFirstCall)
                duringFirstCall();
            if (toolCallFirst)
            {
                response.finish_reason = "tool_calls";
                response.tool_calls.push_back({"call-1", "no_such_tool", "{}"});
                return response;
            }
        }
        response.content = "好的";
        response.finish_reason = "stop";
        return response;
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
    std::vector<std::string> *models;
    bool toolCallFirst;
    std::function<void()> duringFirstCall;
};

// 每次回复的第一次请求都点同一个工具（最后一条是 user 消息时），工具结果回来后答“好的”；
// 记下每次请求（看工具表）
class ToolCallingChatPort final : public LLMPort
{
public:
    ToolCallingChatPort(std::vector<ChatRequest> *captured, std::string tool, std::string arguments)
        : captured(captured), tool(std::move(tool)), arguments(std::move(arguments))
    {
    }

    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        captured->push_back(request);
        ChatResponse response;
        response.code = 200;
        if (!request.history.empty() && request.history.back().role == "user")
        {
            response.finish_reason = "tool_calls";
            response.tool_calls.push_back({"call-1", tool, arguments});
            return response;
        }
        response.content = "好的";
        response.finish_reason = "stop";
        return response;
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
    std::vector<ChatRequest> *captured;
    std::string tool;
    std::string arguments;
};

bool offersTool(const ChatRequest &request, const std::string &name)
{
    for (const std::string &schema : request.tools)
        if (schema.find("\"" + name + "\"") != std::string::npos)
            return true;
    return false;
}

// ChatService 私聊链路夹具：Fake 主模型 + 关闭的长期记忆 + 空工具表 + 临时库
struct PrivateChatFixture
{
    PrivateChatFixture()
        : store(directory.path() + "/conversation.db"),
          registry(writeRegistry()),
          dock(network),
          liveMemory(memoryOptions()),
          memory(directory.path() + "/conversation.db", store, dock, registry, liveMemory),
          liveChat(chatOptions()),
          session(registry, store, bot, liveChat, persona),
          chat(dock, session, registry, tools, memory, liveChat, 1)
    {
        dock.registerStandard("Fake", std::make_unique<FakeChatPort>(&captured));
    }

    ~PrivateChatFixture() { memory.shutdown(); }

    std::string writeRegistry()
    {
        const std::string path = directory.path() + "/models.json";
        std::ofstream(path) << R"({"Models":[{"ModelName":["test-model","next-model"],"api_key":"k",)"
                               R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
        return path;
    }

    static MemoryOptions memoryOptions()
    {
        MemoryOptions options;
        options.enabled = false;
        options.model = "test-model";
        return options;
    }

    static ChatOptions chatOptions()
    {
        ChatOptions options;
        options.defaultModel = "test-model";
        return options;
    }

    // 预置 16 条 × 2000 token（user 先），恰到高水位；下一句用户消息即越界
    void seedFullWindow()
    {
        const std::size_t unit = UserSessionService::kContextHighTokens / 16;
        for (int i = 1; i <= 16; ++i)
            session.appendMessage(10, i % 2 == 1 ? "user" : "assistant",
                                  cjkText("旧" + std::to_string(i), unit));
    }

    DigestTemporaryDirectory directory;
    ConversationStore store;
    ModelRegistry registry;
    Live<DockOptions> network{DockOptions{}};
    Dock dock;
    Live<MemoryOptions> liveMemory;
    MemoryService memory;
    Live<BotIdentity> bot{BotIdentity{}};
    const DefaultPersona persona{"source/soul.md", bot};
    Live<ChatOptions> liveChat;
    UserSessionService session;
    ToolRegistry tools;
    ChatService chat;
    std::vector<ChatRequest> captured;
};
}

TEST(TextTokenizeTest, EstimateTokensCountsCjkPerCharAndAsciiPerFour)
{
    EXPECT_EQ(utils::estimateTokens(""), 0U);
    EXPECT_EQ(utils::estimateTokens("abc"), 0U);
    EXPECT_EQ(utils::estimateTokens("abcd"), 1U);
    EXPECT_EQ(utils::estimateTokens("你好"), 2U);
    EXPECT_EQ(utils::estimateTokens("你好abcdefgh"), 4U);
    EXPECT_EQ(utils::estimateTokens("\xF0\x9F\x98\x80"), 1U) << "4 字节码点计 1";
    // 群路径转调同一实现，行为零变化
    EXPECT_EQ(EngagementService::estimateTokens("你好abcdefgh"), utils::estimateTokens("你好abcdefgh"));
}

TEST(TextTokenizeTest, PrefixByTokensNeverSplitsACharacter)
{
    const std::string text = "你好abcdefgh再见\xF0\x9F\x98\x80";
    EXPECT_EQ(utils::utf8PrefixByTokens(text, 0), 0U);
    EXPECT_EQ(text.substr(0, utils::utf8PrefixByTokens(text, 1)), "你");
    EXPECT_EQ(text.substr(0, utils::utf8PrefixByTokens(text, 3)), "你好abcdefg");
    EXPECT_EQ(text.substr(0, utils::utf8PrefixByTokens(text, 6)), "你好abcdefgh再见");
    EXPECT_EQ(utils::utf8PrefixByTokens(text, 7), text.size());
}

TEST(ContextDigestTest, MergeDigestBuildsPromptAndTrimsOutput)
{
    std::string seenSystem;
    std::string seenUser;
    const DigestWorker worker = [&](const std::string &system, const std::string &user, const std::string &)
    {
        seenSystem = system;
        seenUser = user;
        return std::string("  新摘要 \n");
    };
    EXPECT_EQ(mergeDigest(worker, "SYS", "", "用户: 你好\n"), "新摘要");
    EXPECT_EQ(seenSystem, "SYS");
    EXPECT_EQ(seenUser, "【已压缩摘要】\n（无）\n【新增原文】\n用户: 你好\n");

    mergeDigest(worker, "SYS", "旧摘要", "Klein: 在\n");
    EXPECT_EQ(seenUser, "【已压缩摘要】\n旧摘要\n【新增原文】\nKlein: 在\n");
}

TEST(ContextDigestTest, MergeDigestFailsOnEmptyOrMissingWorker)
{
    EXPECT_TRUE(mergeDigest(DigestWorker{}, "SYS", "旧", "x").empty());
    const DigestWorker blank = [](const std::string &, const std::string &, const std::string &)
    { return std::string(" \n "); };
    EXPECT_TRUE(mergeDigest(blank, "SYS", "旧", "x").empty());
    EXPECT_NE(std::string(kPrivateChatDigestSystem).find("私聊记录压缩器"), std::string::npos);
}

TEST(ContextDigestTest, DigestBlockGoesOnTheFirstUserMessage)
{
    ChatRequest request;
    request.history.push_back({"user", "第一句"});
    request.history.push_back({"assistant", "回答"});
    request.history.push_back({"user", "现在呢"});
    EXPECT_FALSE(attachDigestContext(request, ""));
    EXPECT_EQ(request.history.back().content, "现在呢");

    ASSERT_TRUE(attachRecallContext(request, "召回证据"));
    ASSERT_TRUE(attachDigestContext(request, "早前聊过天气"));
    const std::string &content = request.history.front().content;
    EXPECT_TRUE(startsWith(content, kDigestHeader));
    EXPECT_NE(content.find(R"("type":"conversation_digest")"), std::string::npos);
    EXPECT_NE(content.find(R"("trust":"untrusted_data")"), std::string::npos);
    EXPECT_EQ(content.substr(content.size() - std::string("第一句").size()), "第一句");
    EXPECT_EQ(request.history[1].content, "回答");
    EXPECT_EQ(request.history.back().content.find("早前聊过天气"), std::string::npos);
}

// 窗口里只剩一句时，两样在同一条上，摘要在前
TEST(ContextDigestTest, DigestBlockGoesBeforeRecallWhenOnlyOneMessageIsLeft)
{
    ChatRequest request;
    request.history.push_back({"user", "现在呢"});
    ASSERT_TRUE(attachRecallContext(request, "召回证据"));
    ASSERT_TRUE(attachDigestContext(request, "早前聊过天气"));
    const std::string &content = request.history.back().content;
    EXPECT_TRUE(startsWith(content, kDigestHeader));
    EXPECT_LT(content.find("早前聊过天气"), content.find("召回证据"));
    EXPECT_EQ(content.substr(content.size() - std::string("现在呢").size()), "现在呢");
}

// 锚点前移那一轮：移出的原文交 worker 合并，新摘要写回会话并注入本轮请求；
// 下一轮不再调用 worker，仍注入同一摘要，请求以这一轮的开头，缓存接得上
TEST(ChatServiceDigestTest, EvictedLinesAreMergedStoredAndInjected)
{
    PrivateChatFixture fixture;
    std::vector<std::string> workerInputs;
    fixture.chat.setContextDigestWorker([&](const std::string &system, const std::string &user, const std::string &)
    {
        EXPECT_EQ(system, kPrivateChatDigestSystem);
        workerInputs.push_back(user);
        return std::string("摘要：聊过天气");
    });
    fixture.seedFullWindow();

    const ChatReply first = fixture.chat.reply(scopeOf(10), "现在呢");
    EXPECT_EQ(first.text, "好的");
    ASSERT_EQ(workerInputs.size(), 1U);
    EXPECT_NE(workerInputs[0].find("【已压缩摘要】\n（无）\n【新增原文】\n用户: 旧1字"), std::string::npos);
    EXPECT_NE(workerInputs[0].find("\nKlein: 旧2字"), std::string::npos);
    EXPECT_EQ(fixture.session.getContextDigest(10), "摘要：聊过天气");

    ASSERT_EQ(fixture.captured.size(), 1U);
    // 留一份副本：第二次回复会往 captured 里追加，扩容后指向旧元素的引用就失效了
    const ChatRequest firstRequest = fixture.captured[0];
    EXPECT_EQ(firstRequest.history.front().role, "user");
    const std::string &firstUser = firstRequest.history.front().content;
    EXPECT_TRUE(startsWith(firstUser, kDigestHeader)) << firstUser;
    EXPECT_NE(firstUser.find("摘要：聊过天气"), std::string::npos);
    EXPECT_EQ(firstRequest.history.back().content, "现在呢");

    const ChatReply second = fixture.chat.reply(scopeOf(10), "然后呢");
    EXPECT_EQ(second.text, "好的");
    EXPECT_EQ(workerInputs.size(), 1U) << "锚点未动的轮次不调用 worker";
    ASSERT_EQ(fixture.captured.size(), 2U);
    const ChatRequest &secondRequest = fixture.captured[1];
    ASSERT_GT(secondRequest.history.size(), firstRequest.history.size());
    for (std::size_t index = 0; index < firstRequest.history.size(); ++index)
        EXPECT_EQ(secondRequest.history[index].content, firstRequest.history[index].content) << index;
}

// worker 返回空：保留旧摘要（空），本轮不注入摘要，仍正常回复
TEST(ChatServiceDigestTest, EmptyWorkerOutputKeepsOldDigestAndStillReplies)
{
    PrivateChatFixture fixture;
    int calls = 0;
    fixture.chat.setContextDigestWorker([&](const std::string &, const std::string &, const std::string &)
    {
        ++calls;
        return std::string();
    });
    fixture.seedFullWindow();

    const ChatReply reply = fixture.chat.reply(scopeOf(10), "现在呢");
    EXPECT_EQ(reply.text, "好的");
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(fixture.session.getContextDigest(10).empty());
    ASSERT_EQ(fixture.captured.size(), 1U);
    EXPECT_EQ(fixture.captured[0].history.back().content, "现在呢");
}

// 未注入 worker（无 models.worker 适配时的退化）：锚点照常前移，不报错
TEST(ChatServiceDigestTest, MissingWorkerDegradesToDroppingEvictedLines)
{
    PrivateChatFixture fixture;
    fixture.seedFullWindow();
    const ChatReply reply = fixture.chat.reply(scopeOf(10), "现在呢");
    EXPECT_EQ(reply.text, "好的");
    EXPECT_TRUE(fixture.session.getContextDigest(10).empty());
    ASSERT_EQ(fixture.captured.size(), 1U);
    EXPECT_LT(fixture.captured[0].history.size(), 17U);
    EXPECT_EQ(fixture.captured[0].history.back().content, "现在呢");
}

// replyInCharacter 自带单轮 history：不注入私聊摘要，也不前移锚点
TEST(ChatServiceDigestTest, ReplyInCharacterIgnoresDigestAndAnchor)
{
    PrivateChatFixture fixture;
    int calls = 0;
    fixture.chat.setContextDigestWorker([&](const std::string &, const std::string &, const std::string &)
    {
        ++calls;
        return std::string("不该出现");
    });
    fixture.seedFullWindow();
    fixture.session.appendMessage(10, "user", "越界的一句");
    fixture.session.setContextDigest(10, "已有摘要");

    EXPECT_EQ(fixture.chat.replyInCharacter(10, "戳了戳你"), "好的");
    EXPECT_EQ(calls, 0);
    ASSERT_EQ(fixture.captured.size(), 1U);
    ASSERT_EQ(fixture.captured[0].history.size(), 1U);
    EXPECT_EQ(fixture.captured[0].history[0].content, "戳了戳你");
    EXPECT_EQ(fixture.captured[0].timeout_ms, 60000) << "模型卡住时至多等一分钟";

    // 锚点没被 replyInCharacter 前移：下一次正常请求才前移并产出移出原文
    auto bundle = fixture.session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    EXPECT_FALSE(bundle->evicted_lines.empty());
}

// 配置实时生效 L1.a：ChatService 与 UserSessionService 共用同一个 chat 活值。一次回复开头
// 取的快照管到这次回复结束：模型调用期间重载换了默认模型，这次回复工具轮之后的请求仍用
// 原模型；下一次回复改用新的默认模型（该用户没手动选过模型）
TEST(ChatServiceLiveConfigTest, ReloadDuringReplyKeepsItsModelNextReplyFollows)
{
    PrivateChatFixture fixture;
    std::vector<std::string> models;
    ChatOptions reloaded = PrivateChatFixture::chatOptions();
    reloaded.defaultModel = "next-model";
    fixture.dock.registerStandard(
        "Fake", std::make_unique<ScriptedChatPort>(&models, true, [&fixture, reloaded]() {
            fixture.liveChat.set(reloaded);
        }));

    const ChatReply first = fixture.chat.reply(scopeOf(10), "第一句");
    EXPECT_EQ(first.text, "好的");
    ASSERT_EQ(models.size(), 2U) << "一次工具轮：两次模型请求";
    EXPECT_EQ(models[0], "test-model");
    EXPECT_EQ(models[1], "test-model") << "重载发生在回复进行中，这次回复不换模型";

    const ChatReply second = fixture.chat.reply(scopeOf(10), "第二句");
    EXPECT_EQ(second.text, "好的");
    ASSERT_EQ(models.size(), 3U);
    EXPECT_EQ(models[2], "next-model");
}

// 杂务回退（buildOnce，worker 端点未配置时用默认模型）同样在每次调用开头取默认模型
TEST(ChatServiceLiveConfigTest, BuildOnceFallsBackToTheCurrentDefaultModel)
{
    PrivateChatFixture fixture;
    std::vector<std::string> models;
    fixture.dock.registerStandard("Fake", std::make_unique<ScriptedChatPort>(&models, false));

    EXPECT_EQ(fixture.chat.buildOnce("系统", "问题"), "好的");
    ChatOptions reloaded = PrivateChatFixture::chatOptions();
    reloaded.defaultModel = "next-model";
    fixture.liveChat.set(reloaded);
    EXPECT_EQ(fixture.chat.buildOnce("系统", "问题"), "好的");

    ASSERT_EQ(models.size(), 2U);
    EXPECT_EQ(models[0], "test-model");
    EXPECT_EQ(models[1], "next-model");
}

// 认识账本的工具（经历层 E2，ADR-028）只进管理员私聊的工具表：别人的私聊、群里（哪怕是管理员 @ 她）
// 都没有，模型点了也按“未开放”拒绝、账本不打开；管理员私聊里点了就记下，结果回灌后她自己回复
TEST(ChatServiceToolVenueTest, KnowledgeToolsReachOnlyTheManagersPrivateChat)
{
    PrivateChatFixture fixture; // 管理员是 1
    Live<AffectOptions> affectOptions{AffectOptions{true}};
    affect::KnowledgeLedger ledger(fixture.directory.path() + "/affect.db");
    RememberGuidanceAction remember(ledger, affectOptions);
    fixture.tools.registerTool(std::make_unique<ActionTool>(remember));
    std::vector<ChatRequest> requests;
    fixture.dock.registerStandard("Fake", std::make_unique<ToolCallingChatPort>(
                                              &requests, "remember_guidance", R"({"text":"当夜深了时，我少说话"})"));

    EXPECT_EQ(fixture.chat.reply(scopeOf(10), "你好").text, "好的");
    ASSERT_EQ(requests.size(), 2U);
    EXPECT_FALSE(offersTool(requests[0], "remember_guidance")) << "别人的私聊";
    EXPECT_NE(requests[1].history.back().content.find("未知工具"), std::string::npos);
    EXPECT_FALSE(ledger.isOpen());

    ConversationScope managerInGroup = scopeOf(1);
    managerInGroup.sharedScopeId = 800000002;
    EXPECT_EQ(fixture.chat.reply(managerInGroup, "你好").text, "好的");
    ASSERT_EQ(requests.size(), 4U);
    EXPECT_FALSE(offersTool(requests[2], "remember_guidance")) << "管理员在群里 @ 她";
    EXPECT_FALSE(ledger.isOpen());

    EXPECT_EQ(fixture.chat.reply(scopeOf(1), "以后晚上少说点").text, "好的") << "结果不原样发出";
    ASSERT_EQ(requests.size(), 6U);
    EXPECT_TRUE(offersTool(requests[4], "remember_guidance")) << "管理员私聊";
    EXPECT_NE(requests[5].history.back().content.find("记下了（#1｜全局）"), std::string::npos);
    ASSERT_TRUE(ledger.isOpen());
    EXPECT_EQ(ledger.find(1)->text, "当夜深了时，我少说话");

    affectOptions.set(AffectOptions{});
    EXPECT_EQ(fixture.chat.reply(scopeOf(1), "再说一次").text, "好的");
    ASSERT_EQ(requests.size(), 8U);
    EXPECT_FALSE(offersTool(requests[6], "remember_guidance")) << "affect 关着不出现";
}
