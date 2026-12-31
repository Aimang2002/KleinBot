// 撤回上一轮（#删除上条对话）：没落库的、库里没删成的，以及撤回之后其余轮次照样进长期记忆。
// 会话标识、对话内容都是编的

#include <gtest/gtest.h>

#include "Asset/ImageAssetStore.h"
#include "Command/ResetContextCommand.h"
#include "Memory/MemoryService.h"
#include "MessageFixture.h"
#include "Persistence/LearningBacklog.h"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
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
constexpr std::uint64_t kUser = 10;
const std::string kHere = "chat-here";
const std::string kThere = "chat-there";
const std::string kUndone = "上条对话已被删除！";
const MemoryBatching kBothBatchings[] = {MemoryBatching::PerPerson, MemoryBatching::PerConversation};

using Lines = std::vector<std::string>;

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

// 直接执行一句 SQL；查询的每一行把各列用“|”连起来
Lines runSql(const std::string &dbPath, const std::string &sql)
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
    char *error = nullptr;
    EXPECT_EQ(sqlite3_exec(db, sql.c_str(), collect, &lines, &error), SQLITE_OK) << (error ? error : "");
    sqlite3_free(error);
    sqlite3_close(db);
    return lines;
}

// 上限正常远用不到，只防止出错时一直卡住
bool waitUntil(const std::function<bool()> &done)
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

ChatResponse replyWith(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.content = content;
    response.finish_reason = "stop";
    return response;
}

ChatResponse serviceDown()
{
    ChatResponse response;
    response.code = 500;
    return response;
}

// 第 number 次提取的结果：一条记忆，看得出是哪一次写的
ChatResponse memoryNumber(std::size_t number)
{
    const std::string name = std::to_string(number);
    return replyWith(R"({"memories":[{"memory_key":"event.)" + name + R"(","canonical_text":"第)" + name + R"(次提取"}]})");
}

// 假提取模型：记下每次请求里的提示词，回什么由用例定（后台线程调用；回答时不持锁，用例可以让它停住）
class ExtractionPort final : public LLMPort
{
public:
    using Answer = std::function<ChatResponse(std::size_t number)>;
    ExtractionPort(Lines &prompts, std::mutex &mutex, Answer &answer) : prompts(prompts), mutex(mutex), answer(answer) {}
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        std::size_t number = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            prompts.push_back(request.history.back().content);
            number = prompts.size();
        }
        return answer(number);
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    Lines &prompts;
    std::mutex &mutex;
    Answer &answer;
};

// 会话、长期记忆、图片、学习积压装在一起，提取模型是假的
struct UndoWorld
{
    explicit UndoWorld(std::size_t batchTurns, MemoryBatching batching = MemoryBatching::PerPerson)
    {
        dock.registerStandard("Fake", std::make_unique<ExtractionPort>(prompts, mutex, answer));
        MemoryOptions options;
        options.enabled = true;
        options.model = "test-model";
        options.batchTurns = batchTurns;
        options.idleMinutes = 60;
        live.set(options);
        handling.batching = batching;
    }
    ~UndoWorld()
    {
        if (memory)
            memory->shutdown();
    }

    // 后台线程在构造时就起，所以先摆好库里的东西、定好模型怎么回，再起
    void start()
    {
        memory = std::make_unique<MemoryService>(dbPath, conversations, dock, registry, live, EndpointChainProvider{},
                                                 &backlog, noConversationId, WallClock{}, handling);
        session.setMemoryService(memory.get());
        session.setImageAssetStore(&images);
    }

    // 说完一轮：两行落库，再送去长期记忆（与 ChatService::reply 同样的顺序）
    void say(const std::string &text, const std::string &origin = kHere)
    {
        const std::int64_t asked = session.appendMessage(kUser, "user", text, origin);
        const std::int64_t answered = session.appendMessage(kUser, "assistant", "好的", origin);
        memory->enqueueTurn(kUser, text, "好的", asked, answered, origin);
    }
    void sayUnsaved(const std::string &text)
    {
        failing("INSERT", "", [&] { say(text); });
    }
    // 期间往会话表写（INSERT）或删（DELETE）都失败；when 限定只有哪些行失败
    void failing(const std::string &operation, const std::string &when, const std::function<void()> &action)
    {
        runSql(dbPath, "CREATE TRIGGER broken BEFORE " + operation + " ON conversations " + when +
                           " BEGIN SELECT RAISE(ABORT, '测试：库写不进去'); END;");
        action();
        runSql(dbPath, "DROP TRIGGER broken;");
    }
    std::string undo() { return session.removePreviousContext(kUser); }

    // 不等攒够，手上的批次都马上提取
    void extractEverythingNow()
    {
        MemoryOptions options = *live.get();
        options.idleMinutes = 0;
        live.set(options);
    }
    Lines sentPrompts()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return prompts;
    }
    // 等到第 count 次提取请求发出
    Lines waitForPrompts(std::size_t count)
    {
        EXPECT_TRUE(waitUntil([&] { return sentPrompts().size() >= count; })) << "只发了 " << sentPrompts().size() << " 次";
        Lines sent = sentPrompts();
        sent.resize(std::max(sent.size(), count));
        return sent;
    }
    // 等第 number 次提取的结果写进库
    bool waitForMemory(std::size_t number)
    {
        const std::string sql = "SELECT id FROM memories WHERE memory_key='event." + std::to_string(number) + "';";
        return waitUntil([&] { return !runSql(dbPath, sql).empty(); });
    }
    // 把剩下的都提取完，最后加一轮“收尾”确认前面的已经处理完；返回这期间发出的请求（不含收尾那次）
    Lines promptsUntilIdle()
    {
        const std::size_t before = sentPrompts().size();
        extractEverythingNow();
        // 每轮心跳取一批，等到两轮都没有新的
        std::size_t seen = before;
        auto quietSince = std::chrono::steady_clock::now();
        EXPECT_TRUE(waitUntil([&]
        {
            const std::size_t now = sentPrompts().size();
            if (now != seen)
            {
                seen = now;
                quietSince = std::chrono::steady_clock::now();
            }
            return std::chrono::steady_clock::now() - quietSince > std::chrono::milliseconds(1300);
        }));
        const Lines all = sentPrompts();
        return Lines(all.begin() + static_cast<std::ptrdiff_t>(before), all.end());
    }
    Lines activeMemories()
    {
        return runSql(dbPath, "SELECT memory_key FROM memories WHERE active=1 ORDER BY memory_key;");
    }
    std::size_t backlogSize() { return backlog.list(MemoryService::kBacklogKind).value().size(); }

    std::string writeRegistry()
    {
        const std::string path = directory.path() + "/models.json";
        std::ofstream(path) << R"({"Models":[{"ModelName":["test-model"],"api_key":"k",)"
                               R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
        return path;
    }
    static ChatOptions chatOptions()
    {
        ChatOptions options;
        options.defaultModel = "test-model";
        return options;
    }

    CoalesceTemporaryDirectory directory;
    const std::string dbPath = directory.path() + "/conversation.db";
    std::mutex mutex;
    Lines prompts;
    ExtractionPort::Answer answer = memoryNumber;
    ConversationStore conversations{dbPath};
    ImageAssetStore images{dbPath, directory.path() + "/images"};
    ModelRegistry registry{writeRegistry()};
    Live<DockOptions> network{DockOptions{}};
    Dock dock{network};
    std::int64_t now = 1000;
    LearningBacklog backlog{dbPath, [this] { return now; }};
    Live<MemoryOptions> live{MemoryOptions{}};
    Live<BotIdentity> bot{BotIdentity{}};
    const DefaultPersona persona{"source/soul.md", bot};
    Live<ChatOptions> liveChat{chatOptions()};
    UserSessionService session{registry, conversations, bot, liveChat, persona};
    MemoryHandling handling;
    std::unique_ptr<MemoryService> memory;
};

// 让第一次提取停在半路，直到放行
struct FirstExtractionPaused
{
    explicit FirstExtractionPaused(UndoWorld &world)
    {
        world.answer = [this](std::size_t number)
        {
            if (number == 1)
            {
                started = true;
                waitUntil([this] { return released.load(); });
            }
            return memoryNumber(number);
        };
    }
    bool waitUntilStarted()
    {
        return waitUntil([this] { return started.load(); });
    }
    std::atomic<bool> started{false};
    std::atomic<bool> released{false};
};
} // namespace

// ---------- 没落库、没删成 ----------

TEST(ConversationUndoTest, UndoingAnUnsavedTurnLeavesEarlierRowsMemoriesAndImagesAlone)
{
    UndoWorld world(2);
    world.start();
    world.say("我养了一只猫");
    world.say("它叫小黑");
    ASSERT_TRUE(world.waitForMemory(1));
    ASSERT_TRUE(world.images.saveBase64(kUser, "aGVsbG8=", "inbound", "", 1));

    world.sayUnsaved("没存进去的话");
    EXPECT_EQ(world.undo(), kUndone);

    EXPECT_EQ(runSql(world.dbPath, "SELECT content FROM conversations ORDER BY id;"), (Lines{"我养了一只猫", "好的", "它叫小黑", "好的"}));
    EXPECT_EQ(world.session.getUserConfig(kUser).user_chatHistory.size(), 4U);
    EXPECT_EQ(world.activeMemories(), Lines{"event.1"});
    EXPECT_TRUE(world.images.findLatest(kUser));
    EXPECT_TRUE(world.promptsUntilIdle().empty()) << "撤回的那句不能再被提取";
}

// 一轮里只有她的回答落了库：只删那一行
TEST(ConversationUndoTest, UndoingAHalfSavedTurnRemovesOnlyItsOwnRow)
{
    UndoWorld world(10);
    world.start();
    world.say("第一句");
    world.failing("INSERT", "WHEN NEW.role='user'", [&] { world.say("第二句"); });
    ASSERT_EQ(runSql(world.dbPath, "SELECT id FROM conversations;").size(), 3U);

    EXPECT_EQ(world.undo(), kUndone);

    EXPECT_EQ(runSql(world.dbPath, "SELECT content FROM conversations ORDER BY id;"), (Lines{"第一句", "好的"}));
    const Lines sent = world.promptsUntilIdle();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_TRUE(contains(sent[0], "第一句"));
    EXPECT_FALSE(contains(sent[0], "第二句"));
}

TEST(ConversationUndoTest, NothingChangesWhenTheRowsCannotBeDeleted)
{
    UndoWorld world(1);
    world.start();
    world.say("我养了一只猫");
    ASSERT_TRUE(world.waitForMemory(1));
    ASSERT_TRUE(world.images.saveBase64(kUser, "aGVsbG8=", "inbound", "", 1));

    std::string answer;
    world.failing("DELETE", "", [&] { answer = world.undo(); });

    EXPECT_NE(answer, kUndone);
    EXPECT_NE(answer, "没有上下文！");
    EXPECT_FALSE(answer.empty());
    EXPECT_EQ(world.session.getUserConfig(kUser).user_chatHistory.size(), 2U);
    EXPECT_EQ(world.activeMemories(), Lines{"event.1"});
    EXPECT_TRUE(world.images.findLatest(kUser));

    // 库好了之后再撤一次就成
    EXPECT_EQ(world.undo(), kUndone);
    EXPECT_TRUE(runSql(world.dbPath, "SELECT id FROM conversations;").empty());
    EXPECT_TRUE(world.activeMemories().empty());
    EXPECT_FALSE(world.images.findLatest(kUser));
}

// 会话库打不开时只有内存里的对话，照常能撤
TEST(ConversationUndoTest, WorksOnMemoryAloneWhenThereIsNoDatabase)
{
    UndoWorld world(10);
    ConversationStore closed(world.directory.path()); // 是个目录，打不开
    ASSERT_FALSE(closed.isOpen());
    UserSessionService session(world.registry, closed, world.bot, world.liveChat, world.persona);
    session.appendMessage(kUser, "user", "第一句");
    session.appendMessage(kUser, "assistant", "好的");
    session.appendMessage(kUser, "user", "第二句");

    EXPECT_EQ(session.removePreviousContext(kUser), kUndone);
    ASSERT_EQ(session.getUserConfig(kUser).user_chatHistory.size(), 2U);
    EXPECT_EQ(session.removePreviousContext(kUser), kUndone);
    EXPECT_EQ(session.removePreviousContext(kUser), "没有上下文！");
}

// ---------- 其余轮次照样进长期记忆：还在排队 ----------

TEST(UndoKeepsLearningTest, WaitingTurnsBeforeTheUndoneOneAreStillExtracted)
{
    for (const MemoryBatching batching : kBothBatchings)
    {
        UndoWorld world(10, batching);
        world.start();
        world.say("这边第一句");
        world.say("那边第一句", kThere);
        world.say("这边要撤回的");
        world.undo();

        const Lines sent = world.promptsUntilIdle();
        std::string all;
        for (const std::string &prompt : sent)
            all += prompt;
        EXPECT_EQ(sent.size(), batching == MemoryBatching::PerPerson ? 1U : 2U);
        EXPECT_TRUE(contains(all, "这边第一句")) << all;
        EXPECT_TRUE(contains(all, "那边第一句")) << all;
        EXPECT_FALSE(contains(all, "要撤回的")) << all;
    }
}

// 没落库的轮次没有行号，分不清先后：每次撤回都一并去掉
TEST(UndoKeepsLearningTest, WaitingTurnsThatWereNeverSavedAreDroppedByAnyUndo)
{
    UndoWorld world(10);
    world.start();
    world.say("第一句");
    world.sayUnsaved("没存进去的话");
    world.say("要撤回的");
    world.undo();

    const Lines sent = world.promptsUntilIdle();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_TRUE(contains(sent[0], "第一句")) << sent[0];
    EXPECT_FALSE(contains(sent[0], "没存进去的话")) << sent[0];
    EXPECT_FALSE(contains(sent[0], "要撤回的")) << sent[0];
}

// ---------- 正在提取 ----------

TEST(UndoKeepsLearningTest, RunningExtractionWithoutTheUndoneTurnIsKept)
{
    for (const MemoryBatching batching : kBothBatchings)
    {
        UndoWorld world(1, batching);
        FirstExtractionPaused paused(world);
        world.start();
        world.say("第一句");
        ASSERT_TRUE(paused.waitUntilStarted());
        world.say("要撤回的");
        world.undo();
        paused.released = true;

        EXPECT_TRUE(world.waitForMemory(1));
        EXPECT_TRUE(world.promptsUntilIdle().empty()) << "撤回的那句不该提取，第一句也不该再来一次";
    }
}

TEST(UndoKeepsLearningTest, RunningExtractionWithTheUndoneTurnStartsOverWithoutIt)
{
    for (const MemoryBatching batching : kBothBatchings)
    {
        UndoWorld world(2, batching);
        FirstExtractionPaused paused(world);
        world.start();
        world.say("第一句");
        world.say("要撤回的");
        ASSERT_TRUE(paused.waitUntilStarted());
        world.undo();
        paused.released = true;
        world.extractEverythingNow();

        ASSERT_TRUE(world.waitForMemory(2));
        EXPECT_EQ(world.activeMemories(), Lines{"event.2"}) << "第一次的结果里有撤回的话，不能写进去";
        const Lines sent = world.sentPrompts();
        ASSERT_EQ(sent.size(), 2U);
        EXPECT_TRUE(contains(sent[1], "第一句")) << sent[1];
        EXPECT_FALSE(contains(sent[1], "要撤回的")) << sent[1];
    }
}

// 没落库的那轮正在提取时被撤回
TEST(UndoKeepsLearningTest, RunningExtractionWithAnUnsavedUndoneTurnStartsOver)
{
    UndoWorld world(2);
    FirstExtractionPaused paused(world);
    world.start();
    world.say("第一句");
    world.sayUnsaved("没存进去的话");
    ASSERT_TRUE(paused.waitUntilStarted());
    world.undo();
    paused.released = true;
    world.extractEverythingNow();

    ASSERT_TRUE(world.waitForMemory(2));
    EXPECT_EQ(world.activeMemories(), Lines{"event.2"});
    EXPECT_FALSE(contains(world.sentPrompts().at(1), "没存进去的话"));
}

// 提取没成、正要存进积压时已经撤回了：不存
TEST(UndoKeepsLearningTest, FailedExtractionIsNotStoredAfterTheUndo)
{
    UndoWorld world(2);
    FirstExtractionPaused paused(world);
    const ExtractionPort::Answer pausing = world.answer;
    world.answer = [&pausing](std::size_t number)
    {
        const ChatResponse response = pausing(number);
        return number == 1 ? serviceDown() : response;
    };
    world.start();
    world.say("第一句");
    world.say("要撤回的");
    ASSERT_TRUE(paused.waitUntilStarted());
    world.undo();
    paused.released = true;
    world.extractEverythingNow();

    ASSERT_TRUE(world.waitForMemory(2));
    EXPECT_EQ(world.backlogSize(), 0U);
}

// ---------- 已经提取完 ----------

TEST(UndoKeepsLearningTest, ExtractedBatchIsExtractedAgainWithoutTheUndoneTurn)
{
    for (const MemoryBatching batching : kBothBatchings)
    {
        UndoWorld world(3, batching);
        world.start();
        world.say("第一句");
        world.say("第二句");
        world.say("要撤回的");
        ASSERT_TRUE(world.waitForMemory(1));
        world.undo();
        world.say("撤回之后说的");
        const Lines sent = world.waitForPrompts(2); // 读回两轮加新的一轮，正好攒够

        EXPECT_FALSE(contains(sent[1], "要撤回的")) << sent[1];
        const std::size_t first = sent[1].find("第一句");
        const std::size_t second = sent[1].find("第二句");
        const std::size_t later = sent[1].find("撤回之后说的");
        ASSERT_NE(later, std::string::npos) << sent[1];
        EXPECT_LT(first, second) << sent[1];
        EXPECT_LT(second, later) << sent[1];
        ASSERT_TRUE(world.waitForMemory(2));
        EXPECT_EQ(runSql(world.dbPath, "SELECT memory_key, origin, has_source_rows FROM memories WHERE active=1;"),
                  Lines{"event.2|" + kHere + "|1"});
    }
}

// 按会话攒批：只有被停用的那一批重新提取；别的会话还在排队的那一轮不重复、不混进来
TEST(UndoKeepsLearningTest, OnlyTheAffectedConversationIsExtractedAgain)
{
    UndoWorld world(2, MemoryBatching::PerConversation);
    world.start();
    world.say("这边第一句");
    world.say("那边第一句", kThere);
    world.say("这边要撤回的");
    ASSERT_TRUE(world.waitForMemory(1));
    world.undo();

    const Lines sent = world.promptsUntilIdle();
    ASSERT_EQ(sent.size(), 2U);
    for (const std::string &prompt : sent)
    {
        EXPECT_NE(contains(prompt, "这边第一句"), contains(prompt, "那边第一句")) << prompt;
        EXPECT_FALSE(contains(prompt, "要撤回的")) << prompt;
    }
    EXPECT_NE(sent[0], sent[1]);
}

// 停用的那一批混着几个会话（来源不明，拆分打开之前攒的）：读回来按会话分开，来源照每一行的
TEST(UndoKeepsLearningTest, MixedBatchIsReadBackIntoOneBatchPerConversation)
{
    UndoWorld world(10, MemoryBatching::PerConversation);
    {
        MemoryStore seed(world.dbPath);
        MemoryItem mixed;
        mixed.user_id = kUser;
        mixed.memory_key = "event.old";
        mixed.canonical_text = "混着两个会话的旧记忆";
        mixed.source_start_id = 1;
        mixed.source_end_id = 6;
        seed.upsert(mixed);
    }
    for (const auto &[text, origin] : {std::pair<std::string, std::string>{"这边第一句", kHere},
                                       {"那边第一句", kThere},
                                       {"这边要撤回的", kHere}})
    {
        world.session.appendMessage(kUser, "user", text, origin);
        world.session.appendMessage(kUser, "assistant", "好的", origin);
    }
    world.start();
    world.undo();

    const Lines sent = world.promptsUntilIdle();
    ASSERT_EQ(sent.size(), 2U);
    for (const std::string &prompt : sent)
        EXPECT_NE(contains(prompt, "这边第一句"), contains(prompt, "那边第一句")) << prompt;
    EXPECT_EQ(runSql(world.dbPath, "SELECT origin, source_start_id, source_end_id FROM memories WHERE active=1 ORDER BY 2;"),
              (Lines{kHere + "|1|2", kThere + "|3|4"}));
}

// 起点为 0：那一批里用户的话都没落库，配不成整轮。不能当成“从头开始”把更早的历史全读回来
TEST(UndoKeepsLearningTest, BatchWithoutAKnownStartDoesNotReadBackOlderHistory)
{
    UndoWorld world(1);
    world.start();
    world.say("很早以前的话");
    ASSERT_TRUE(world.waitForMemory(1));
    world.failing("INSERT", "WHEN NEW.role='user'", [&] { world.say("要撤回的"); });
    ASSERT_TRUE(world.waitForMemory(2));
    ASSERT_EQ(runSql(world.dbPath, "SELECT source_start_id FROM memories WHERE memory_key='event.2';"), Lines{"0"});
    world.undo();

    EXPECT_TRUE(world.promptsUntilIdle().empty());
    EXPECT_EQ(world.activeMemories(), Lines{"event.1"});
}

// 没得到回答的那句当初没进提取，读回来时也不算一轮
TEST(UndoKeepsLearningTest, UnansweredLinesAreNotReadBack)
{
    UndoWorld world(3);
    world.start();
    world.say("第一句");
    world.session.appendMessage(kUser, "user", "没人回答的话", kHere);
    world.say("第二句");
    world.say("要撤回的");
    ASSERT_TRUE(world.waitForMemory(1));
    world.undo();

    const Lines sent = world.promptsUntilIdle();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_TRUE(contains(sent[0], "第一句")) << sent[0];
    EXPECT_TRUE(contains(sent[0], "第二句")) << sent[0];
    EXPECT_FALSE(contains(sent[0], "没人回答的话")) << sent[0];
}

// 行号是借来的轮次不属于被撤回的那段对话：行号相同也各是一轮，一轮都不能少
TEST(UndoKeepsLearningTest, WaitingTurnsWithBorrowedRowsAreLeftAlone)
{
    UndoWorld world(10);
    world.start();
    world.say("第一句");
    world.say("要撤回的");
    for (const std::string text : {"借行号的甲", "借行号的乙"})
        world.memory->enqueueTurn(kUser, text, "好的", 3, 3, kThere, false);
    world.undo();

    std::string all;
    for (const std::string &prompt : world.promptsUntilIdle())
        all += prompt;
    EXPECT_TRUE(contains(all, "第一句")) << all;
    EXPECT_TRUE(contains(all, "借行号的甲")) << all;
    EXPECT_TRUE(contains(all, "借行号的乙")) << all;
    EXPECT_FALSE(contains(all, "要撤回的")) << all;
}

// ---------- 学习积压 ----------

TEST(UndoKeepsLearningTest, StoredRequestWithTheUndoneTurnIsReplacedByItsOtherTurns)
{
    for (const MemoryBatching batching : kBothBatchings)
    {
        UndoWorld world(2, batching);
        world.answer = [](std::size_t number) { return number == 1 ? serviceDown() : memoryNumber(number); };
        world.start();
        world.say("第一句");
        world.say("要撤回的");
        ASSERT_TRUE(waitUntil([&] { return world.backlogSize() == 1; }));
        world.undo();

        EXPECT_EQ(world.backlogSize(), 0U) << "原样重发会把撤回的话又记回来";
        const Lines sent = world.promptsUntilIdle();
        ASSERT_EQ(sent.size(), 1U);
        EXPECT_TRUE(contains(sent[0], "第一句")) << sent[0];
        EXPECT_FALSE(contains(sent[0], "要撤回的")) << sent[0];
    }
}

TEST(UndoKeepsLearningTest, OnlyStoredRequestsFromBeforeTheUndoneTurnSurvive)
{
    UndoWorld world(1);
    world.answer = [](std::size_t) { return serviceDown(); };
    world.start();
    world.say("第一句");
    ASSERT_TRUE(waitUntil([&] { return world.backlogSize() == 1; }));
    world.say("要撤回的");
    ASSERT_TRUE(waitUntil([&] { return world.backlogSize() == 2; }));
    world.backlog.store(MemoryService::kBacklogKind, kUser + 1, "系统", "别人的请求",
                        R"({"source_start_id":1,"source_end_id":100})");
    world.undo();

    const std::vector<LearningBacklogEntry> left = world.backlog.list(MemoryService::kBacklogKind).value();
    ASSERT_EQ(left.size(), 2U);
    EXPECT_TRUE(contains(left[0].userPrompt, "第一句"));
    EXPECT_EQ(left[1].userPrompt, "别人的请求");
    EXPECT_TRUE(world.promptsUntilIdle().empty());
}

// 存着的请求里有没落库的那轮：行号范围看不出来，也要认出来
TEST(UndoKeepsLearningTest, StoredRequestWithAnUnsavedUndoneTurnIsReplaced)
{
    UndoWorld world(2);
    world.answer = [](std::size_t number) { return number == 1 ? serviceDown() : memoryNumber(number); };
    world.start();
    world.say("第一句");
    world.sayUnsaved("没存进去的话");
    ASSERT_TRUE(waitUntil([&] { return world.backlogSize() == 1; }));
    world.undo();

    EXPECT_EQ(world.backlogSize(), 0U);
    const Lines sent = world.promptsUntilIdle();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_TRUE(contains(sent[0], "第一句")) << sent[0];
    EXPECT_FALSE(contains(sent[0], "没存进去的话")) << sent[0];
}

// 存着的两份请求范围有重叠，队列里又有更晚的一轮：放回去按先后排好，同一轮只有一份
TEST(UndoKeepsLearningTest, ReturningTurnsAreInOrderAndOnlyOnce)
{
    UndoWorld world(10);
    for (const std::string text : {"第一句", "第二句", "第三句"})
    {
        world.session.appendMessage(kUser, "user", text, kHere);
        world.session.appendMessage(kUser, "assistant", "好的", kHere);
    }
    for (const std::string rows : {R"("source_start_id":3,"source_end_id":6)", R"("source_start_id":1,"source_end_id":4)"})
        world.backlog.store(MemoryService::kBacklogKind, kUser, "系统", "存下的请求",
                            "{" + rows + R"(,"origin":"chat-here","has_unsaved_turns":true})");
    world.start();
    world.say("第四句");
    world.say("要撤回的");
    world.undo();

    const Lines sent = world.promptsUntilIdle();
    ASSERT_EQ(sent.size(), 1U);
    std::size_t previous = 0;
    for (const std::string text : {"第一句", "第二句", "第三句", "第四句"})
    {
        const std::size_t at = sent[0].find(text);
        ASSERT_NE(at, std::string::npos) << text << "\n" << sent[0];
        EXPECT_GT(at, previous) << sent[0];
        EXPECT_EQ(sent[0].find(text, at + 1), std::string::npos) << sent[0];
        previous = at;
    }
}

// 读回来的里面有正在提取、又不用作废的那一轮：不再放回队列，免得提取两遍
TEST(UndoKeepsLearningTest, TurnsBeingExtractedAreNotReturnedAgain)
{
    UndoWorld world(1);
    world.session.appendMessage(kUser, "user", "第一句", kHere);
    world.session.appendMessage(kUser, "assistant", "好的", kHere);
    world.backlog.store(MemoryService::kBacklogKind, kUser, "系统", "存下的请求",
                        R"({"source_start_id":1,"source_end_id":4,"origin":"chat-here","has_unsaved_turns":true})");
    FirstExtractionPaused paused(world);
    world.start();
    world.say("第二句");
    ASSERT_TRUE(paused.waitUntilStarted());
    world.say("要撤回的");
    world.undo();
    paused.released = true;

    world.promptsUntilIdle();
    const Lines sent = world.sentPrompts();
    ASSERT_EQ(sent.size(), 2U);
    EXPECT_TRUE(contains(sent[1], "第一句")) << sent[1];
    EXPECT_FALSE(contains(sent[1], "第二句")) << sent[1];
    EXPECT_EQ(world.activeMemories(), (Lines{"event.1", "event.2"}));
}

// 积压重发到一半时撤回：里面有撤回的话就作废，没有的照常写进去
TEST(UndoKeepsLearningTest, ReplayInProgressCountsOnlyWithoutTheUndoneTurn)
{
    for (const bool affected : {true, false})
    {
        UndoWorld world(10);
        for (const std::string text : {"第一句", "要撤回的"})
        {
            world.session.appendMessage(kUser, "user", text, kHere);
            world.session.appendMessage(kUser, "assistant", "好的", kHere);
        }
        world.backlog.store(MemoryService::kBacklogKind, kUser, "系统", "存下的请求",
                            affected ? R"({"source_start_id":1,"source_end_id":4,"origin":"chat-here"})"
                                     : R"({"source_start_id":1,"source_end_id":2,"origin":"chat-here"})");
        world.now += LearningBacklogRules::kRetryIntervalSeconds;
        FirstExtractionPaused paused(world);
        world.start();
        ASSERT_TRUE(paused.waitUntilStarted());
        world.undo();
        paused.released = true;

        const Lines sent = world.promptsUntilIdle();
        EXPECT_EQ(sent.size(), affected ? 1U : 0U);
        EXPECT_EQ(world.activeMemories(), Lines{affected ? "event.2" : "event.1"});
        EXPECT_EQ(world.backlogSize(), 0U);
    }
}

// ---------- 事实历史 ----------

// 晚写进来的那批说得更早，只进历史；它又含有被撤回的话：历史里那一版要撤，其余轮次要重新提取
TEST(UndoKeepsLearningTest, HistoryBehindAKeptFactIsWithdrawnAndItsBatchExtractedAgain)
{
    UndoWorld world(10, MemoryBatching::PerConversation);
    world.session.appendMessage(kUser, "user", "这边第一句", kHere);
    world.session.appendMessage(kUser, "assistant", "好的", kHere);
    world.session.appendMessage(kUser, "user", "那边第一句", kThere);
    world.session.appendMessage(kUser, "assistant", "好的", kThere);
    world.session.appendMessage(kUser, "user", "这边要撤回的", kHere);
    world.session.appendMessage(kUser, "assistant", "好的", kHere);
    {
        MemoryStore seed(world.dbPath);
        MemoryItem fact;
        fact.user_id = kUser;
        fact.memory_key = "preference.game";
        fact.canonical_text = "最喜欢云上牌";
        fact.subject_key = "user:self";
        fact.predicate = "favorite_game";
        fact.value_text = "云上牌";
        fact.source_start_id = 3;
        fact.source_end_id = 4;
        fact.origin = kThere;
        seed.upsert(fact);
        fact.canonical_text = "最喜欢山海棋";
        fact.value_text = "山海棋";
        fact.source_start_id = 1;
        fact.source_end_id = 6;
        fact.origin = kHere;
        seed.upsert(fact);
    }
    world.start();
    world.undo();

    EXPECT_EQ(runSql(world.dbPath, "SELECT value_text FROM memory_fact_history WHERE status!='removed';"), Lines{"云上牌"});
    const Lines sent = world.promptsUntilIdle();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_TRUE(contains(sent[0], "这边第一句")) << sent[0];
    EXPECT_FALSE(contains(sent[0], "山海棋")) << sent[0];
    EXPECT_FALSE(contains(sent[0], "要撤回的")) << sent[0];
}

// ---------- 彻底重置 ----------

// 有一样没删成就照实说，不说“全部删除”；库好了再发一次就清干净
TEST(ResetContextTest, SaysSoWhenSomethingWasNotDeleted)
{
    for (const std::string table : {"conversations", "memories", "memory_fact_history", "learning_backlog", "image_assets"})
    {
        UndoWorld world(1);
        world.start();
        world.say("第一句");
        ASSERT_TRUE(world.waitForMemory(1));
        world.backlog.store(MemoryService::kBacklogKind, kUser, "系统", "存下的请求", "{}");
        runSql(world.dbPath, "INSERT INTO memory_fact_history (user_id, memory_key, subject_key, predicate, value_text,"
                             " memory_type, canonical_text, search_text, status, created_at)"
                             " VALUES (10,'k','user:self','city','甲城','profile','甲城','甲城','active',1);"
                             "INSERT INTO image_assets (asset_id, user_id, source, local_path, mime_type, created_at)"
                             " VALUES ('a',10,'user','/none','image/png',1);");
        runSql(world.dbPath, "CREATE TRIGGER broken BEFORE DELETE ON " + table +
                                 " BEGIN SELECT RAISE(ABORT, '测试：删不掉'); END;");
        ResetContextCommand command(world.session);
        const InboundMessage message{};
        const CommandContext context{kUser, 0, "private", message};
        const auto said = [&] { return std::get<TextMessage>(command.execute(context).payload).content; };
        EXPECT_EQ(said(), "没清干净，有一部分旧内容还在。请稍后再发一次。") << table;
        EXPECT_FALSE(runSql(world.dbPath, "SELECT 1 FROM " + table + ";").empty()) << table;
        runSql(world.dbPath, "DROP TRIGGER broken;");
        EXPECT_EQ(said(), "上下文已彻底重置，对话、长期记忆与图片资源全部删除。") << table;
        EXPECT_TRUE(runSql(world.dbPath, "SELECT 1 FROM " + table + ";").empty()) << table;
    }
}
