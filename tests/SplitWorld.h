#ifndef TESTS_SPLIT_WORLD_H
#define TESTS_SPLIT_WORLD_H

// 会话拆分打开后的一整套：ConversationSplitTests 与 ContinuousAtReplyTests 共用。内容都是编的

#include "MessageFixture.h"

#include "Action/PersonCardAction.h"
#include "Memory/PersonCard.h"
#include "Tool/ReadPersonCardTool.h"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace split_tests
{
using Lines = std::vector<std::string>;

constexpr std::uint64_t kAsker = 7;
constexpr std::uint64_t kOtherPerson = 8;
constexpr std::uint64_t kManager = 1;
constexpr std::uint64_t kGroup = 8823; // ObservedGroup 监控的那个
constexpr std::uint64_t kOtherGroup = 8824;
constexpr std::int64_t kNoon = 1800000000 - 1800000000 % 86400 + 4 * 3600; // 东八区的中午；用例只差整天，别的时区也成立

inline const std::string kPrivate = testConversationIdOf(ConversationKind::Direct, kAsker);
inline const std::string kHere = testConversationIdOf(ConversationKind::Multi, kGroup);
inline const std::string kElsewhere = testConversationIdOf(ConversationKind::Multi, kOtherGroup);

inline bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

inline std::size_t countOf(const std::string &text, const std::string &part)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size()))
        ++count;
    return count;
}

inline Lines runSql(const std::string &dbPath, const std::string &sql)
{
    Lines lines;
    sqlite3 *db = nullptr;
    EXPECT_EQ(sqlite3_open(dbPath.c_str(), &db), SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    const auto collect = [](void *into, int count, char **values, char **) -> int
    {
        std::string line;
        for (int index = 0; index < count; ++index)
            line += (index == 0 ? "" : "|") + std::string(values[index] != nullptr ? values[index] : "NULL");
        static_cast<Lines *>(into)->push_back(line);
        return 0;
    };
    EXPECT_EQ(sqlite3_exec(db, sql.c_str(), collect, &lines, nullptr), SQLITE_OK);
    sqlite3_close(db);
    return lines;
}

// 等后台线程做完：上限正常远用不到，只防止出错时一直卡住
inline bool waitUntil(const std::function<bool()> &done)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

inline ChatResponse answer(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.content = content;
    response.finish_reason = "stop";
    return response;
}

inline ChatResponse callTool(const std::string &name, const std::string &arguments)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "tool_calls";
    response.tool_calls = {{"call", name, arguments}};
    return response;
}

// 聊天那句回什么由用例定；提取长期记忆的请求另收着，固定回一条记忆。提取在后台线程，所以带锁
class ScriptedPort final : public LLMPort
{
public:
    using Chat = std::function<ChatResponse(const ChatRequest &)>;
    struct Seen
    {
        std::mutex mutex;
        std::vector<ChatRequest> chats;
        Lines extractions;

        Lines extractionInputs()
        {
            std::lock_guard<std::mutex> lock(mutex);
            return extractions;
        }
    };
    ScriptedPort(Seen &seen, Chat chat) : seen(seen), chat(std::move(chat)) {}
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        if (contains(request.system_prompt, "你是长期记忆提取器"))
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            seen.extractions.push_back(request.history.back().content);
            return answer(R"({"memories":[{"memory_key":"event.note","canonical_text":"记下一件事"}]})");
        }
        {
            std::lock_guard<std::mutex> lock(seen.mutex);
            seen.chats.push_back(request);
        }
        return chat(request); // 在锁外：两个线程同时请求时能互相等
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    Seen &seen;
    Chat chat;
};

// 打开了拆分的一整套：群缓冲、长期记忆、可拨的时钟，管理员是 1 号
struct SplitWorld
{
    static MessageOptions withManager(std::uint64_t manager)
    {
        MessageOptions options = PrivateMessageFixture::messageOptions();
        options.bot.managerId = manager;
        return options;
    }

    explicit SplitWorld(std::uint64_t manager = kManager)
        : observed([this] { return now; }),
          bot(&observed.service, [this] { return now; }, withManager(manager))
    {
        MemoryOptions memory = *bot.liveMemory.get();
        memory.enabled = true;
        memory.batchTurns = 1; // 一轮就提取，不等攒批
        bot.liveMemory.set(memory);
        bot.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(
            seen, [this](const ChatRequest &request) { return chat(request); }));
    }

    InboundMessage inGroup(std::uint64_t user, const std::string &nickname, const std::string &text)
    {
        InboundMessage message = privateText(user, text);
        message.message_type = "group";
        message.group_id = kGroup;
        message.message_id = ++lastMessageId;
        message.nickname = nickname;
        message.message_timestamp = now;
        return message;
    }
    // 群里有人说了一句，不是对她说的
    void say(std::uint64_t user, const std::string &nickname, const std::string &text)
    {
        observed.service.observe(inGroup(user, nickname, text));
    }
    // 阿青 @ 她：与组合根同样的顺序，先进群缓冲，再处理
    void ask(const std::string &text, const std::string &replyTo = {})
    {
        InboundMessage at = inGroup(kAsker, "阿青", text);
        at.mentioned_ids = {10086};
        at.reply_to_message_id_raw = replyTo;
        observed.service.observe(at);
        bot.message.handleMessage(at);
    }
    const ChatRequest &lastRequest() { return seen.chats.back(); }
    std::string lastQuestion() { return lastRequest().history.back().content; }
    std::string dbPath() const { return bot.directory.path() + "/conversation.db"; }

    std::int64_t now = kNoon;
    int lastMessageId = 0;
    ScriptedPort::Seen seen;
    ScriptedPort::Chat chat = [](const ChatRequest &) { return answer("好"); };
    ObservedGroup observed;
    SplitMessageFixture bot;
};

inline PersonCardBackend cardBackend(MemoryService &memory)
{
    PersonCardBackend backend;
    backend.enabled = [&memory] { return memory.isEnabled(); };
    backend.slots = [&memory](std::uint64_t user) { return memory.cardSlots(user); };
    backend.set = [&memory](std::uint64_t user, const std::string &predicate, const std::string &value,
                            const std::string &canonical, std::int64_t source, const std::string &origin,
                            bool hasSourceRows)
    { return memory.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows); };
    backend.generation = [&memory] { return memory.cardGeneration(); };
    return backend;
}

inline const std::string kOthersPrivate = testConversationIdOf(ConversationKind::Direct, kOtherPerson);

// 接上人物卡与看卡片的工具；老余说过一句话，所以他在场
struct CardWorld : SplitWorld
{
    explicit CardWorld(std::uint64_t manager = kManager) : SplitWorld(manager)
    {
        bot.message.setPersonCards(&cards);
        bot.tools.registerTool(std::make_unique<ReadPersonCardTool>(cards));
        say(kOtherPerson, "老余", "周末水库有人去吗");
    }
    void note(std::uint64_t user, const std::string &text, const std::string &origin,
              OthersMayKnow othersMayKnow = OthersMayKnow::Unmarked)
    {
        ASSERT_TRUE(cards.write(user, "note", text, 0, {0, true, origin, othersMayKnow}).ok);
    }
    void name(std::uint64_t user, const std::string &slot, const std::string &text, const std::string &origin,
              OthersMayKnow othersMayKnow = OthersMayKnow::Unmarked)
    {
        ASSERT_TRUE(cards.write(user, slot, text, 0, {0, true, origin, othersMayKnow}).ok);
    }
    // 她用这些参数去看，工具回了什么
    std::string read(const std::string &arguments)
    {
        chat = [&arguments](const ChatRequest &request)
        {
            return request.history.back().role == "tool" ? answer("看到了")
                                                         : callTool(KleinReadPersonCardToolName, arguments);
        };
        ask("老余最近怎么了");
        return lastQuestion();
    }

    Live<BotIdentity> identity{bot.liveMessage.get()->bot};
    PersonCards cards{cardBackend(bot.memory), identity};
    UpdatePersonCardAction update{cards, true};
};
} // namespace split_tests

#endif // TESTS_SPLIT_WORLD_H
