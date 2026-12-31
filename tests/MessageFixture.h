#ifndef TESTS_MESSAGE_FIXTURE_H
#define TESTS_MESSAGE_FIXTURE_H

// Message 与 ChatService 的共用测试夹具：Fake 主模型、临时会话库、只记录不发送的出口。
// InboundCoalescerTests 与 AtReplyBaselineTests 共用

#include "Affect/DecisionRecorder.h"
#include "Affect/FactsCard.h"
#include "Affect/KnowledgeLedger.h"
#include "Application/InboundCoalescer.h"
#include "Asset/ImageAssetStore.h"
#include "ChatService/ChatService.h"
#include "Command/CommandRegistry.h"
#include "Memory/MemoryService.h"
#include "Message/ConversationReach.h"
#include "Message/Message.h"
#include "ModelApiCaller/Dock.hpp"
#include "Network/OneBotApiChannel.h"
#include "Perception/GroupContextService.h"
#include "Perception/GroupContextStore.h"
#include "Perception/GroupListService.h"
#include "Persistence/ConversationStore.h"
#include "Port/MessageSenderPort.h"
#include "Protocol/OneBot/OneBotEventTranslator.h"
#include "Tool/ToolRegistry.h"
#include "UserSession/UserSessionService.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

inline InboundMessage privateText(std::uint64_t user, const std::string &text)
{
    InboundMessage message;
    message.post_type = "message";
    message.message_type = "private";
    message.user_id = user;
    message.plain_text = text;
    message.raw_message = text;
    message.payload_size_bytes = text.size();
    return message;
}

inline InboundMessage groupAt(const std::string &text)
{
    InboundMessage at = privateText(7, text);
    at.message_type = "group";
    at.group_id = 8823;
    at.message_id = 1;
    at.mentioned_ids = {10086};
    return at;
}

class CoalesceTemporaryDirectory
{
public:
    CoalesceTemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-coalesce-XXXXXX";
        pattern.push_back('\0');
        char *created = mkdtemp(pattern.data());
        if (created != nullptr)
            directory = created;
    }
    ~CoalesceTemporaryDirectory()
    {
        if (!directory.empty())
            std::filesystem::remove_all(directory);
    }
    const std::string &path() const { return directory; }

private:
    std::string directory;
};

// Fake 主模型：记录每次请求，第 n 次回复"回复n"；script 非空时依次取它的内容（经历层 E1 的重说用例）
class CountingChatPort final : public LLMPort
{
public:
    explicit CountingChatPort(std::vector<ChatRequest> *captured,
                              std::vector<std::string> *script = nullptr)
        : captured(captured), script(script)
    {
    }
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        captured->push_back(request);
        ChatResponse response;
        response.code = 200;
        response.content = "回复" + std::to_string(captured->size());
        if (script != nullptr && !script->empty())
        {
            response.content = script->front();
            script->erase(script->begin());
        }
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
    std::vector<std::string> *script;
};

class RecordingSender final : public MessageSenderPort
{
public:
    void deliver(OutboundDelivery delivery) override
    {
        std::lock_guard<std::mutex> lock(mutex); // 两轮可能同时在发；读要等发的线程都结束
        if (beforeDeliver)
            beforeDeliver();
        if (const auto *text = std::get_if<TextMessage>(&delivery.message))
        {
            texts.push_back(text->content);
            quotesTrigger.push_back(delivery.reply.has_value());
        }
        deliveries.push_back(std::move(delivery));
    }
    std::vector<OutboundDelivery> deliveries; // 每一条的全部内容，不只文字
    std::vector<std::string> texts;
    std::function<void()> beforeDeliver; // 可空；抛异常 = 这一条没发出去。发的线程起来之前设好
    std::vector<bool> quotesTrigger; // 与 texts 一一对应：这条有没有引用并 @ 发起人

private:
    std::mutex mutex;
};

// 组合根同款的会话标识写法
inline std::string testConversationIdOf(ConversationKind kind, std::uint64_t number)
{
    return number == 0 ? std::string() : onebot::conversationId({kind, number});
}

struct PrivateMessageFixture
{
    // recorder / policy 可空（默认）：给了就走群聊决策点（配置实时生效的 enforce 用例）；
    // facts 可空（默认）：给了就是组合根同款的事实卡接线（经历层 E0）；
    // groupContext 可空（默认）：给了就把她的群聊发言记进群缓冲；
    // clock 可空（默认 = 系统时钟）：给了就整条回复路径都按它算时间；
    // splitConversations：按会话拆分打开后的样子装配（组合根同款），这时会话标识也接上；
    // dataDirectory：给上一个夹具的那份，就是换了进程、数据还在（模拟重启）
    explicit PrivateMessageFixture(affect::DecisionRecorder *recorder = nullptr,
                                   affect::DecisionPolicy *policy = nullptr,
                                   const affect::DeployerFacts *facts = nullptr,
                                   affect::KnowledgeLedger *ledger = nullptr,
                                   GroupContextService *groupContext = nullptr,
                                   const WallClock &clock = {}, bool splitConversations = false,
                                   const MessageOptions &options = messageOptions(),
                                   std::shared_ptr<CoalesceTemporaryDirectory> dataDirectory =
                                       std::make_shared<CoalesceTemporaryDirectory>())
        : sharedDirectory(std::move(dataDirectory)),
          store(directory.path() + "/conversation.db"),
          registry(writeRegistry()),
          dock(network),
          liveMemory(memoryOptions()),
          memory(directory.path() + "/conversation.db", store, dock, registry, liveMemory, {}, nullptr,
                 noConversationId, clock,
                 splitConversations ? splitMemoryHandling(onebot::conversationKindOf) : MemoryHandling{}),
          liveChat(chatOptions()),
          session(registry, store, bot, liveChat, persona, clock),
          chat(dock, session, registry, tools, memory, liveChat, 1, clock),
          assets(directory.path() + "/assets.db", directory.path() + "/assets"),
          commands(1),
          liveMessage(options),
          message(session, chat, sender, assets, commands, liveMessage,
                  liveAffect, nullptr, nullptr,
                  groupContext, recorder, nullptr, policy, facts, ledger, clock, splitConversations)
    {
        if (splitConversations)
        {
            message.setConversationIdOf(testConversationIdOf);
            message.setConversationKindOf(onebot::conversationKindOf);
        }
        dock.registerStandard("Fake", std::make_unique<CountingChatPort>(&captured, &script));
    }
    ~PrivateMessageFixture() { memory.shutdown(); }

    std::string writeRegistry()
    {
        const std::string path = directory.path() + "/models.json";
        std::ofstream(path) << R"({"Models":[{"ModelName":["test-model"],"api_key":"k",)"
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
    static MessageOptions messageOptions()
    {
        MessageOptions options;
        options.bot.id = 10086;
        return options;
    }

    // 组合根同款：一个 Burst 一个任务，任务内逐条处理
    void runBurst(const Burst &burst)
    {
        for (std::size_t index = 0; index < burst.messages.size(); ++index)
            message.handleMessage(burst.messages[index], burstFollowUpNote(burst.messages, index));
    }

    std::shared_ptr<CoalesceTemporaryDirectory> sharedDirectory;
    CoalesceTemporaryDirectory &directory = *sharedDirectory;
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
    RecordingSender sender;
    ImageAssetStore assets;
    CommandRegistry commands;
    Live<MessageOptions> liveMessage;
    Live<AffectOptions> liveAffect{AffectOptions{}};
    Message message;
    std::vector<ChatRequest> captured;
    std::vector<std::string> script; // 主模型依次回复的内容（空 = "回复n"）
};

// 会话拆分打开后的样子：只要群背景与时钟两样可换
struct SplitMessageFixture : PrivateMessageFixture
{
    explicit SplitMessageFixture(GroupContextService *groupContext = nullptr, const WallClock &clock = {},
                                 const MessageOptions &options = messageOptions())
        : PrivateMessageFixture(nullptr, nullptr, nullptr, nullptr, groupContext, clock, true, options)
    {
    }
};

class SilentApiChannel final : public OneBotApiChannel
{
public:
    OneBotApiResult call(const std::string &, nlohmann::json, std::chrono::milliseconds) override
    {
        return {};
    }
};

// 正在监控 groupAt 那个群的群缓冲
struct ObservedGroup
{
    // clock 可空（默认 = 系统时钟）：她发言的时刻按它记
    explicit ObservedGroup(const WallClock &clock = {}) : service(&state, bot, &store, nullptr, clock)
    {
        state.setFeatureEnabled(true);
        state.setMonitored(8823, true);
    }
    // 群缓冲里算作她说的话
    std::vector<std::string> herWords()
    {
        std::vector<std::string> words;
        for (const GroupMessageRecord &record : store.snapshot(8823))
            if (record.isSelf)
                words.push_back(record.text);
        return words;
    }

    CoalesceTemporaryDirectory directory;
    SilentApiChannel api;
    GroupListService state{directory.path() + "/groups.db", api};
    GroupContextStore store{directory.path() + "/groups.db"};
    Live<BotIdentity> bot{BotIdentity{}};
    const DefaultPersona persona{"source/soul.md", bot};
    GroupContextService service;
};

#endif // TESTS_MESSAGE_FIXTURE_H
