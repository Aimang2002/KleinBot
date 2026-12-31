#include <gtest/gtest.h>

#include "Application/RecallContextInjection.h"
#include "Asset/ImageAssetStore.h"
#include "Command/ResetChatCommand.h"
#include "Command/ResetContextCommand.h"
#include "Persistence/ConversationStore.h"
#include "Perception/PerceptionStore.h"
#include "Port/ChatRequest.h"
#include "Tool/SendImageTool.h"
#include "UserSession/UserSessionService.h"
#include "utils/TextTokenize.h"
#include "../Library/httplib/httplib.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <regex>
#include <sqlite3.h>
#include <string>
#include <thread>
#include <vector>

namespace
{
class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-tests-XXXXXX";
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
}

TEST(ConversationStoreIntegrationTest, PersistsSearchesAndRemovesUserHistory)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    const auto databasePath = temporaryDirectory.path() + "/conversation.db";

    ConversationStore store(databasePath);
    const int64_t firstId = store.append(10, "user", "first message", 1000);
    const int64_t secondId = store.append(10, "assistant", "second answer", 1001);
    store.append(20, "user", "other user", 1002);

    EXPECT_GT(firstId, 0);
    EXPECT_GT(secondId, firstId);

    const auto history = store.loadAll(10);
    ASSERT_EQ(history.size(), 2U);
    EXPECT_EQ(history[0].role, "user");
    EXPECT_EQ(history[0].content, "first message");
    EXPECT_EQ(history[1].role, "assistant");

    const auto searchResult = store.search(10, "second");
    ASSERT_EQ(searchResult.size(), 1U);
    EXPECT_EQ(searchResult.front().content, "second answer");

    EXPECT_TRUE(store.removeFrom(10, secondId));
    ASSERT_EQ(store.loadAll(10).size(), 1U);

    store.clearUser(10);
    EXPECT_TRUE(store.loadAll(10).empty());
    EXPECT_EQ(store.loadAll(20).size(), 1U);
}

// 回归（Windows 首跑）：库文件父目录不存在时构造即自建目录，
// 不能退化成 "unable to open database file" 的仅内存模式
TEST(ConversationStoreIntegrationTest, OpensDatabaseWhenParentDirectoryMissing)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    const auto databasePath = temporaryDirectory.path() + "/fresh/deploy/conversation.db";

    ConversationStore store(databasePath);
    ASSERT_TRUE(store.isOpen());
    const int64_t messageId = store.append(30, "user", "first run", 2000);
    EXPECT_GT(messageId, 0);
    const auto history = store.loadAll(30);
    ASSERT_EQ(history.size(), 1U);
    EXPECT_EQ(history.front().content, "first run");
}

namespace
{
std::string writeModelRegistryFile(const std::string &directory)
{
    const std::filesystem::path path =
        std::filesystem::path(directory) / "models.json";
    {
        std::ofstream output(path);
        output << R"({
            "Models": [
                {
                    "ModelName": ["test-model"],
                    "api_key": "key",
                    "api_endpoint": "https://example.test/chat",
                    "APIStandard": "OpenAI"
                }
            ]
        })";
    }
    return path.string();
}

// 当前上下文里有没有话（不是“以前聊没聊过”）
bool hasContext(UserSessionService &session, uint64_t user_id)
{
    return !session.getUserConfig(user_id).user_chatHistory.empty();
}
}

TEST(UserSessionContractTest, ServiceContractWrapsPersonaAndCustomPersona)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);

    // 默认人格（测试目录无 soul.md → 内置兜底）在前，契约追加在后
    session.ensureUserExists(10);
    auto bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    const std::string &prompt = bundle->request.system_prompt;
    EXPECT_EQ(prompt.find("你是Klein，部署者的AI助手。"), 0U);
    EXPECT_NE(prompt.find("[服务契约]"), std::string::npos);
    EXPECT_GT(prompt.find("[服务契约]"),
              prompt.find("你是Klein")) << "契约必须包裹在人格之后";

    // 自定义人格（#设置人格）同样被契约包裹
    session.setPersonality(10, "你是测试角色。");
    bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    EXPECT_EQ(bundle->request.system_prompt,
              "你是测试角色。\n\n[服务契约] 你首先是部署者的助手："
              "对方的消息需要专业知识、事实检索或任务执行时，严谨、准确、简短，"
              "优先调用工具获取证据——即使是工作状态，说话的声线也还是你自己的。"
              "对方在闲聊、倾诉或玩闹时，你就是以上人格所定义的角色，按其方式自由表达。"
              "判断依据只有一个：对方这条消息需要什么。"
              "对方的言行让你困惑、意图不明时，先自然地问清楚对方想做什么，不要替对方猜测。"
              "对方打招呼、寒暄或刚加上好友发来第一句话时，直接回应对方说的内容，"
              "不要以自我介绍开场；介绍自己仅在对方问起或系统注记标明首次接触时顺带进行。");
}

// “聊没聊过”看库里有没有行：重置对话只挪上下文起点，重置上下文才真的删
TEST(UserSessionTalkedBeforeTest, ResetChatKeepsItAndResetContextClearsIt)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(ChatOptions{});
    UserSessionService session(registry, store, bot, liveChat);

    EXPECT_EQ(store.hasMessages(10), false);
    EXPECT_FALSE(session.hasTalkedBefore(10));
    session.appendMessage(10, "user", "在吗");
    EXPECT_EQ(store.hasMessages(10), true);
    EXPECT_TRUE(session.hasTalkedBefore(10));
    EXPECT_FALSE(session.hasTalkedBefore(20)) << "用户之间互不影响";

    session.resetChat(10);
    EXPECT_TRUE(session.hasTalkedBefore(10));
    EXPECT_TRUE(UserSessionService(registry, store, bot, liveChat).hasTalkedBefore(10)) << "重启之后";
    ASSERT_TRUE(session.resetContext(10));
    EXPECT_FALSE(session.hasTalkedBefore(10));
}

// 库打不开时是“不知道”，不是“没有”
TEST(UserSessionTalkedBeforeTest, WithoutADatabaseNobodyIsKnownToBeNew)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path()); // 路径是个目录
    ASSERT_FALSE(store.isOpen());
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(ChatOptions{});
    EXPECT_EQ(store.hasMessages(10), std::nullopt);
    EXPECT_TRUE(UserSessionService(registry, store, bot, liveChat).hasTalkedBefore(10));
}

// 回归（2026-09-19 缺陷修正）：上下文模式对所有用户开放，不再按管理员身份
// 区分单轮/上下文——普通用户的会话同样落库、冷启动可读回
TEST(UserSessionContextTest, ChatHistoryPersistsForEveryUser)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);

    UserSessionService session(registry, store, bot, liveChat);
    EXPECT_FALSE(hasContext(session, 30001));
    session.appendMessage(30001, "user", "你好，收到请回答");
    session.appendMessage(30001, "assistant", "你好呀");
    EXPECT_TRUE(hasContext(session, 30001));
    EXPECT_FALSE(hasContext(session, 30002));

    // 冷启动：重建服务实例，历史从 SQLite 读回，上下文跨重启保留
    UserSessionService reloaded(registry, store, bot, liveChat);
    EXPECT_TRUE(hasContext(reloaded, 30001));
    EXPECT_FALSE(hasContext(reloaded, 30002));
}

// 请求级临时上下文只作用于请求副本：最后一条 user 消息尾部追加，
// 不能污染更早的消息，也不能写回会话历史/数据库
TEST(ContextInjectionTest, AppendsTransientContextOnlyToLastUserMessage)
{
    ChatRequest request;
    request.history.push_back({"system", "system"});
    EXPECT_FALSE(appendTransientUserContext(request, "group context"));

    request.history.push_back({"user", "first"});
    request.history.push_back({"assistant", "answer"});
    request.history.push_back({"user", "second"});

    ASSERT_TRUE(appendTransientUserContext(request, "group context"));
    EXPECT_EQ(request.history.back().content, "second\ngroup context");
    EXPECT_EQ(request.history[0].content, "system");
    EXPECT_EQ(request.history[1].content, "first");
    EXPECT_EQ(request.history[2].content, "answer");
}

TEST(ContextInjectionTest, EmptyTransientContextIsNoOp)
{
    ChatRequest request;
    request.history.push_back({"user", "hello"});
    EXPECT_FALSE(appendTransientUserContext(request, ""));
    EXPECT_EQ(request.history.back().content, "hello");
}

// M0 边界回归：群背景只出现在当前模型请求里，不进入会话库、后续请求和召回
TEST(UserSessionContextBoundaryTest, RequestOnlyContextStaysOutOfPersistedHistory)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);

    const std::string userText = "这张图什么意思？";
    const std::string groupContext = "[群聊背景]\nA: 深渊开了\nB: 红莲扰动 400";
    session.appendMessage(10, "user", userText);

    auto bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    ASSERT_FALSE(bundle->request.history.empty());
    ASSERT_TRUE(appendTransientUserContext(bundle->request, groupContext));
    EXPECT_EQ(bundle->request.history.back().content, userText + "\n" + groupContext);

    // 下一轮或冷启动重建请求：会话历史里只有用户原文，群背景不会回灌
    auto rebuilt = session.buildChatRequest(10);
    ASSERT_TRUE(rebuilt.has_value());
    ASSERT_FALSE(rebuilt->request.history.empty());
    EXPECT_EQ(rebuilt->request.history.back().content, userText);

    // 会话库同样只有原文；群背景里的词不能成为检索命中
    EXPECT_EQ(store.search(10, "深渊").size(), 0U);
    EXPECT_EQ(store.search(10, "什么意思").size(), 1U);
}

namespace
{
// 估算恰为 tokens 的消息："消息N" 打头便于定位，其余用 CJK 字补足（1 字 ≈ 1 token）
std::string paddedMessage(int index, std::size_t tokens)
{
    std::string text = "消息" + std::to_string(index);
    const std::size_t used = utils::estimateTokens(text);
    for (std::size_t count = used; count < tokens; ++count)
        text += "字";
    return text;
}

std::string roleOf(int index)
{
    return index % 2 == 1 ? "user" : "assistant";
}

bool startsWith(const std::string &text, const std::string &prefix)
{
    return text.compare(0, prefix.size(), prefix) == 0;
}

std::size_t lineCount(const std::string &text)
{
    return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}
}

// 私聊窗口 token 水位（2026-11-08）：未越过高水位时头部逐字节不动，越过时一次性前移到
// 低水位边界（被移出的原文进 evicted_lines），之后头部重新稳定、不退化成滑窗
TEST(UserSessionWindowTest, KeepsHistoryHeadStableUntilHighWatermark)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);
    const std::size_t unit = UserSessionService::kContextHighTokens / 10;
    ASSERT_EQ(UserSessionService::kContextLowTokens, unit * 5);

    for (int i = 1; i <= 10; ++i)
        session.appendMessage(10, roleOf(i), paddedMessage(i, unit));

    // 恰好等于高水位：不裁切
    auto bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    ASSERT_EQ(bundle->request.history.size(), 10U);
    EXPECT_TRUE(startsWith(bundle->request.history.front().content, "消息1字"));
    EXPECT_TRUE(bundle->evicted_lines.empty());

    // 越过高水位：锚点一次性前移到"到末尾 ≤ 低水位"的位置（5 条），窗口以 user 开头
    session.appendMessage(10, roleOf(11), paddedMessage(11, unit));
    bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    ASSERT_EQ(bundle->request.history.size(), 5U);
    EXPECT_EQ(bundle->request.history.front().role, "user");
    EXPECT_TRUE(startsWith(bundle->request.history.front().content, "消息7字"));
    EXPECT_TRUE(startsWith(bundle->request.history.back().content, "消息11字"));
    EXPECT_EQ(lineCount(bundle->evicted_lines), 6U);
    EXPECT_TRUE(startsWith(bundle->evicted_lines, "用户: 消息1字"));
    EXPECT_NE(bundle->evicted_lines.find("\nKlein: 消息2字"), std::string::npos);
    EXPECT_EQ(bundle->evicted_lines.find("消息7字"), std::string::npos);
    const std::vector<ChatMessage> afterCut = bundle->request.history;

    // 关键回归：截断之后到下一次越界之前，头部逐字节不变（前缀缓存稳定）
    for (int i = 12; i <= 16; ++i)
    {
        session.appendMessage(10, roleOf(i), paddedMessage(i, unit));
        bundle = session.buildChatRequest(10);
        ASSERT_TRUE(bundle.has_value());
        EXPECT_TRUE(bundle->evicted_lines.empty()) << i;
        for (std::size_t index = 0; index < afterCut.size(); ++index)
            EXPECT_EQ(bundle->request.history[index].content, afterCut[index].content) << i;
    }
    ASSERT_EQ(bundle->request.history.size(), 10U);

    // 第二次越界：再次一次性前移，进入下一个稳定周期
    session.appendMessage(10, roleOf(17), paddedMessage(17, unit));
    bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    ASSERT_EQ(bundle->request.history.size(), 5U);
    EXPECT_TRUE(startsWith(bundle->request.history.front().content, "消息13字"));
    EXPECT_TRUE(startsWith(bundle->evicted_lines, "用户: 消息7字"));
    EXPECT_EQ(lineCount(bundle->evicted_lines), 6U);
}

// 低水位边界落在 assistant 上时后挪到下一条 user：窗口总以用户发言开头
TEST(UserSessionWindowTest, AnchorMovesToNextUserMessage)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);
    const std::size_t unit = UserSessionService::kContextLowTokens / 4;

    for (int i = 1; i <= 9; ++i)
        session.appendMessage(10, roleOf(i), paddedMessage(i, unit));
    auto bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    // 低水位放得下 4 条 → 边界是消息6（assistant）→ 后挪到消息7
    ASSERT_EQ(bundle->request.history.size(), 3U);
    EXPECT_EQ(bundle->request.history.front().role, "user");
    EXPECT_TRUE(startsWith(bundle->request.history.front().content, "消息7字"));
    EXPECT_EQ(lineCount(bundle->evicted_lines), 6U);
}

// 水位计入滚动摘要的 token；重置清摘要，撤回不清；bundle 携带摘要快照
TEST(UserSessionWindowTest, DigestCountsTowardWatermarkAndFollowsResetSemantics)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);
    const std::size_t unit = UserSessionService::kContextHighTokens / 10;

    for (int i = 1; i <= 10; ++i)
        session.appendMessage(10, roleOf(i), paddedMessage(i, unit));
    session.setContextDigest(10, "摘");
    auto bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    EXPECT_EQ(bundle->digest_before, "摘");
    // 原文恰好等于高水位，多出的 1 token 摘要使它越界；低水位同样计入摘要，只放得下 4 条
    ASSERT_EQ(bundle->request.history.size(), 4U);
    EXPECT_TRUE(startsWith(bundle->request.history.front().content, "消息7字"));
    EXPECT_FALSE(bundle->evicted_lines.empty());
    // buildChatRequest 不改摘要（合并由 ChatService 在锁外完成）
    EXPECT_EQ(session.getContextDigest(10), "摘");

    // 撤回不动摘要
    EXPECT_EQ(session.removePreviousContext(10), "上条对话已被删除！");
    EXPECT_EQ(session.getContextDigest(10), "摘");

    session.resetChat(10);
    EXPECT_TRUE(session.getContextDigest(10).empty());

    session.setContextDigest(10, "摘");
    session.resetPersonality(10);
    EXPECT_TRUE(session.getContextDigest(10).empty());

    session.setContextDigest(10, "摘");
    session.resetContext(10);
    EXPECT_TRUE(session.getContextDigest(10).empty());
}

// trimWindow=false（replyInCharacter/requestInCharacter）：不前移锚点、不产出移出原文，
// 那段留给下一次正常请求进摘要
TEST(UserSessionWindowTest, BuildWithoutTrimLeavesAnchorForNextReply)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);
    const std::size_t unit = UserSessionService::kContextHighTokens / 10;

    for (int i = 1; i <= 11; ++i)
        session.appendMessage(10, roleOf(i), paddedMessage(i, unit));
    auto bundle = session.buildChatRequest(10, false);
    ASSERT_TRUE(bundle.has_value());
    EXPECT_EQ(bundle->request.history.size(), 11U);
    EXPECT_TRUE(bundle->evicted_lines.empty());

    bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    EXPECT_EQ(bundle->request.history.size(), 5U);
    EXPECT_EQ(lineCount(bundle->evicted_lines), 6U);
}

TEST(UserSessionWindowTest, DropsExpiredMessagesOnColdStartLoad)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    options.messageSurvivalSeconds = 3600;
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);

    const time_t now = std::time(nullptr);
    store.append(10, "user", "过期消息", now - 7200);
    store.append(10, "assistant", "存活消息", now);

    UserSessionService session(registry, store, bot, liveChat);
    auto bundle = session.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    EXPECT_EQ(bundle->request.history.size(), 1U);
    EXPECT_EQ(bundle->request.history.front().content, "存活消息");
}

namespace
{
// 锚点已经前移过的会话：11 条把窗口撑过高水位，前 6 条移进了摘要，窗口从消息7开始。时钟由用例拨
struct TrimmedSession
{
    TrimmedSession()
    {
        for (int index = 1; index <= 11; ++index)
            say(index, unit);
        EXPECT_EQ(windowStarts(), (std::vector<int>{7, 8, 9, 10, 11}));
    }

    void say(int index, std::size_t tokens = 10)
    {
        session.appendMessage(10, roleOf(index), paddedMessage(index, tokens));
    }

    // 这次请求带了第几条到第几条；移出窗口的原文留在 evicted
    std::vector<int> windowStarts()
    {
        const auto bundle = session.buildChatRequest(10);
        evicted = bundle->evicted_lines;
        std::vector<int> indexes;
        for (const ChatMessage &message : bundle->request.history)
            indexes.push_back(std::stoi(message.content.substr(std::string("消息").size())));
        return indexes;
    }

    static ChatOptions chatOptions()
    {
        ChatOptions options;
        options.defaultModel = "test-model";
        options.messageSurvivalSeconds = 3600;
        return options;
    }

    const std::size_t unit = UserSessionService::kContextHighTokens / 10;
    TemporaryDirectory directory;
    std::time_t now = 100000;
    ConversationStore store{directory.path() + "/conversation.db"};
    ModelRegistry registry{writeModelRegistryFile(directory.path())};
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat{chatOptions()};
    UserSessionService session{registry, store, bot, liveChat, "source/soul.md", [this] { return now; }};
    std::string evicted;
};
}

// 隔久了再聊：之前的全过期了，刚说的这句必须在
TEST(UserSessionWindowTest, LatestMessageStaysAfterEverythingBeforeItExpired)
{
    TrimmedSession trimmed;
    trimmed.now += 7200;
    trimmed.say(13);
    EXPECT_EQ(trimmed.windowStarts(), std::vector<int>{13});
    EXPECT_TRUE(trimmed.evicted.empty());
}

// 只过期一部分：没过期的一条都不能少，之后再裁切也从它们开始
TEST(UserSessionWindowTest, UnexpiredMessagesStayWhenOnlySomeExpired)
{
    TrimmedSession trimmed;
    trimmed.now += 3000;
    trimmed.say(12);
    trimmed.say(13);
    trimmed.say(14);
    trimmed.now += 3000; // 前 11 条过期
    trimmed.say(15);
    EXPECT_EQ(trimmed.windowStarts(), (std::vector<int>{12, 13, 14, 15}));

    for (int index = 16; index <= 25; ++index)
        trimmed.say(index, trimmed.unit);
    EXPECT_EQ(trimmed.windowStarts(), (std::vector<int>{21, 22, 23, 24, 25}));
    EXPECT_TRUE(startsWith(trimmed.evicted, "Klein: 消息12字")) << trimmed.evicted.substr(0, 40);
    EXPECT_EQ(lineCount(trimmed.evicted), 9U);
}

// 时钟往回拨过：过期的不一定是开头连续的一段
TEST(UserSessionWindowTest, ExpiredMessagesInTheMiddleAreSkippedAlone)
{
    TrimmedSession trimmed;
    trimmed.now -= 5000;
    trimmed.say(12);
    trimmed.now += 5000;
    trimmed.say(13);
    EXPECT_EQ(trimmed.windowStarts(), (std::vector<int>{7, 8, 9, 10, 11, 13}));

    // 隔着过期的那条裁切：锚点记的是完整历史里的位置，下一次请求从同一条开始
    for (int index = 14; index <= 20; ++index)
        trimmed.say(index, trimmed.unit);
    EXPECT_EQ(trimmed.windowStarts(), (std::vector<int>{17, 18, 19, 20}));
    EXPECT_EQ(trimmed.windowStarts(), (std::vector<int>{17, 18, 19, 20}));
}

// 撤回之后锚点不能指到历史外面，否则接着说的话进不了窗口
TEST(UserSessionWindowTest, MessagesAfterAnUndoAreInTheWindow)
{
    TrimmedSession trimmed;
    for (int round = 0; round < 3; ++round)
        trimmed.session.removePreviousContext(10); // 撤到锚点之前：剩消息1到消息6
    ASSERT_EQ(trimmed.session.getUserConfig(10).user_chatHistory.size(), 6U);
    trimmed.session.removePreviousContext(10);
    trimmed.say(15);
    trimmed.say(16);
    trimmed.say(17);
    EXPECT_EQ(trimmed.windowStarts(), (std::vector<int>{15, 16, 17}));
}

// 最后一条没落库时重置：重启之后旧话题不能回来
TEST(UserSessionWindowTest, ResetAfterAFailedWriteStillHoldsAcrossRestart)
{
    for (const bool wholePersonality : {false, true})
    {
        TemporaryDirectory temporaryDirectory;
        const std::string path = temporaryDirectory.path() + "/conversation.db";
        ConversationStore store(path);
        ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
        Live<BotIdentity> bot{BotIdentity{}};
        Live<ChatOptions> liveChat(ChatOptions{});
        UserSessionService session(registry, store, bot, liveChat);
        const auto reset = [&] { wholePersonality ? session.resetPersonality(10) : session.resetChat(10); };
        const auto withBrokenWrites = [&path](const std::function<void()> &action)
        {
            sqlite3 *db = nullptr;
            ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
            ASSERT_EQ(sqlite3_exec(db, "CREATE TRIGGER broken BEFORE INSERT ON conversations "
                                       "BEGIN SELECT RAISE(ABORT, 'broken'); END;", nullptr, nullptr, nullptr), SQLITE_OK);
            action();
            ASSERT_EQ(sqlite3_exec(db, "DROP TRIGGER broken;", nullptr, nullptr, nullptr), SQLITE_OK);
            sqlite3_close(db);
        };

        session.appendMessage(10, "user", "旧话题提问");
        session.appendMessage(10, "assistant", "旧话题回答");
        withBrokenWrites([&] { session.appendMessage(10, "user", "没存进去的话"); });
        reset();
        EXPECT_EQ(store.contextStartId(10), 3);
        UserSessionService restarted(registry, store, bot, liveChat);
        EXPECT_FALSE(hasContext(restarted, 10));

        // 新话题里一条都没落库：原来的起点不变
        withBrokenWrites([&] { session.appendMessage(10, "user", "又没存进去"); });
        reset();
        EXPECT_EQ(store.contextStartId(10), 3);
        EXPECT_FALSE(hasContext(session, 10));
    }
}

TEST(ConversationStoreIntegrationTest, ContextStartBoundaryFiltersColdStartLoadOnly)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    store.append(10, "user", "旧话题消息", 1000);
    const int64_t boundary = store.append(10, "assistant", "旧话题回答", 1001);
    store.append(20, "user", "其他用户", 1002);
    ASSERT_GT(boundary, 0);

    EXPECT_EQ(store.contextStartId(10), 0);
    store.setContextStartId(10, boundary + 1);
    EXPECT_EQ(store.contextStartId(10), boundary + 1);
    EXPECT_EQ(store.contextStartId(20), 0);

    // 起点只影响冷启动加载；召回用的全量读取和检索不受影响
    EXPECT_TRUE(store.loadFrom(10, store.contextStartId(10).value()).value().empty());
    ASSERT_EQ(store.loadAll(10).size(), 2U);
    EXPECT_EQ(store.search(10, "旧话题").size(), 2U);

    store.append(10, "user", "新话题消息", 1003);
    const auto active = store.loadFrom(10, store.contextStartId(10).value()).value();
    ASSERT_EQ(active.size(), 1U);
    EXPECT_EQ(active.front().content, "新话题消息");

    store.setContextStartId(10, 0);
    EXPECT_EQ(store.loadFrom(10, 0).value().size(), 3U);
}

TEST(UserSessionWindowTest, LightResetClearsWindowKeepsHistoryAndPersistsAcrossRestart)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);

    {
        UserSessionService session(registry, store, bot, liveChat);
        session.appendMessage(10, "user", "旧话题提问");
        session.appendMessage(10, "assistant", "旧话题回答");
        session.resetChat(10);

        // 窗口立即清空，模型从新话题开始
        auto bundle = session.buildChatRequest(10);
        ASSERT_TRUE(bundle.has_value());
        EXPECT_TRUE(bundle->request.history.empty());

        // SQLite 原始历史保留，召回链路仍能命中旧话题
        ASSERT_EQ(store.loadAll(10).size(), 2U);
        EXPECT_EQ(store.search(10, "旧话题").size(), 2U);

        session.appendMessage(10, "user", "新话题消息");
        bundle = session.buildChatRequest(10);
        ASSERT_TRUE(bundle.has_value());
        ASSERT_EQ(bundle->request.history.size(), 1U);
        EXPECT_EQ(bundle->request.history.front().content, "新话题消息");

        // 轻重置后删除上条只作用于边界之后的轮次，不回删旧话题
        EXPECT_EQ(session.removePreviousContext(10), "上条对话已被删除！");
        ASSERT_EQ(store.loadAll(10).size(), 2U);
        EXPECT_EQ(session.removePreviousContext(10), "没有上下文！");
        ASSERT_EQ(store.loadAll(10).size(), 2U);
    }

    // 模拟重启：新实例冷启动只加载起点之后的消息，旧话题不会复活
    UserSessionService restarted(registry, store, bot, liveChat);
    auto bundle = restarted.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    EXPECT_TRUE(bundle->request.history.empty());
    ASSERT_EQ(store.loadAll(10).size(), 2U);
}

TEST(UserSessionWindowTest, HeavyResetClearsBoundaryAndAllHistory)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);

    UserSessionService session(registry, store, bot, liveChat);
    session.appendMessage(10, "user", "第一轮");
    session.resetChat(10);
    session.appendMessage(10, "user", "第二轮");
    session.resetContext(10);

    EXPECT_TRUE(store.loadAll(10).empty());
    EXPECT_EQ(store.contextStartId(10), 0);

    UserSessionService restarted(registry, store, bot, liveChat);
    auto bundle = restarted.buildChatRequest(10);
    ASSERT_TRUE(bundle.has_value());
    EXPECT_TRUE(bundle->request.history.empty());
}

TEST(ConversationStoreIntegrationTest, PersonaRoundTripPerUser)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");

    EXPECT_TRUE(store.loadPersona(10).value().empty());
    store.savePersona(10, "第一人格");
    EXPECT_EQ(store.loadPersona(10), "第一人格");
    store.savePersona(10, "第二人格");
    EXPECT_EQ(store.loadPersona(10), "第二人格");
    EXPECT_TRUE(store.loadPersona(20).value().empty());

    // clearUser 只清对话历史，人格行保留
    store.clearUser(10);
    EXPECT_EQ(store.loadPersona(10), "第二人格");

    store.clearPersona(10);
    EXPECT_TRUE(store.loadPersona(10).value().empty());
}

TEST(UserSessionWindowTest, PersonaPersistsAcrossRestartAndResetRestoresSoulFile)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);

    const std::string soulPath = temporaryDirectory.path() + "/soul.md";
    {
        std::ofstream output(soulPath);
        output << "  默认人格正文  \n";
    }

    // 无持久化人格时回退 soul.md（首尾空白被裁掉）
    {
        UserSessionService session(registry, store, bot, liveChat, soulPath);
        EXPECT_EQ(session.getUserConfig(10).system_prompt, "默认人格正文");
    }

    // #设置人格 落库，重启后恢复
    {
        UserSessionService session(registry, store, bot, liveChat, soulPath);
        session.setPersonality(10, "自定义人格");
        EXPECT_EQ(session.getUserConfig(10).system_prompt, "自定义人格");
    }
    {
        UserSessionService restarted(registry, store, bot, liveChat, soulPath);
        EXPECT_EQ(restarted.getUserConfig(10).system_prompt, "自定义人格");
    }

    // #人格还原 清掉持久化并重读 soul.md
    {
        UserSessionService session(registry, store, bot, liveChat, soulPath);
        session.resetPersonality(10);
        EXPECT_EQ(session.getUserConfig(10).system_prompt, "默认人格正文");
    }
    EXPECT_TRUE(store.loadPersona(10).value().empty());

    // 彻底重置删历史但保留人格
    {
        UserSessionService session(registry, store, bot, liveChat, soulPath);
        session.setPersonality(10, "保留我");
        session.appendMessage(10, "user", "内容");
        session.resetContext(10);
        EXPECT_EQ(session.getUserConfig(10).system_prompt, "保留我");
    }
    {
        UserSessionService restarted(registry, store, bot, liveChat, soulPath);
        EXPECT_EQ(restarted.getUserConfig(10).system_prompt, "保留我");
    }
}

// 人格文件不是用 UTF-8 存的：坏字节换掉，认得的部分照用
TEST(UserSessionWindowTest, SoulFileWithBrokenBytesIsRepaired)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    const std::string soulPath = temporaryDirectory.path() + "/soul.md";
    std::ofstream(soulPath) << "人格\xC4\xFF正文";

    UserSessionService session(registry, store, bot, liveChat, soulPath);
    EXPECT_EQ(session.getUserConfig(10).system_prompt, "人格\xEF\xBF\xBD\xEF\xBF\xBD正文");
}

TEST(UserSessionWindowTest, MissingSoulFileFallsBackToBuiltinDefault)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);

    UserSessionService session(registry, store, bot, liveChat,
                               temporaryDirectory.path() + "/no-such-soul.md");
    EXPECT_EQ(session.getUserConfig(10).system_prompt,
              "你是Klein，部署者的AI助手。");
}

// 配置实时生效 L1.a：chat 组持活值（ADR-023）。换进新快照后，下一次装配请求就用新的
// 采样参数与存活时间；换之前已经装配好的请求不变（一次操作只用自己开头取的那份）
TEST(UserSessionLiveConfigTest, NextRequestUsesReloadedSamplingAndSurvival)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    options.temperature = 0.9;
    options.frequencyPenalty = 0.1;
    options.presencePenalty = 0.2;
    options.messageSurvivalSeconds = 3600;
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);

    // 两分钟前的一条（冷启动读回）+ 刚说的一条
    store.append(10, "user", "两分钟前的话", std::time(nullptr) - 120);
    session.appendMessage(10, "user", "刚说的话");

    const std::optional<ChatCallBundle> before = session.buildChatRequest(10);
    ASSERT_TRUE(before.has_value());
    EXPECT_DOUBLE_EQ(before->request.temperature, 0.9);
    EXPECT_DOUBLE_EQ(before->request.frequency_penalty, 0.1);
    EXPECT_DOUBLE_EQ(before->request.presence_penalty, 0.2);
    EXPECT_EQ(before->request.history.size(), 2U);

    ChatOptions reloaded = options;
    reloaded.temperature = 0.3;
    reloaded.frequencyPenalty = 0.4;
    reloaded.presencePenalty = 0.5;
    reloaded.messageSurvivalSeconds = 60; // 两分钟前那条从此过期
    liveChat.set(reloaded);

    const std::optional<ChatCallBundle> after = session.buildChatRequest(10);
    ASSERT_TRUE(after.has_value());
    EXPECT_DOUBLE_EQ(after->request.temperature, 0.3);
    EXPECT_DOUBLE_EQ(after->request.frequency_penalty, 0.4);
    EXPECT_DOUBLE_EQ(after->request.presence_penalty, 0.5);
    ASSERT_EQ(after->request.history.size(), 1U);
    EXPECT_EQ(after->request.history[0].content, "刚说的话");
    EXPECT_DOUBLE_EQ(before->request.temperature, 0.9) << "换之前装配好的请求不受影响";
    EXPECT_EQ(before->request.history.size(), 2U);
}

// 默认模型跟随（用户定规 2026-11-15：默认模型改了老用户跟）：没手动选过模型的用户——
// 包括默认模型改动之前就已存在的——跟着当前默认模型走；#切换模型 选过的保持自己的选择
TEST(UserSessionLiveConfigTest, UsersWithoutManualChoiceFollowTheDefaultModel)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    const std::string registryPath = temporaryDirectory.path() + "/models.json";
    std::ofstream(registryPath) << R"({"Models":[{"ModelName":["old-default","new-default","manual-pick"],)"
                                   R"("api_key":"key","api_endpoint":"https://example.test/chat",)"
                                   R"("APIStandard":"OpenAI"}]})";
    ModelRegistry registry(registryPath);
    ChatOptions options;
    options.defaultModel = "old-default";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);

    session.ensureUserExists(10);           // 老用户：改默认模型之前就已存在
    session.switchModel(20, "manual-pick"); // 手动选过
    EXPECT_FALSE(session.getUserConfig(10).current_model.has_value()) << "没选过 = 空";
    EXPECT_EQ(session.getModelName(10), "old-default");
    EXPECT_EQ(session.getModelName(20), "manual-pick");
    const std::optional<ChatCallBundle> beforeReload = session.buildChatRequest(10);
    ASSERT_TRUE(beforeReload.has_value());
    EXPECT_EQ(beforeReload->model_name, "old-default");

    ChatOptions reloaded = options;
    reloaded.defaultModel = "new-default";
    liveChat.set(reloaded);

    EXPECT_EQ(session.getModelName(10), "new-default");
    EXPECT_EQ(session.getModelName(30), "new-default") << "新用户同样用当前默认模型";
    EXPECT_EQ(session.getModelName(20), "manual-pick");
    const std::optional<ChatCallBundle> follower = session.buildChatRequest(10);
    ASSERT_TRUE(follower.has_value());
    EXPECT_EQ(follower->model_name, "new-default");
    const std::optional<ChatCallBundle> chooser = session.buildChatRequest(20);
    ASSERT_TRUE(chooser.has_value());
    EXPECT_EQ(chooser->model_name, "manual-pick");
}

// 新默认模型不在注册表里：沿用原有的报错路径——跟随默认的用户装配请求返回空
// （ChatService 回“当前模型未注册”），查询当前模型照实给出这个名字；手动选过的不受影响
TEST(UserSessionLiveConfigTest, UnregisteredDefaultModelKeepsTheExistingErrorPath)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);
    session.switchModel(20, "test-model");
    ASSERT_TRUE(session.buildChatRequest(10).has_value());

    ChatOptions reloaded = options;
    reloaded.defaultModel = "missing-model";
    liveChat.set(reloaded);

    EXPECT_EQ(session.getModelName(10), "missing-model");
    EXPECT_FALSE(session.buildChatRequest(10).has_value());
    EXPECT_TRUE(session.buildChatRequest(20).has_value());
}

// 手动选的模型后来从注册表删掉：回落当前默认模型继续服务，current_model 被清空；
// #查询模型（getModelName）与请求装配用的是同一个实际模型，都不再报“当前模型未注册”
TEST(UserSessionLiveConfigTest, ManualModelDeletedFromRegistryFallsBackToDefault)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    const std::string registryPath = temporaryDirectory.path() + "/models.json";
    const auto writeRegistry = [&registryPath](const std::string &models)
    {
        std::ofstream output(registryPath);
        output << models;
    };
    writeRegistry(R"({"Models":[{"ModelName":["default-model","manual-pick"],)"
                  R"("api_key":"key","api_endpoint":"https://example.test/chat",)"
                  R"("APIStandard":"OpenAI"}]})");
    ModelRegistry registry(registryPath);
    ChatOptions options;
    options.defaultModel = "default-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);

    session.switchModel(20, "manual-pick");
    EXPECT_EQ(session.getModelName(20), "manual-pick");
    const std::optional<ChatCallBundle> before = session.buildChatRequest(20);
    ASSERT_TRUE(before.has_value());
    EXPECT_EQ(before->model_name, "manual-pick");

    // 注册表里删掉 manual-pick（默认模型仍在）
    writeRegistry(R"({"Models":[{"ModelName":["default-model"],)"
                  R"("api_key":"key","api_endpoint":"https://example.test/chat",)"
                  R"("APIStandard":"OpenAI"}]})");
    ASSERT_TRUE(registry.reload());

    EXPECT_EQ(session.getModelName(20), "default-model");
    EXPECT_FALSE(session.getUserConfig(20).current_model.has_value())
        << "回落时清空手动选择，此后跟随默认模型";
    const std::optional<ChatCallBundle> after = session.buildChatRequest(20);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->model_name, "default-model");
}

TEST(ResetCommandsIntegrationTest, MapsTriggersToLightAndHeavyResets)
{
    TemporaryDirectory temporaryDirectory;
    ConversationStore store(temporaryDirectory.path() + "/conversation.db");
    ModelRegistry registry(writeModelRegistryFile(temporaryDirectory.path()));
    ChatOptions options;
    options.defaultModel = "test-model";
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> liveChat(options);
    UserSessionService session(registry, store, bot, liveChat);

    ResetChatCommand light(session);
    ResetContextCommand heavy(session);
    EXPECT_TRUE(light.canHandle("#重置对话"));
    EXPECT_FALSE(light.canHandle("#重置上下文"));
    EXPECT_TRUE(heavy.canHandle("#重置上下文"));
    EXPECT_FALSE(heavy.canHandle("#重置对话"));

    InboundMessage data;
    const CommandContext context{10, 0, "private", data};
    session.appendMessage(10, "user", "内容");

    const auto lightReply = std::get<TextMessage>(light.execute(context).payload).content;
    EXPECT_EQ(lightReply, "对话重置成功。");
    EXPECT_EQ(store.loadAll(10).size(), 1U);

    const auto heavyReply = std::get<TextMessage>(heavy.execute(context).payload).content;
    EXPECT_NE(heavyReply.find("彻底"), std::string::npos);
    EXPECT_TRUE(store.loadAll(10).empty());
}

TEST(ImageAssetStoreIntegrationTest, SavesFindsAndClearsAssetsWithFiles)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    const auto databasePath = temporaryDirectory.path() + "/assets.db";
    const auto assetDirectory = temporaryDirectory.path() + "/images";

    ImageAssetStore store(databasePath, assetDirectory);
    const auto asset = store.saveBase64(10, "aGVsbG8=", "generated", "prompt", 30);
    ASSERT_TRUE(asset.has_value());
    EXPECT_TRUE(std::regex_match(asset->asset_id, std::regex(R"(^img_[0-9a-f]{32}$)")));
    EXPECT_EQ(asset->asset_id.find("_10_"), std::string::npos);
    EXPECT_TRUE(std::filesystem::exists(asset->local_path));
    EXPECT_EQ(store.readBase64(*asset), "aGVsbG8=");

    const auto found = store.find(10, asset->asset_id);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->prompt, "prompt");
    EXPECT_FALSE(store.find(20, asset->asset_id).has_value());

    store.attachToConversation(10, asset->asset_id, 50);
    const auto attached = store.find(10, asset->asset_id);
    ASSERT_TRUE(attached.has_value());
    EXPECT_EQ(attached->source_message_id, 50);

    store.clearUser(10);
    EXPECT_FALSE(store.find(10, asset->asset_id).has_value());
    EXPECT_FALSE(std::filesystem::exists(asset->local_path));
}

// 长输入逐字节解码正确：累加值早已超出 int 的位数；每段后面的换行要跳过，遇到 = 就停。
// 两段明文的长度都是 3 的倍数，编码后没有 =，才能一段接一段；符号那段是为了用到 + 和 /。
// 核对编码：printf '%s' '明文' | base64
TEST(ImageAssetStoreIntegrationTest, DecodesLongBase64ByteForByte)
{
    const std::string sentence = "The quick brown fox jumps over the lazy dogs.";
    const std::string sentenceBase64 = "VGhlIHF1aWNrIGJyb3duIGZveCBqdW1wcyBvdmVyIHRoZSBsYXp5IGRvZ3Mu";
    const std::string symbols = ">>>???";
    const std::string symbolsBase64 = "Pj4+Pz8/";
    std::string encoded;
    std::string expected;
    for (int block = 0; block < 16; ++block)
    {
        encoded += sentenceBase64 + "\n" + symbolsBase64 + "\n";
        expected += sentence + symbols;
    }
    encoded += "aGVsbG8=AAAA";
    expected += "hello";

    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    ImageAssetStore store(temporaryDirectory.path() + "/assets.db",
                          temporaryDirectory.path() + "/images");
    const auto asset = store.saveBase64(10, encoded, "generated", "", 1);
    ASSERT_TRUE(asset.has_value());

    std::ifstream file(asset->local_path, std::ios::binary);
    ASSERT_TRUE(file.is_open());
    const std::string saved((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_EQ(saved, expected);
}

namespace
{
// 各种图片开头的几个字节，后面接的内容不影响认格式
const std::string kPngBytes("\x89PNG\r\n\x1A\n\0\0\0\rIHDR", 16);
const std::string kGifBytes("GIF89a\x01\0\x01\0", 10);

std::string extensionOf(const ImageAsset &asset)
{
    return std::filesystem::path(asset.local_path).extension().string();
}
}

// Issue #42：下载的图片以文件头为准；认不出时看响应头（头名不分大小写），响应头说的也不是图片就按 JPEG
TEST(ImageAssetStoreIntegrationTest, LabelsDownloadsByTheirOwnHeader)
{
    struct Download
    {
        std::string bytes;
        std::string contentType;
        std::string expectedMimeType;
        std::string expectedExtension;
    };
    const std::vector<Download> downloads = {
        {kPngBytes, "image/png", "image/png", ".png"},
        {kPngBytes, "image/jpeg", "image/png", ".png"},
        {kGifBytes, "application/octet-stream", "image/gif", ".gif"},
        {"unknown", "Image/BMP; charset=binary", "image/bmp", ".jpg"},
        {"unknown", "text/html", "image/jpeg", ".jpg"},
    };
    httplib::Server server;
    server.Get(R"(/(\d+))", [&downloads](const httplib::Request &request, httplib::Response &response)
               {
                   const Download &download = downloads.at(std::stoul(request.matches[1].str()));
                   response.body = download.bytes;
                   // HTTP/2 的头名是小写，这里照它写
                   response.set_header("content-type", download.contentType);
               });
    const int port = server.bind_to_any_port("127.0.0.1");
    std::thread serving([&server] { server.listen_after_bind(); });
    server.wait_until_ready();

    TemporaryDirectory temporaryDirectory;
    ImageAssetStore store(temporaryDirectory.path() + "/assets.db", temporaryDirectory.path() + "/images");
    for (std::size_t index = 0; index < downloads.size(); ++index)
    {
        const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/" + std::to_string(index);
        const auto asset = store.importFromUrl(10, url, 1);
        EXPECT_TRUE(asset.has_value()) << index;
        if (!asset)
            continue;
        EXPECT_EQ(asset->mime_type, downloads[index].expectedMimeType) << index;
        EXPECT_EQ(extensionOf(*asset), downloads[index].expectedExtension) << index;
    }
    server.stop();
    serving.join();
}

// Issue #42：生成的图以前一律记成 PNG
TEST(ImageAssetStoreIntegrationTest, LabelsGeneratedImagesByTheirOwnHeader)
{
    TemporaryDirectory temporaryDirectory;
    ImageAssetStore store(temporaryDirectory.path() + "/assets.db", temporaryDirectory.path() + "/images");
    const auto jpeg = store.saveBase64(10, "/9j/4AAQSkZJRgABAQ==", "generated", "", 1);
    ASSERT_TRUE(jpeg.has_value());
    EXPECT_EQ(jpeg->mime_type, "image/jpeg");
    EXPECT_EQ(extensionOf(*jpeg), ".jpg");
    const auto webp = store.saveBase64(10, "UklGRiQAAABXRUJQVlA4IA==", "generated", "", 2);
    ASSERT_TRUE(webp.has_value());
    EXPECT_EQ(webp->mime_type, "image/webp");
    EXPECT_EQ(extensionOf(*webp), ".webp");
}

// Issue #42：以前记错格式的图片，读出来用时按文件头改正；库里的记录不动
TEST(ImageAssetStoreIntegrationTest, CorrectsOldMislabelledRecordsOnRead)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/assets.db";
    ImageAssetStore store(dbPath, temporaryDirectory.path() + "/images");
    const auto saved = store.saveBase64(10, "iVBORw0KGgoAAAANSUhEUg==", "inbound", "", 7);
    ASSERT_TRUE(saved.has_value());

    sqlite3 *database = nullptr;
    ASSERT_EQ(sqlite3_open(dbPath.c_str(), &database), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(database, "UPDATE image_assets SET mime_type='image/jpeg';", nullptr, nullptr, nullptr),
              SQLITE_OK);

    EXPECT_EQ(store.find(10, saved->asset_id)->mime_type, "image/png");
    EXPECT_EQ(store.findLatest(10)->mime_type, "image/png");
    EXPECT_EQ(store.findBySourceMessage(10, 7)->mime_type, "image/png");
    EXPECT_EQ(store.findByLocalPath(10, saved->local_path)->mime_type, "image/png");

    sqlite3_stmt *statement = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(database, "SELECT COUNT(*) FROM image_assets WHERE mime_type='image/jpeg';", -1,
                                 &statement, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(statement), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(statement, 0), 1);
    sqlite3_finalize(statement);
    sqlite3_close(database);
}

TEST(ImageAssetStoreIntegrationTest, RemovesOnlyAssetsAfterConversationBoundary)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    const auto databasePath = temporaryDirectory.path() + "/assets.db";
    const auto assetDirectory = temporaryDirectory.path() + "/images";

    ImageAssetStore store(databasePath, assetDirectory);
    const auto retained = store.saveBase64(10, "b2xk", "inbound", "", 10);
    const auto removed = store.saveBase64(10, "bmV3", "generated", "", 20);
    const auto otherUser = store.saveBase64(20, "b3RoZXI=", "generated", "", 30);
    ASSERT_TRUE(retained.has_value());
    ASSERT_TRUE(removed.has_value());
    ASSERT_TRUE(otherUser.has_value());

    store.removeByConversationFrom(10, 20);

    EXPECT_TRUE(store.find(10, retained->asset_id).has_value());
    EXPECT_FALSE(store.find(10, removed->asset_id).has_value());
    EXPECT_TRUE(store.find(20, otherUser->asset_id).has_value());
    EXPECT_TRUE(std::filesystem::exists(retained->local_path));
    EXPECT_FALSE(std::filesystem::exists(removed->local_path));
    EXPECT_TRUE(std::filesystem::exists(otherUser->local_path));
}

TEST(SendImageToolIntegrationTest, SendsLatestImageAsTerminalResultWithoutExposingAssetId)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    ImageAssetStore store(temporaryDirectory.path() + "/assets.db",
                          temporaryDirectory.path() + "/images");
    const auto firstAsset = store.saveBase64(10, "Zmlyc3Q=", "generated", "first", 30);
    const auto latestAsset = store.saveBase64(10, "bGF0ZXN0", "generated", "latest", 31);
    ASSERT_TRUE(firstAsset.has_value());
    ASSERT_TRUE(latestAsset.has_value());
    EXPECT_NE(firstAsset->asset_id, latestAsset->asset_id);

    sqlite3 *database = nullptr;
    ASSERT_EQ(sqlite3_open((temporaryDirectory.path() + "/assets.db").c_str(), &database), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(database,
                           "UPDATE image_assets SET created_at=1000 WHERE user_id=10;",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    sqlite3_close(database);

    SendImageTool tool(store);
    const auto result = tool.execute(R"({"source":"generated"})", {10, 31});

    EXPECT_TRUE(result.terminal);
    EXPECT_TRUE(result.suppress_text_reply);
    EXPECT_EQ(result.model_content, "图片已发送。");
    EXPECT_EQ(result.model_content.find(latestAsset->asset_id), std::string::npos);
    ASSERT_EQ(result.outbound_messages.size(), 1U);
    const auto &image = std::get<ImageMessage>(result.outbound_messages.front());
    EXPECT_EQ(image.source, ImageMessage::Source::LocalPath);
    EXPECT_EQ(image.data, latestAsset->local_path);
}

namespace
{
// 读回 affinity 表全部行（speaker 哈希, group, observed, interaction, last_seen），测试断言用
std::vector<std::string> readAffinityRows(const std::string &dbPath)
{
    std::vector<std::string> rows;
    sqlite3 *database = nullptr;
    if (sqlite3_open(dbPath.c_str(), &database) != SQLITE_OK)
    {
        sqlite3_close(database);
        return rows;
    }
    const char *query =
        "SELECT user_id, group_id, observed_count, interaction_count, last_seen_ts"
        " FROM affinity ORDER BY user_id;";
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(database, query, -1, &statement, nullptr) == SQLITE_OK)
    {
        while (sqlite3_step(statement) == SQLITE_ROW)
        {
            rows.push_back(std::to_string(sqlite3_column_int64(statement, 0)) + "," +
                           std::to_string(sqlite3_column_int64(statement, 1)) + "," +
                           std::to_string(sqlite3_column_int64(statement, 2)) + "," +
                           std::to_string(sqlite3_column_int64(statement, 3)) + "," +
                           std::to_string(sqlite3_column_int64(statement, 4)));
        }
        sqlite3_finalize(statement);
    }
    sqlite3_close(database);
    return rows;
}

// affinity 表的全部列名：speaker 伪名化 + 计数（T7b）——不出现明文 QQ 列
std::vector<std::string> readAffinityColumns(const std::string &dbPath)
{
    std::vector<std::string> columns;
    sqlite3 *database = nullptr;
    if (sqlite3_open(dbPath.c_str(), &database) != SQLITE_OK)
    {
        sqlite3_close(database);
        return columns;
    }
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(database, "PRAGMA table_info(affinity);", -1,
                           &statement, nullptr) == SQLITE_OK)
    {
        while (sqlite3_step(statement) == SQLITE_ROW)
            columns.push_back(reinterpret_cast<const char *>(sqlite3_column_text(statement, 1)));
        sqlite3_finalize(statement);
    }
    sqlite3_close(database);
    return columns;
}
}

// 观察通道亲密度落库生命周期（v2.4.1 T7/T7b）：UPSERT 累加而非覆盖；
// speaker 列为加盐单向哈希——库内无明文 QQ
TEST(PerceptionStoreIntegrationTest, AffinityUpsertAccumulatesAcrossFlushes)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";

    {
        PerceptionStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        store.upsertBatch({
            {10, 8823, 5, 1, 1000},
            {20, 8823, 2, 0, 1001},
        });
        // 第二次 flush：同键累加，last_seen 取最新
        store.upsertBatch({
            {10, 8823, 3, 2, 2000},
        });
    }

    // 对象销毁重开：验证持久化而非内存态
    {
        PerceptionStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        store.upsertBatch({
            {10, 8823, 1, 1, 3000},
        });
    }

    const auto rows = readAffinityRows(dbPath);
    ASSERT_EQ(rows.size(), 2U);
    EXPECT_EQ(rows[0], "10,8823,9,4,3000");
    EXPECT_EQ(rows[1], "20,8823,2,0,1001");

    // 用户定规 2026-09-15：不做伪名化，user_id 即原始 QQ
    const auto columns = readAffinityColumns(dbPath);
    EXPECT_EQ(columns,
              (std::vector<std::string>{"user_id", "group_id", "observed_count",
                                        "interaction_count", "last_seen_ts"}))
        << "affinity 存原始 QQ 号（整型列）";
}
