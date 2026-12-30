// 记忆与原始对话的来源（ADR-049）：记下来自哪个会话、行号是不是它自己的原文行；召回按来源过滤与称呼；按会话攒批。
// 会话标识、对话内容都是编的

#include <gtest/gtest.h>

#include "Action/PersonCardAction.h"
#include "ConversationScopeFixture.h"
#include "Memory/MemoryService.h"
#include "Memory/MemoryStore.h"
#include "Memory/PersonCard.h"
#include "Message/ConversationReach.h"
#include "Message/ConversationSplit.h"
#include "MessageFixture.h"
#include "Persistence/LearningBacklog.h"
#include "Tool/RecallConversationTool.h"

#include <sqlite3.h>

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

// “喜欢的游戏”这一项事实，来自某个会话；borrowed = 行号是借来的
MemoryItem favoriteGame(const std::string &value, std::int64_t start, std::int64_t end, const std::string &origin,
                        bool borrowed = false)
{
    MemoryItem item;
    item.user_id = kUser;
    item.memory_key = "preference.favorite_game";
    item.memory_type = "preference";
    item.canonical_text = "用户最喜欢的游戏是" + value;
    item.search_text = "游戏 " + value;
    item.subject_key = "user:self";
    item.subject_type = "user";
    item.subject_name = "用户本人";
    item.predicate = "favorite_game";
    item.value_text = value;
    item.source_start_id = start;
    item.source_end_id = end;
    item.origin = origin;
    item.has_source_rows = !borrowed;
    return item;
}

std::vector<StructuredFactResult> games(MemoryStore &store, const std::string &temporal)
{
    return store.searchFacts(kUser, {{"user:self", "favorite_game", temporal}}, 10);
}

Lines values(const std::vector<StructuredFactResult> &facts)
{
    Lines result;
    for (const StructuredFactResult &fact : facts)
        result.push_back(fact.value_text);
    return result;
}

ChatResponse replyWith(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.content = content;
    response.finish_reason = "stop";
    return response;
}

const std::string kExtractedGame =
    R"({"memories":[{"memory_key":"preference.favorite_game","memory_type":"preference",)"
    R"("canonical_text":"用户最喜欢的游戏是山海棋","search_text":"游戏 山海棋","subject_key":"user:self",)"
    R"("subject_type":"user","subject_name":"用户本人","predicate":"favorite_game","value_text":"山海棋"}]})";

// 回什么由用例定的假提取模型；记下每次请求（后台线程调用，带锁）
class ExtractionPort final : public LLMPort
{
public:
    using Answer = std::function<ChatResponse()>;
    ExtractionPort(std::vector<ChatRequest> &requests, std::mutex &mutex, Answer answer)
        : requests(requests), mutex(mutex), answer(std::move(answer)) {}
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        requests.push_back(request);
        return answer();
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    std::vector<ChatRequest> &requests;
    std::mutex &mutex;
    Answer answer;
};

// 一套真的 MemoryService，提取模型是假的
struct ServiceHarness
{
    explicit ServiceHarness(std::size_t batchTurns, ExtractionPort::Answer answer = [] { return replyWith(kExtractedGame); })
    {
        dock.registerStandard("Fake", std::make_unique<ExtractionPort>(requests, mutex, std::move(answer)));
        MemoryOptions options;
        options.enabled = true;
        options.model = "test-model";
        options.batchTurns = batchTurns;
        options.idleMinutes = 60;
        live.set(options);
    }
    ~ServiceHarness()
    {
        if (service)
            service->shutdown();
    }

    // 后台线程在构造时就起，所以要先摆好库里的东西再起
    MemoryService &start(MemoryBatching batching = MemoryBatching::PerPerson)
    {
        MemoryHandling handling;
        handling.batching = batching;
        return start(std::move(handling));
    }
    MemoryService &start(MemoryHandling handling)
    {
        service = std::make_unique<MemoryService>(dbPath, conversations, dock, registry, live, EndpointChainProvider{},
                                                  &backlog, noConversationId, WallClock{}, std::move(handling));
        return *service;
    }

    // 不等攒够，手上的批次都马上提取
    void extractEverythingNow()
    {
        MemoryOptions options = *live.get();
        options.idleMinutes = 0;
        live.set(options);
    }

    // 等到发出 count 次提取请求，返回每次请求里的对话原文
    Lines extractedTexts(std::size_t count)
    {
        EXPECT_TRUE(waitUntil([&] { return sentRequests().size() >= count; }));
        Lines texts;
        for (const ChatRequest &request : sentRequests())
            texts.push_back(request.history.back().content);
        return texts;
    }

    std::vector<ChatRequest> sentRequests()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return requests;
    }

    // 等后台线程做完：上限正常远用不到，只防止出错时一直卡住
    static bool waitUntil(const std::function<bool()> &done)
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

    // 事实历史是一次写入的最后一步，等到它就说明各表都写完了
    bool waitForStoredFact()
    {
        return waitUntil([this] { return !runSql(dbPath, "SELECT id FROM memory_fact_history;").empty(); });
    }

    std::string writeRegistry()
    {
        const std::string path = directory.path() + "/models.json";
        std::ofstream(path) << R"({"Models":[{"ModelName":["test-model"],"api_key":"k",)"
                               R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
        return path;
    }

    CoalesceTemporaryDirectory directory;
    const std::string dbPath = directory.path() + "/memory.db";
    std::mutex mutex;
    std::vector<ChatRequest> requests;
    ConversationStore conversations{dbPath};
    ModelRegistry registry{writeRegistry()};
    Live<DockOptions> network{DockOptions{}};
    Dock dock{network};
    LearningBacklog backlog{dbPath, [this] { return now; }};
    std::int64_t now = 1000;
    Live<MemoryOptions> live{MemoryOptions{}};
    std::unique_ptr<MemoryService> service;
};

const std::string kStoredOrigins =
    "SELECT origin, has_source_rows FROM memories "
    "UNION ALL SELECT origin, has_source_rows FROM memory_current_facts "
    "UNION ALL SELECT origin, has_source_rows FROM memory_fact_history;";
} // namespace

// 旧库：四张表都没有来源列，各有一行
TEST(MemoryOriginStoreTest, OldDatabaseGainsTheColumnsAndSurvivesRestarts)
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/old.db";
    const std::string oldWrites =
        "INSERT INTO memories (user_id, memory_key, memory_type, canonical_text, search_text, source_start_id,"
        " source_end_id, created_at, updated_at) VALUES (10,'k','preference','用户喜欢下棋','下棋',3,4,1,1);"
        "INSERT INTO memory_entities (user_id, entity_key, entity_type, canonical_name, aliases, created_at, updated_at)"
        " VALUES (10,'user:self','user','用户本人','',1,1);"
        "INSERT INTO memory_current_facts (user_id, memory_key, subject_key, predicate, value_text, memory_type,"
        " canonical_text, search_text, source_start_id, source_end_id, updated_at)"
        " VALUES (10,'k','user:self','hobby','下棋','preference','用户喜欢下棋','下棋',3,4,1);"
        "INSERT INTO memory_fact_history (user_id, memory_key, subject_key, predicate, value_text, memory_type,"
        " canonical_text, search_text, source_start_id, source_end_id, valid_from_source_id, status, created_at)"
        " VALUES (10,'k','user:self','hobby','下棋','preference','用户喜欢下棋','下棋',3,4,3,'active',1);";
    runSql(path,
           "CREATE TABLE memories (id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL,"
           " memory_key TEXT NOT NULL, memory_type TEXT NOT NULL, canonical_text TEXT NOT NULL,"
           " search_text TEXT NOT NULL, importance REAL NOT NULL DEFAULT 0.5, confidence REAL NOT NULL DEFAULT 0.5,"
           " source_start_id INTEGER NOT NULL DEFAULT 0, source_end_id INTEGER NOT NULL DEFAULT 0,"
           " active INTEGER NOT NULL DEFAULT 1, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL,"
           " UNIQUE(user_id, memory_key));"
           "CREATE TABLE memory_entities (user_id INTEGER NOT NULL, entity_key TEXT NOT NULL,"
           " entity_type TEXT NOT NULL, canonical_name TEXT NOT NULL, aliases TEXT NOT NULL DEFAULT '',"
           " created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL, PRIMARY KEY(user_id, entity_key));"
           "CREATE TABLE memory_current_facts (user_id INTEGER NOT NULL, memory_key TEXT NOT NULL,"
           " subject_key TEXT NOT NULL, predicate TEXT NOT NULL, value_text TEXT NOT NULL, memory_type TEXT NOT NULL,"
           " canonical_text TEXT NOT NULL, search_text TEXT NOT NULL, importance REAL NOT NULL DEFAULT 0.5,"
           " confidence REAL NOT NULL DEFAULT 0.5, source_start_id INTEGER NOT NULL DEFAULT 0,"
           " source_end_id INTEGER NOT NULL DEFAULT 0, updated_at INTEGER NOT NULL,"
           " active INTEGER NOT NULL DEFAULT 1, PRIMARY KEY(user_id, subject_key, predicate));"
           "CREATE TABLE memory_fact_history (id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL,"
           " memory_key TEXT NOT NULL, subject_key TEXT NOT NULL, predicate TEXT NOT NULL, value_text TEXT NOT NULL,"
           " memory_type TEXT NOT NULL, canonical_text TEXT NOT NULL, search_text TEXT NOT NULL,"
           " importance REAL NOT NULL DEFAULT 0.5, confidence REAL NOT NULL DEFAULT 0.5,"
           " source_start_id INTEGER NOT NULL DEFAULT 0, source_end_id INTEGER NOT NULL DEFAULT 0,"
           " valid_from_source_id INTEGER NOT NULL DEFAULT 0, valid_to_source_id INTEGER, status TEXT NOT NULL,"
           " created_at INTEGER NOT NULL);" + oldWrites);

    for (int start = 1; start <= 3; ++start)
    {
        MemoryStore store(path);
        ASSERT_TRUE(store.isOpen()) << "第 " << start << " 次启动";
        const std::vector<MemoryItem> memories = store.search(kUser, {"下棋"}, 5);
        ASSERT_EQ(memories.size(), 1U);
        EXPECT_EQ(memories[0].origin, "");
        EXPECT_TRUE(memories[0].has_source_rows);
        const std::vector<StructuredFactResult> facts = store.searchFacts(kUser, {{"user:self", "hobby", "timeline"}}, 5);
        ASSERT_EQ(facts.size(), 1U);
        EXPECT_EQ(facts[0].origin, "");
        EXPECT_TRUE(facts[0].has_source_rows);
    }
    EXPECT_EQ(runSql(path, kStoredOrigins), (Lines{"|1", "|1", "|1"}));
    EXPECT_EQ(runSql(path, "SELECT origin FROM memory_entities;"), Lines{""});
    // 旧程序写库都写明列名：换回旧程序后，它的写法在新库上照样成立，新列取默认值
    runSql(path, "DELETE FROM memories; DELETE FROM memory_entities; DELETE FROM memory_current_facts;"
                 "DELETE FROM memory_fact_history;" + oldWrites);
    EXPECT_EQ(runSql(path, kStoredOrigins), (Lines{"|1", "|1", "|1"}));
}

// 旧的会话表没有来源列：打开时补上，旧行算“不知道来源”，重启几次都一样；换回旧程序后它的写法照样成立
TEST(ConversationOriginTest, OldTableGainsTheColumnAndSurvivesRestarts)
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/old.db";
    const std::string oldWrite =
        "INSERT INTO conversations (user_id, role, content, timestamp) VALUES (10,'user','我喜欢下棋',1000);";
    runSql(path, "CREATE TABLE conversations (id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL,"
                 " role TEXT NOT NULL, content TEXT NOT NULL, timestamp INTEGER NOT NULL);" + oldWrite);

    for (int start = 1; start <= 3; ++start)
    {
        ConversationStore store(path);
        ASSERT_TRUE(store.isOpen()) << "第 " << start << " 次启动";
        const std::vector<TimestampedMessage> rows = store.loadAll(kUser);
        ASSERT_EQ(rows.size(), 1U);
        EXPECT_EQ(rows[0].content, "我喜欢下棋");
        EXPECT_EQ(rows[0].origin, "");
    }
    ConversationStore store(path);
    store.append(kUser, "assistant", "记住了", 1001, kHere);
    runSql(path, oldWrite);
    EXPECT_EQ(runSql(path, "SELECT content, origin FROM conversations ORDER BY id;"),
              (Lines{"我喜欢下棋|", "记住了|" + kHere, "我喜欢下棋|"}));
}

TEST(MemoryOriginStoreTest, EveryTableKeepsWhereItCameFrom)
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/memory.db";
    MemoryStore store(path);
    store.upsert(favoriteGame("山海棋", 7, 7, kHere, true));

    EXPECT_EQ(runSql(path, kStoredOrigins), (Lines{kHere + "|0", kHere + "|0", kHere + "|0"}));
    EXPECT_EQ(runSql(path, "SELECT origin FROM memory_entities;"), Lines{kHere});

    // 别处又说了一次：记忆与事实记最近那次；名字与别名是并起来的，分不清就当不知道
    store.upsert(favoriteGame("云上牌", 9, 10, kThere));
    EXPECT_EQ(runSql(path, "SELECT origin, has_source_rows FROM memories;"), Lines{kThere + "|1"});
    EXPECT_EQ(runSql(path, "SELECT value_text, origin, has_source_rows FROM memory_fact_history ORDER BY id;"),
              (Lines{"山海棋|" + kHere + "|0", "云上牌|" + kThere + "|1"}));
    EXPECT_EQ(runSql(path, "SELECT origin FROM memory_entities;"), Lines{""});
}

// 借来的行号是当时最大的那个，几轮之间会相同：相同时按写入先后
TEST(MemoryOriginStoreTest, BorrowedNumbersStillPutVersionsInOrder)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    store.upsert(favoriteGame("山海棋", 10, 11, kThere));
    store.upsert(favoriteGame("云上牌", 11, 11, kHere, true));
    store.upsert(favoriteGame("石子棋", 11, 11, kHere, true));
    store.upsert(favoriteGame("叶子牌", 12, 13, kThere));

    EXPECT_EQ(values(games(store, "earliest")), Lines{"山海棋"});
    EXPECT_EQ(values(games(store, "previous")), Lines{"石子棋"});
    EXPECT_EQ(values(games(store, "current")), Lines{"叶子牌"});

    store.deactivateBySourceFrom(kUser, 12);
    EXPECT_EQ(values(games(store, "current")), Lines{"石子棋"}) << "退回到最近的一版";
}

TEST(MemoryOriginStoreTest, UndoByNumberLeavesBorrowedNumbersAlone)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    MemoryItem borrowed = favoriteGame("山海棋", 21, 21, kHere, true);
    MemoryItem own = favoriteGame("", 20, 21, kThere);
    own.memory_key = "event.trip";
    own.canonical_text = "用户周末去钓鱼";
    own.search_text = "钓鱼";
    store.upsert(borrowed);
    store.upsert(own);

    store.deactivateBySourceFrom(kUser, 20);

    EXPECT_TRUE(store.search(kUser, {"钓鱼"}, 5).empty());
    EXPECT_EQ(store.search(kUser, {"山海棋"}, 5).size(), 1U);
    EXPECT_EQ(values(games(store, "current")), Lines{"山海棋"});
}

TEST(MemoryOriginStoreTest, RestoredValueComesBackWithItsOwnOrigin)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    store.upsert(favoriteGame("山海棋", 11, 11, kHere, true));
    store.upsert(favoriteGame("云上牌", 12, 13, kThere));

    store.deactivateBySourceFrom(kUser, 12);

    const std::vector<StructuredFactResult> restored = games(store, "current");
    ASSERT_EQ(restored.size(), 1U);
    EXPECT_EQ(restored[0].value_text, "山海棋");
    EXPECT_EQ(restored[0].origin, kHere);
    EXPECT_FALSE(restored[0].has_source_rows);
    // 再撤一次更早的，它也不受影响
    store.deactivateBySourceFrom(kUser, 1);
    EXPECT_EQ(values(games(store, "current")), Lines{"山海棋"});
}

// 当前值留下，它取代掉的旧值却出自被撤回的对话：旧值也要从历史里撤掉
TEST(MemoryOriginStoreTest, UndoAlsoWithdrawsTheOldValueBehindAKeptOne)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    store.upsert(favoriteGame("山海棋", 20, 21, kThere));
    store.upsert(favoriteGame("云上牌", 21, 21, kHere, true));

    store.deactivateBySourceFrom(kUser, 20);

    EXPECT_EQ(values(games(store, "current")), Lines{"云上牌"});
    EXPECT_EQ(values(games(store, "timeline")), Lines{"云上牌"});
}

// 同一个值先在被撤回的对话里说过、又在别处确认过：值还作数，来源换成留下的那份，撤回的原话不留
TEST(MemoryOriginStoreTest, ValueConfirmedElsewhereSurvivesTheUndoOfItsFirstMention)
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/memory.db";
    MemoryStore store(path);
    MemoryItem first = favoriteGame("山海棋", 20, 21, kThere);
    first.canonical_text = "用户小声说最喜欢山海棋";
    store.upsert(first);
    store.upsert(favoriteGame("山海棋", 21, 21, kHere, true));

    store.deactivateBySourceFrom(kUser, 20);

    const std::vector<StructuredFactResult> timeline = games(store, "timeline");
    ASSERT_EQ(timeline.size(), 1U);
    EXPECT_EQ(timeline[0].origin, kHere);
    EXPECT_FALSE(timeline[0].has_source_rows);
    EXPECT_EQ(timeline[0].canonical_text, "用户最喜欢的游戏是山海棋");
    // 之后换了值再撤回，仍能退回到它
    store.upsert(favoriteGame("云上牌", 30, 31, kThere));
    store.deactivateBySourceFrom(kUser, 30);
    EXPECT_EQ(values(games(store, "current")), Lines{"山海棋"});
}

namespace
{
constexpr CurrentValueRule kNewest = CurrentValueRule::NewestSource;

// 这一项事实的历史，按先后：值|从|到|状态
Lines factHistory(const std::string &path)
{
    return runSql(path, "SELECT value_text, valid_from_source_id, valid_to_source_id, status FROM memory_fact_history "
                        "ORDER BY valid_from_source_id, id;");
}
} // namespace

// 早说的话晚写进来：给了规则就只进历史；没给还是后写的算现在的
TEST(CurrentValueTest, OlderStatementArrivingLateOnlyEntersHistory)
{
    for (const CurrentValueRule rule : {kNewest, CurrentValueRule::LastWritten})
    {
        const bool newestWins = rule == kNewest;
        CoalesceTemporaryDirectory directory;
        const std::string path = directory.path() + "/memory.db";
        MemoryStore store(path);
        store.upsert(favoriteGame("云上牌", 20, 21, kThere), rule);
        store.upsert(favoriteGame("山海棋", 5, 5, kHere, true), rule);

        EXPECT_EQ(values(games(store, "current")), Lines{newestWins ? "云上牌" : "山海棋"});
        EXPECT_EQ(runSql(path, "SELECT canonical_text, origin FROM memories;"),
                  Lines{newestWins ? "用户最喜欢的游戏是云上牌|" + kThere : "用户最喜欢的游戏是山海棋|" + kHere});
        if (newestWins)
        {
            EXPECT_EQ(factHistory(path), (Lines{"山海棋|5|20|superseded", "云上牌|20|NULL|active"}));
            EXPECT_EQ(runSql(path, "SELECT origin, has_source_rows FROM memory_fact_history WHERE value_text='山海棋';"),
                      Lines{kHere + "|0"});
        }
    }
}

TEST(CurrentValueTest, LateStatementTakesItsPlaceBetweenItsNeighbours)
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/memory.db";
    MemoryStore store(path);
    store.upsert(favoriteGame("山海棋", 1, 2, kThere), kNewest);
    store.upsert(favoriteGame("云上牌", 20, 21, kThere), kNewest);
    store.upsert(favoriteGame("石子棋", 10, 10, kHere, true), kNewest);

    EXPECT_EQ(factHistory(path),
              (Lines{"山海棋|1|10|superseded", "石子棋|10|20|superseded", "云上牌|20|NULL|active"}));
    EXPECT_EQ(values(games(store, "previous")), Lines{"石子棋"});
    // 撤回现在的值，退回到按行号最近的一版
    store.deactivateBySourceFrom(kUser, 20);
    EXPECT_EQ(values(games(store, "current")), Lines{"石子棋"});
}

// 现在的值前后说过两次，晚到的那句夹在中间：历史仍以现在的值收尾
TEST(CurrentValueTest, LateStatementBetweenTwoMentionsOfTheCurrentValue)
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/memory.db";
    MemoryStore store(path);
    store.upsert(favoriteGame("云上牌", 3, 4, kThere), kNewest);
    store.upsert(favoriteGame("云上牌", 10, 11, kThere), kNewest);
    store.upsert(favoriteGame("山海棋", 5, 5, kHere, true), kNewest);

    EXPECT_EQ(factHistory(path),
              (Lines{"云上牌|3|5|superseded", "山海棋|5|10|superseded", "云上牌|10|NULL|active"}));
    EXPECT_EQ(values(games(store, "current")), Lines{"云上牌"});
    EXPECT_EQ(values(games(store, "previous")), Lines{"山海棋"});
}

TEST(CurrentValueTest, RepeatingAnAdjacentValueIsNotANewVersion)
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/memory.db";
    MemoryStore store(path);
    store.upsert(favoriteGame("云上牌", 20, 21, kThere), kNewest);
    store.upsert(favoriteGame("云上牌", 5, 5, kHere, true), kNewest);

    EXPECT_EQ(factHistory(path), Lines{"云上牌|20|NULL|active"});
    EXPECT_EQ(games(store, "current")[0].source_start_id, 20);
}

// 借来的行号会相同，相同时后写的算新
TEST(CurrentValueTest, EqualNumbersFallBackToWritingOrder)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    store.upsert(favoriteGame("山海棋", 7, 7, kHere, true), kNewest);
    store.upsert(favoriteGame("云上牌", 7, 7, kHere, true), kNewest);

    EXPECT_EQ(values(games(store, "current")), Lines{"云上牌"});
}

// “忘掉它”也分先后：撤不掉在它之后说的
TEST(CurrentValueTest, LateForgetRequestLeavesNewerStatementsAlone)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    const std::string key = "preference.favorite_game";
    store.upsert(favoriteGame("云上牌", 20, 21, kThere), kNewest);

    store.deactivate(kUser, key, 5);
    EXPECT_EQ(values(games(store, "current")), Lines{"云上牌"});
    EXPECT_EQ(store.search(kUser, {"云上牌"}, 5).size(), 1U);

    store.deactivate(kUser, key, 22);
    EXPECT_TRUE(games(store, "current").empty());
    store.upsert(favoriteGame("云上牌", 23, 24, kThere), kNewest);
    store.deactivate(kUser, key);
    EXPECT_TRUE(games(store, "current").empty()) << "不给行号就照旧直接撤";
}

namespace
{
// 这里把 kHere 当群、kThere 当私聊
std::optional<ConversationKind> testKindOf(const std::string &id)
{
    if (id == kHere)
        return ConversationKind::Multi;
    if (id == kThere)
        return ConversationKind::Direct;
    return std::nullopt;
}

// 已有两件事，一件在群里知道的、一件在私聊里知道的；再从 origin 那边提取一轮，返回发给提取模型的内容
std::string extractionInput(MemoryHandling handling, const std::string &origin)
{
    ServiceHarness harness(1);
    {
        MemoryStore seed(harness.dbPath);
        MemoryItem trip = favoriteGame("海边", 1, 2, kHere);
        trip.memory_key = "person:lan.city";
        trip.canonical_text = "阿岚住在海边";
        trip.search_text = "阿岚 海边";
        trip.subject_key = "person:lan";
        trip.subject_type = "person";
        trip.subject_name = "阿岚";
        trip.predicate = "city";
        seed.upsert(trip);
        MemoryItem debt = trip;
        debt.memory_key = "person:zhou.debt";
        debt.canonical_text = "阿舟欠了债";
        debt.search_text = "阿舟 欠债";
        debt.subject_key = "person:zhou";
        debt.subject_name = "阿舟";
        debt.predicate = "debt";
        debt.value_text = "欠债";
        debt.origin = kThere;
        seed.upsert(debt);
    }
    harness.start(std::move(handling)).enqueueTurn(kUser, "阿岚和阿舟周末来玩", "好呀", 5, 6, origin);
    const Lines texts = harness.extractedTexts(1);
    return texts.empty() ? std::string() : texts[0];
}
} // namespace

// 列给提取模型参考的已有记忆：群里那批看不到私聊里的事，私聊那批都看得到；没限定时谁都看得到
TEST(MemoryReferenceTest, BatchFromAGroupIsNotShownWhatWasSaidInPrivate)
{
    const std::string fromGroup = extractionInput(splitMemoryHandling(testKindOf), kHere);
    EXPECT_TRUE(contains(fromGroup, "person:lan · city：海边")) << fromGroup;
    EXPECT_TRUE(contains(fromGroup, "person:lan｜阿岚")) << fromGroup;
    EXPECT_FALSE(contains(fromGroup, "欠")) << fromGroup;
    EXPECT_FALSE(contains(fromGroup, "person:zhou")) << fromGroup;

    const std::string fromPrivate = extractionInput(splitMemoryHandling(testKindOf), kThere);
    EXPECT_TRUE(contains(fromPrivate, "person:lan · city：海边")) << fromPrivate;
    EXPECT_TRUE(contains(fromPrivate, "person:zhou · debt：欠债")) << fromPrivate;

    EXPECT_EQ(extractionInput(MemoryHandling{}, kHere), fromPrivate);
}

// 两个会话各攒各的，先说的那批可能后提取：开着时不盖掉后说的
TEST(CurrentValueTest, BatchExtractedLateDoesNotReplaceWhatWasSaidLater)
{
    const auto gameNamed = [](const std::string &name)
    {
        return replyWith(R"({"memories":[{"memory_key":"preference.favorite_game","canonical_text":"喜欢)" + name +
                         R"(","subject_key":"user:self","predicate":"favorite_game","value_text":")" + name + R"("}]})");
    };
    for (const bool split : {true, false})
    {
        int answered = 0;
        ServiceHarness harness(1, [&] { return gameNamed(++answered == 1 ? "云上牌" : "山海棋"); });
        MemoryService &service = harness.start(split ? splitMemoryHandling(testKindOf) : MemoryHandling{});
        service.enqueueTurn(kUser, "现在最喜欢云上牌", "好", 20, 21, kThere);
        ASSERT_TRUE(harness.waitForStoredFact());
        service.enqueueTurn(kUser, "最喜欢山海棋", "好", 5, 5, kHere, false);
        ASSERT_TRUE(ServiceHarness::waitUntil(
            [&] { return runSql(harness.dbPath, "SELECT id FROM memory_fact_history;").size() == 2; }));

        EXPECT_EQ(runSql(harness.dbPath, "SELECT value_text FROM memory_current_facts;"),
                  Lines{split ? "云上牌" : "山海棋"});
    }
}

TEST(MemoryOriginServiceTest, BatchFromOneConversationRemembersIt)
{
    ServiceHarness harness(2);
    MemoryService &service = harness.start();
    service.enqueueTurn(kUser, "我最近在玩山海棋", "好玩吗", 1, 2, kHere);
    service.enqueueTurn(kUser, "最喜欢它了", "记住了", 3, 4, kHere);

    ASSERT_TRUE(harness.waitForStoredFact());
    EXPECT_EQ(runSql(harness.dbPath, kStoredOrigins), (Lines{kHere + "|1", kHere + "|1", kHere + "|1"}));
    // 来源只存下来，不告诉提取模型
    const std::vector<ChatRequest> requests = harness.sentRequests();
    ASSERT_EQ(requests.size(), 1U);
    EXPECT_FALSE(contains(requests[0].system_prompt, kHere));
    ASSERT_EQ(requests[0].history.size(), 1U);
    EXPECT_FALSE(contains(requests[0].history[0].content, kHere));
}

TEST(MemoryOriginServiceTest, BatchMixingConversationsHasNoKnownOrigin)
{
    ServiceHarness harness(3);
    MemoryService &service = harness.start();
    service.enqueueTurn(kUser, "我最近在玩山海棋", "好玩吗", 1, 2, kHere);
    service.enqueueTurn(kUser, "最喜欢它了", "记住了", 3, 4, kThere);
    service.enqueueTurn(kUser, "真的", "嗯", 5, 6, kHere);

    ASSERT_TRUE(harness.waitForStoredFact());
    EXPECT_EQ(harness.sentRequests().size(), 1U) << "批次照旧按人攒";
    EXPECT_EQ(runSql(harness.dbPath, kStoredOrigins), (Lines{"|1", "|1", "|1"}));
}

// 借来的行号指向别人的一行：不拿它取证据，那一行也不算“已经被这条记忆说过”
TEST(MemoryOriginServiceTest, BorrowedNumberNeverBringsUpSomeoneElsesLine)
{
    ServiceHarness harness(10);
    const std::int64_t line = harness.conversations.append(kUser, "user", "山海棋的棋盘放在柜子里", 1000);
    MemoryStore(harness.dbPath).upsert(favoriteGame("山海棋", line, line, kHere, true));
    MemoryService &service = harness.start();

    const std::string result =
        service.recall(kUser, {"山海棋"}, 5, {{"user:self", "favorite_game", "current"}});

    EXPECT_TRUE(contains(result, "[结构化事实/current]")) << result;
    EXPECT_FALSE(contains(result, "原始对话证据")) << result;
    EXPECT_TRUE(contains(result, "[原始对话/user] 山海棋的棋盘放在柜子里")) << result;
}

TEST(MemoryOriginServiceTest, FailedBatchKeepsItsOriginInTheBacklog)
{
    ChatResponse failed;
    failed.code = 500;
    ServiceHarness harness(1, [failed] { return failed; });
    harness.start().enqueueTurn(kUser, "我最近在玩山海棋", "好玩吗", 7, 7, kHere, false);

    ASSERT_TRUE(ServiceHarness::waitUntil([&] { return !harness.backlog.list(MemoryService::kBacklogKind).empty(); }));
    const LearningBacklogEntry stored = harness.backlog.list(MemoryService::kBacklogKind).front();
    const nlohmann::json context = nlohmann::json::parse(stored.contextJson);
    EXPECT_EQ(context["origin"], kHere);
    EXPECT_EQ(context["has_source_rows"], false);
    EXPECT_FALSE(contains(stored.systemPrompt + stored.userPrompt, kHere));
}

TEST(MemoryOriginServiceTest, ReplayedBacklogWritesTheOriginItWasStoredWith)
{
    ServiceHarness harness(10);
    harness.backlog.store(MemoryService::kBacklogKind, kUser, "系统", "用户",
                          R"({"source_start_id":7,"source_end_id":7,"origin":"chat-here","has_source_rows":false})");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.start();

    ASSERT_TRUE(harness.waitForStoredFact());
    EXPECT_EQ(runSql(harness.dbPath, kStoredOrigins), (Lines{kHere + "|0", kHere + "|0", kHere + "|0"}));
}

TEST(MemoryOriginServiceTest, BacklogStoredBeforeOriginsExistedReplaysWithDefaults)
{
    ServiceHarness harness(10);
    harness.backlog.store(MemoryService::kBacklogKind, kUser, "系统", "用户",
                          R"({"source_start_id":7,"source_end_id":8})");
    harness.now += LearningBacklogRules::kRetryIntervalSeconds;
    harness.start();

    ASSERT_TRUE(harness.waitForStoredFact());
    EXPECT_EQ(runSql(harness.dbPath, kStoredOrigins), (Lines{"|1", "|1", "|1"}));
    EXPECT_EQ(runSql(harness.dbPath, "SELECT source_start_id, source_end_id FROM memories;"), Lines{"7|8"});
}

namespace
{
// 走一遍 ChatService::reply，返回它让长期记忆记下的来源
Lines originsAfterReply(const ConversationScope &scope)
{
    PrivateMessageFixture fixture;
    std::mutex mutex;
    std::vector<ChatRequest> requests;
    // 主对话与提取用的是同一个假模型：聊天那句回什么都行
    fixture.dock.registerStandard("Fake", std::make_unique<ExtractionPort>(
        requests, mutex, [] { return replyWith(kExtractedGame); }));
    MemoryOptions memory = *fixture.liveMemory.get();
    memory.enabled = true;
    memory.batchTurns = 1; // 一轮就提取，不等攒批
    fixture.liveMemory.set(memory);

    fixture.chat.reply(scope, "我最喜欢山海棋");

    const std::string path = fixture.directory.path() + "/conversation.db";
    EXPECT_TRUE(ServiceHarness::waitUntil(
        [&] { return !runSql(path, "SELECT id FROM memory_fact_history;").empty(); }));
    return runSql(path, "SELECT user_id, origin, has_source_rows FROM memories;");
}
} // namespace

TEST(MemoryOriginReplyTest, ReplyRemembersTheConversationItHappenedIn)
{
    ConversationScope scope = scopeOf(21);
    scope.id = kHere;
    EXPECT_EQ(originsAfterReply(scope), Lines{"21|" + kHere + "|1"});
}

// 她和对方说的每一行都记下是在哪个会话里说的；来源不进请求
TEST(ConversationOriginTest, BothLinesOfATurnRememberTheConversation)
{
    PrivateMessageFixture fixture;
    ConversationScope scope = scopeOf(21);
    scope.id = kHere;
    fixture.chat.reply(scope, "在吗");
    scope.id = kThere;
    fixture.chat.reply(scope, "还在吗");

    Lines origins;
    for (const TimestampedMessage &message : fixture.store.loadAll(21))
        origins.push_back(message.origin);
    EXPECT_EQ(origins, (Lines{kHere, kHere, kThere, kThere}));
    for (const ChatMessage &message : fixture.captured.back().history)
        EXPECT_FALSE(contains(message.content, "chat-")) << message.content;
}

// 历史记在别人名下：行号指向的是别人的行，对说话人来说不是自己的原文
TEST(MemoryOriginReplyTest, RowsInSomeoneElsesHistoryAreNotTheSpeakersOwn)
{
    ConversationScope scope = scopeOf(21);
    scope.id = kHere;
    scope.historyOf = 22;
    EXPECT_EQ(originsAfterReply(scope), Lines{"21|" + kHere + "|0"});
}

// 写卡片不经提取，来源由写它的那次对话给；程序自己写的建卡日期没有来源
TEST(MemoryOriginCardTest, CardSlotsRememberWhereTheyWereWritten)
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/memory.db";
    MemoryStore store(path);
    PersonCardBackend backend;
    backend.enabled = [] { return true; };
    backend.slots = [&store](std::uint64_t user) { return store.cardSlots(user); };
    backend.set = [&store](std::uint64_t user, const std::string &predicate, const std::string &value,
                           const std::string &canonical, std::int64_t source, const std::string &origin,
                           bool hasSourceRows)
    { return store.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows); };
    backend.generation = [] { return std::uint64_t{0}; };
    const Live<BotIdentity> bot{BotIdentity{}};
    PersonCards cards(backend, bot);

    cards.ensure(kUser, 1000);
    ASSERT_TRUE(cards.write(kUser, "wanted_name", "小白", 0, {7, true, kHere}).ok);

    EXPECT_EQ(runSql(path, "SELECT predicate, origin, has_source_rows FROM memory_current_facts ORDER BY predicate;"),
              (Lines{"card.first_seen||1", "card.wanted_name|" + kHere + "|1"}));
}

// 同一格重写一次，来源就换成新的那次，写的字一样也换；撤回新的那次，旧值带着它自己的来源回来
TEST(MemoryOriginCardTest, RewritingASlotTakesTheNewSource)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    const auto origin = [&store] { return store.cardSlots(kUser).at(0).origin; };
    ASSERT_TRUE(store.setCardSlot(kUser, "card.note1", "爱钓鱼", "", 5, "别处"));
    EXPECT_EQ(origin(), "别处");
    ASSERT_TRUE(store.setCardSlot(kUser, "card.note1", "爱爬山", "", 7, kHere));
    EXPECT_EQ(origin(), kHere);
    store.deactivateBySourceFrom(kUser, 7);
    EXPECT_EQ(store.cardSlots(kUser).at(0).value, "爱钓鱼");
    EXPECT_EQ(origin(), "别处");
    ASSERT_TRUE(store.setCardSlot(kUser, "card.note1", "爱钓鱼", "", 9, kHere));
    EXPECT_EQ(origin(), kHere);
}

// 没有自己的会话行的那一轮里写卡片：行号是借来的，写谁的卡都用它。排在旧值之后，撤回自己的对话带不走它
TEST(MemoryOriginCardTest, CardWrittenWithoutOwnRowsKeepsItsPlaceInHistory)
{
    ServiceHarness harness(10);
    MemoryService &service = harness.start();
    PersonCardBackend backend;
    backend.enabled = [] { return true; };
    backend.slots = [&service](std::uint64_t user) { return service.cardSlots(user); };
    backend.set = [&service](std::uint64_t user, const std::string &predicate, const std::string &value,
                             const std::string &canonical, std::int64_t source, const std::string &origin,
                             bool hasSourceRows)
    { return service.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows); };
    backend.generation = [&service] { return service.cardGeneration(); };
    const Live<BotIdentity> bot{BotIdentity{}};
    PersonCards cards(backend, bot);
    UpdatePersonCardAction action(cards);
    ActionContext own;
    own.user_id = kUser;
    own.user_message_id = 8;
    action.execute({{"slot", "wanted_name"}, {"value", "小白"}}, own);
    ActionContext borrowed;
    borrowed.user_id = kUser;
    borrowed.has_source_rows = false;
    borrowed.borrowed_source_id = 12;
    borrowed.conversation_id = kHere;
    action.execute({{"slot", "wanted_name"}, {"value", "小黑"}}, borrowed);
    action.execute({{"slot", "wanted_name"}, {"value", "阿岚"}, {"user", kUser + 1}}, borrowed);

    EXPECT_EQ(runSql(harness.dbPath, "SELECT user_id, value_text, valid_from_source_id, origin, has_source_rows "
                                     "FROM memory_fact_history ORDER BY id;"),
              (Lines{"10|小白|8||1", "10|小黑|12|" + kHere + "|0", "11|阿岚|12|" + kHere + "|0"}));
    service.removeBySourceFrom(kUser, 1);
    EXPECT_EQ(cards.load(kUser).wantedName.text, "小黑");
}

// 工具拿到的行号：历史是自己的就是这句话那一行；不是自己的，那个号只能借来排先后
TEST(MemoryOriginReplyTest, ToolsLearnWhetherTheRowIsTheSpeakersOwn)
{
    class ContextTool final : public Tool
    {
    public:
        explicit ContextTool(std::vector<ToolContext> &seen) : seen(seen) {}
        std::string name() const override { return "context_probe"; }
        std::string description() const override { return "测试用"; }
        std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
        ToolResult execute(const std::string &, const ToolContext &context) override
        {
            seen.push_back(context);
            return {"好", {}, {}, true};
        }

    private:
        std::vector<ToolContext> &seen;
    };
    PrivateMessageFixture fixture;
    std::vector<ToolContext> seen;
    fixture.tools.registerTool(std::make_unique<ContextTool>(seen));
    std::mutex mutex;
    std::vector<ChatRequest> requests;
    fixture.dock.registerStandard("Fake", std::make_unique<ExtractionPort>(requests, mutex, []
    {
        ChatResponse call = replyWith("");
        call.finish_reason = "tool_calls";
        call.tool_calls = {{"call", "context_probe", "{}"}};
        return call;
    }));

    fixture.chat.reply(scopeOf(21), "第一句");
    ConversationScope scope = scopeOf(21);
    scope.historyOf = 22;
    fixture.chat.reply(scope, "第二句");

    ASSERT_EQ(seen.size(), 2U);
    EXPECT_TRUE(seen[0].has_source_rows);
    EXPECT_EQ(seen[0].borrowed_source_id, 0);
    EXPECT_EQ(seen[0].user_message_id, 1);
    EXPECT_FALSE(seen[1].has_source_rows);
    EXPECT_EQ(seen[1].borrowed_source_id, 3);
}

namespace
{
RecallReach onlyFrom(const std::string &origin)
{
    RecallReach reach;
    reach.visible = [origin](const std::string &candidate) { return candidate == origin; };
    return reach;
}

// 看得见全部，但说得出每条从哪来
RecallReach everythingNamed()
{
    RecallReach reach;
    reach.nameOf = [](const std::string &origin) -> std::string
    {
        if (origin.empty())
            return "早前";
        return origin == kHere ? "这边" : "那边";
    };
    return reach;
}

MemoryItem openMemory(const std::string &key, const std::string &text, const std::string &origin)
{
    MemoryItem item;
    item.user_id = kUser;
    item.memory_key = key;
    item.memory_type = "event";
    item.canonical_text = text;
    item.search_text = text;
    item.origin = origin;
    return item;
}

const std::vector<StructuredFactQuery> kAskGame = {{"user:self", "favorite_game", "current"}};
} // namespace

// 不给范围时的文字逐字写在这里：以后谁改了它，就是改了发给模型的内容
TEST(RecallReachTest, WithoutAReachTheTextIsExactlyWhatItWas)
{
    ServiceHarness harness(10);
    const std::int64_t asked = harness.conversations.append(kUser, "user", "最喜欢山海棋", 1000);
    const std::int64_t answered = harness.conversations.append(kUser, "assistant", "记住了", 1001);
    harness.conversations.append(kUser, "user", "晚饭吃面", 1002);
    harness.conversations.append(kUser, "user", "山海棋的棋盘买好了", 1003);
    {
        MemoryStore seed(harness.dbPath);
        seed.upsert(favoriteGame("山海棋", asked, answered, kHere));
        MemoryItem trip = openMemory("event.match", "用户参加过山海棋比赛", kThere);
        seed.upsert(trip);
    }
    MemoryService &service = harness.start();

    const std::string expected =
        "按相关性排序的记忆与原始历史：\n"
        "- [结构化事实/current] 用户本人 (user:self).favorite_game = 山海棋\n"
        "  原始对话证据：\n"
        "  [user] 最喜欢山海棋\n"
        "  [assistant] 记住了\n"
        "  [user] 晚饭吃面\n"
        "- [长期记忆/event] 用户参加过山海棋比赛\n"
        "- [原始对话/user] 山海棋的棋盘买好了\n";
    EXPECT_EQ(service.recall(kUser, {"山海棋"}, 5, kAskGame), expected);
    EXPECT_EQ(service.recall(kUser, {"山海棋"}, 5, kAskGame, 0, nullptr, RecallReach{}), expected);
}

TEST(RecallReachTest, WhatIsOutOfReachShowsUpNowhere)
{
    ServiceHarness harness(10);
    const std::int64_t line = harness.conversations.append(kUser, "user", "山海棋输了好多钱", 1000);
    std::int64_t visibleId = 0;
    {
        MemoryStore seed(harness.dbPath);
        seed.upsert(favoriteGame("云上牌", line, line, kThere));
        seed.upsert(openMemory("event.debt", "用户因为山海棋欠了债", kThere));
        MemoryItem visible = openMemory("event.match", "用户参加过山海棋比赛", kHere);
        visible.source_start_id = line;
        visible.source_end_id = line;
        seed.upsert(visible);
        for (const MemoryItem &item : seed.search(kUser, {"比赛"}, 5))
            visibleId = item.id;
    }
    MemoryService &service = harness.start();

    RecallTrace trace;
    const std::string result = service.recall(kUser, {"山海棋"}, 5, kAskGame, 0, &trace, onlyFrom(kHere));

    // 那一行不知道来源，这里够不着：它既不单独出现，也不作为证据附在可见的记忆下面
    EXPECT_EQ(result, "按相关性排序的记忆与原始历史：\n- [长期记忆/event] 用户参加过山海棋比赛\n");
    EXPECT_EQ(trace.memories, std::vector<std::int64_t>{visibleId});
    EXPECT_TRUE(trace.facts.empty());
    EXPECT_TRUE(trace.conversations.empty());
}

TEST(RecallReachTest, WhatIsOutOfReachDoesNotCrowdOutTheRest)
{
    CoalesceTemporaryDirectory directory;
    std::int64_t now = 1000;
    MemoryStore store(directory.path() + "/memory.db", [&now] { return now; });
    store.upsert(openMemory("event.match", "用户参加过山海棋比赛", kHere));
    // 每个检索词只看最近的几十条：够不着的比这还多，而且都更新
    for (int index = 0; index < 100; ++index)
    {
        ++now;
        store.upsert(openMemory("event.other" + std::to_string(index), "用户又提到山海棋", kThere));
    }

    const std::vector<MemoryItem> found = store.search(kUser, {"山海棋"}, 1, onlyFrom(kHere));
    ASSERT_EQ(found.size(), 1U);
    EXPECT_EQ(found[0].memory_key, "event.match");
}

TEST(RecallReachTest, FactVersionsOutOfReachDoNotCountAsVersions)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    store.upsert(favoriteGame("石子棋", 1, 2, kThere));
    store.upsert(favoriteGame("山海棋", 3, 4, kHere));
    store.upsert(favoriteGame("叶子牌", 5, 6, kThere));
    store.upsert(favoriteGame("云上牌", 7, 8, kHere));
    const auto visible = [&store](const std::string &temporal)
    { return values(store.searchFacts(kUser, {{"user:self", "favorite_game", temporal}}, 10, onlyFrom(kHere))); };

    EXPECT_EQ(visible("earliest"), Lines{"山海棋"});
    EXPECT_EQ(visible("previous"), Lines{"山海棋"});
    EXPECT_EQ(visible("current"), Lines{"云上牌"});
    EXPECT_EQ(visible("timeline").size(), 2U);
}

// 实体的名字与别名也是说出来的内容：够不着时不拿来展开查询，事实里也只剩 subject_key
TEST(RecallReachTest, NamesLearnedOutOfReachStayThere)
{
    CoalesceTemporaryDirectory directory;
    MemoryStore store(directory.path() + "/memory.db");
    MemoryItem city = favoriteGame("海边", 1, 2, kHere);
    city.memory_key = "person:lan.city";
    city.canonical_text = "住在海边";
    city.search_text = "城市 住 海边";
    city.subject_key = "person:lan";
    city.subject_type = "person";
    city.subject_name = "阿岚";
    city.predicate = "city";
    store.upsert(city);
    MemoryItem nickname = city;
    nickname.memory_key = "person:lan.pet";
    nickname.predicate = "pet";
    nickname.value_text = "猫";
    nickname.canonical_text = "养猫";
    nickname.subject_name = "前任阿岚";
    nickname.subject_aliases = {"小岚岚"};
    nickname.origin = kThere;
    store.upsert(nickname);

    EXPECT_FALSE(store.aliasExpansions(kUser, {"小岚岚"}, 8).empty());
    EXPECT_TRUE(store.aliasExpansions(kUser, {"小岚岚"}, 8, onlyFrom(kHere)).empty());
    const std::vector<StructuredFactResult> facts =
        store.searchFacts(kUser, {{"person:lan", "city", "current"}}, 5, onlyFrom(kHere));
    ASSERT_EQ(facts.size(), 1U);
    EXPECT_EQ(facts[0].subject_name, "person:lan");
    EXPECT_EQ(facts[0].subject_aliases, "");
    // 只凭够不着的别名认不出这个人，也就不会因此去召回
    EXPECT_FALSE(store.planFactQueries(kUser, "小岚岚住在哪里").empty());
    EXPECT_TRUE(store.planFactQueries(kUser, "小岚岚住在哪里", 5, onlyFrom(kHere)).empty());
}

TEST(RecallReachTest, FactOutOfReachDoesNotTriggerAutomaticRecall)
{
    ServiceHarness harness(10);
    {
        MemoryStore seed(harness.dbPath);
        seed.upsert(favoriteGame("云上牌", 1, 2, kThere));
        seed.upsert(openMemory("event.match", "用户参加过游戏比赛", kHere));
    }
    MemoryService &service = harness.start();
    const std::string question = "我最喜欢的游戏是什么";

    EXPECT_TRUE(contains(service.recallForMessage(kUser, question), "云上牌"));
    RecallTrace trace;
    EXPECT_EQ(service.recallForMessage(kUser, question, 0, &trace, onlyFrom(kHere)), "");
    EXPECT_TRUE(trace.empty());
}

TEST(RecallReachTest, EveryEntrySaysWhereItCameFromWhenNamesAreGiven)
{
    ServiceHarness harness(10);
    const std::int64_t asked = harness.conversations.append(kUser, "user", "最喜欢山海棋", 1000, kHere);
    harness.conversations.append(kUser, "user", "晚饭吃面", 1001, kThere);
    harness.conversations.append(kUser, "user", "山海棋的棋盘买好了", 1002);
    {
        MemoryStore seed(harness.dbPath);
        seed.upsert(favoriteGame("山海棋", asked, asked, kHere));
        seed.upsert(openMemory("event.match", "用户参加过山海棋比赛", kThere));
    }
    MemoryService &service = harness.start();

    EXPECT_EQ(service.recall(kUser, {"山海棋"}, 5, kAskGame, 0, nullptr, everythingNamed()),
              "按相关性排序的记忆与原始历史：\n"
              "- [结构化事实/current｜来自：这边] 用户本人 (user:self).favorite_game = 山海棋\n"
              "  原始对话证据：\n"
              "  [user｜来自：这边] 最喜欢山海棋\n"
              "  [user｜来自：那边] 晚饭吃面\n"
              "- [长期记忆/event｜来自：那边] 用户参加过山海棋比赛\n"
              "- [原始对话/user｜来自：早前] 山海棋的棋盘买好了\n");
}

// 证据前后各多取的一行可能是别处说的：每行按它自己的来源决定给不给
TEST(RecallReachTest, EvidenceIsCheckedLineByLine)
{
    ServiceHarness harness(10);
    harness.conversations.append(kUser, "assistant", "欠的钱还了吗", 1000, kThere);
    const std::int64_t asked = harness.conversations.append(kUser, "user", "最喜欢下山海棋", 1001, kHere);
    harness.conversations.append(kUser, "assistant", "记住了", 1002, kHere);
    harness.conversations.append(kUser, "user", "晚饭吃面", 1003);
    {
        MemoryStore seed(harness.dbPath);
        MemoryItem match = openMemory("event.match", "用户参加过山海棋比赛", kHere);
        match.source_start_id = asked;
        match.source_end_id = asked + 1;
        seed.upsert(match);
    }
    MemoryService &service = harness.start();

    EXPECT_EQ(service.recall(kUser, {"山海棋"}, 5, {}, 0, nullptr, onlyFrom(kHere)),
              "按相关性排序的记忆与原始历史：\n"
              "- [长期记忆/event] 用户参加过山海棋比赛\n"
              "  原始对话证据：\n"
              "  [user] 最喜欢下山海棋\n"
              "  [assistant] 记住了\n");
}

// 单独出现的原话也按自己的来源算；够不着的再多也不占名额
TEST(RecallReachTest, RawLinesGoByTheirOwnOrigin)
{
    ServiceHarness harness(10);
    harness.conversations.append(kUser, "user", "这边说过山海棋", 1000, kHere);
    harness.conversations.append(kUser, "user", "早前说过山海棋", 1001);
    for (int index = 0; index < 100; ++index)
        harness.conversations.append(kUser, "user", "那边又说山海棋", 1002 + index, kThere);
    MemoryService &service = harness.start();

    EXPECT_EQ(service.recall(kUser, {"山海棋"}, 1, {}, 0, nullptr, onlyFrom(kHere)),
              "按相关性排序的记忆与原始历史：\n- [原始对话/user] 这边说过山海棋\n");
}

// 工具够得着哪里由调用方定，模型填什么参数都改不了
TEST(RecallReachTest, ToolArgumentsCannotWidenTheReach)
{
    ServiceHarness harness(10);
    MemoryStore(harness.dbPath).upsert(openMemory("event.debt", "用户因为山海棋欠了债", kThere));
    RecallConversationTool tool(harness.start());
    ToolContext context;
    context.user_id = kUser;

    EXPECT_TRUE(contains(tool.execute(R"({"queries":["山海棋"]})", context).model_content, "欠了债"));
    context.recall_reach = onlyFrom(kHere);
    const ToolResult limited = tool.execute(
        R"({"queries":["山海棋"],"recall_reach":"all","reach":["chat-there"],"origin":"chat-there","visible":true,)"
        R"("user_id":10,"conversation_id":"chat-there"})", context);
    EXPECT_FALSE(contains(limited.model_content, "欠了债")) << limited.model_content;
    EXPECT_TRUE(limited.recalled.empty());
    const nlohmann::json properties = nlohmann::json::parse(tool.parametersSchema())["properties"];
    EXPECT_EQ(properties.size(), 3U) << "只有 queries、fact_queries、limit";
}

// 回复前自动带上的，与她自己用工具去查的，各用各的范围
TEST(RecallReachTest, ReplyUsesOneReachForAutomaticRecallAndAnotherForTheTool)
{
    PrivateMessageFixture fixture;
    MemoryOptions memory = *fixture.liveMemory.get();
    memory.enabled = true;
    fixture.liveMemory.set(memory);
    fixture.tools.registerTool(std::make_unique<RecallConversationTool>(fixture.memory));
    {
        MemoryStore seed(fixture.directory.path() + "/conversation.db");
        seed.upsert(openMemory("event.match", "用户参加过山海棋比赛", kHere));
        seed.upsert(openMemory("event.debt", "用户因为山海棋欠了债", kThere));
    }
    std::mutex mutex;
    std::vector<ChatRequest> requests;
    fixture.dock.registerStandard("Fake", std::make_unique<ExtractionPort>(requests, mutex, [&requests]
    {
        if (requests.size() > 1)
            return replyWith("想起来了");
        ChatResponse call = replyWith("");
        call.finish_reason = "tool_calls";
        call.tool_calls = {{"call", KleinRecallConversationToolName, R"({"queries":["山海棋"]})"}};
        return call;
    }));
    ConversationScope scope = scopeOf(kUser);
    scope.automaticReach = onlyFrom(kHere);
    scope.toolReach = everythingNamed();

    const ChatReply reply = fixture.chat.reply(scope, "我以前说过山海棋的事吗");

    ASSERT_EQ(requests.size(), 2U);
    const std::string &question = requests[0].history.back().content;
    EXPECT_TRUE(contains(question, "山海棋比赛")) << question;
    EXPECT_FALSE(contains(question, "欠了债")) << question;
    EXPECT_FALSE(contains(question, "来自：")) << question;
    const std::string &toolResult = requests[1].history.back().content;
    EXPECT_TRUE(contains(toolResult, "[长期记忆/event｜来自：那边] 用户因为山海棋欠了债")) << toolResult;
    EXPECT_EQ(reply.recalled.memories.size(), 1U);
    EXPECT_EQ(reply.toolRecalled.memories.size(), 2U);
}

TEST(ConversationSplitTest, StaysOffUntilTheSplitIsFinished)
{
    EXPECT_FALSE(kConversationSplitEnabled) << "打开它会改变她的行为，要部署者点头";
}

TEST(MemoryBatchingTest, EachConversationFillsItsOwnBatch)
{
    ServiceHarness harness(2);
    MemoryService &service = harness.start(MemoryBatching::PerConversation);
    service.enqueueTurn(kUser, "这边第一句", "好的", 1, 2, kHere);
    service.enqueueTurn(kUser, "那边第一句", "好的", 3, 4, kThere);
    service.enqueueTurn(kUser, "这边第二句", "好的", 5, 6, kHere);

    ASSERT_TRUE(harness.waitForStoredFact());
    const Lines first = harness.extractedTexts(1);
    ASSERT_EQ(first.size(), 1U) << "那边只有一句，还没攒够";
    EXPECT_TRUE(contains(first[0], "这边第一句")) << first[0];
    EXPECT_TRUE(contains(first[0], "这边第二句")) << first[0];
    EXPECT_FALSE(contains(first[0], "那边第一句")) << first[0];
    EXPECT_EQ(runSql(harness.dbPath, "SELECT origin FROM memories;"), Lines{kHere});

    // 闲置到点时，没攒够的那边也照样提取
    harness.extractEverythingNow();
    const Lines both = harness.extractedTexts(2);
    ASSERT_EQ(both.size(), 2U);
    EXPECT_TRUE(contains(both[1], "那边第一句")) << both[1];
    EXPECT_TRUE(ServiceHarness::waitUntil(
        [&] { return runSql(harness.dbPath, "SELECT origin FROM memories;") == Lines{kThere}; }));
}

TEST(MemoryBatchingTest, ResetDropsWaitingTurnsOfEveryConversation)
{
    ServiceHarness harness(10);
    MemoryService &service = harness.start(MemoryBatching::PerConversation);
    service.enqueueTurn(kUser, "重置前这边", "好的", 1, 2, kHere);
    service.enqueueTurn(kUser, "重置前那边", "好的", 3, 4, kThere);
    service.enqueueTurn(kUser, "重置前借来的", "好的", 4, 4, kThere, false);

    service.clearUser(kUser);
    service.enqueueTurn(kUser, "重置后这边", "好的", 5, 6, kHere);
    service.enqueueTurn(kUser, "重置后那边", "好的", 7, 8, kThere);
    harness.extractEverythingNow();

    const Lines texts = harness.extractedTexts(2);
    ASSERT_EQ(texts.size(), 2U);
    for (const std::string &text : texts)
        EXPECT_FALSE(contains(text, "重置前")) << text;
}

// 撤回按行号算：行号是借来的轮次不是被撤回的那段对话，还在排队的也要留下
TEST(MemoryBatchingTest, UndoDropsOnlyWaitingTurnsWithTheirOwnRows)
{
    for (const MemoryBatching batching : {MemoryBatching::PerPerson, MemoryBatching::PerConversation})
    {
        ServiceHarness harness(10);
        MemoryService &service = harness.start(batching);
        service.enqueueTurn(kUser, "要撤回的话", "好的", 1, 2, kThere);
        service.enqueueTurn(kUser, "别处说的话", "好的", 2, 2, kHere, false);

        service.removeBySourceFrom(kUser, 1);
        harness.extractEverythingNow();

        ASSERT_TRUE(harness.waitForStoredFact());
        const Lines texts = harness.extractedTexts(1);
        ASSERT_EQ(texts.size(), 1U);
        EXPECT_TRUE(contains(texts[0], "别处说的话")) << texts[0];
        EXPECT_FALSE(contains(texts[0], "要撤回的话")) << texts[0];
        EXPECT_EQ(runSql(harness.dbPath, "SELECT origin, has_source_rows FROM memories;"), Lines{kHere + "|0"});
    }
}

namespace
{
// 提取进行到一半时做一件事（撤回或重置），返回这一批最后写进库的条数
std::size_t storedWhenInterrupted(bool hasSourceRows, const std::function<void(MemoryService &)> &interrupt)
{
    std::atomic<bool> extracting{false};
    std::atomic<bool> interrupted{false};
    ServiceHarness harness(1, [&]
    {
        // 只拦第一批；第二批用来确认第一批已经处理完
        if (!extracting.exchange(true))
            ServiceHarness::waitUntil([&] { return interrupted.load(); });
        else
            return replyWith(R"({"memories":[{"memory_key":"event.done","canonical_text":"第二批写完了"}]})");
        return replyWith(kExtractedGame);
    });
    MemoryService &service = harness.start(MemoryBatching::PerConversation);
    service.enqueueTurn(kUser, "我最喜欢山海棋", "记住了", 5, 5, kHere, hasSourceRows);
    EXPECT_TRUE(ServiceHarness::waitUntil([&] { return extracting.load(); }));

    interrupt(service);
    interrupted = true;
    service.enqueueTurn(kUser, "第二批", "好的", 9, 10, kHere);
    EXPECT_TRUE(ServiceHarness::waitUntil(
        [&] { return !runSql(harness.dbPath, "SELECT id FROM memories WHERE memory_key='event.done';").empty(); }));
    return runSql(harness.dbPath, "SELECT id FROM memories WHERE memory_key='preference.favorite_game';").size();
}
} // namespace

TEST(MemoryBatchingTest, InterruptedExtractionIsDroppedOnlyWhenItIsAffected)
{
    const auto undo = [](MemoryService &service) { service.removeBySourceFrom(kUser, 5); };
    const auto reset = [](MemoryService &service) { service.clearUser(kUser); };
    EXPECT_EQ(storedWhenInterrupted(true, undo), 0U);
    EXPECT_EQ(storedWhenInterrupted(false, undo), 1U) << "不是被撤回的那段对话";
    EXPECT_EQ(storedWhenInterrupted(true, reset), 0U);
    EXPECT_EQ(storedWhenInterrupted(false, reset), 0U) << "重置让这个人的全部作废";
}

TEST(MemoryBatchingTest, ShutdownDiscardsWaitingTurnsOfEveryConversation)
{
    ServiceHarness harness(10);
    MemoryService &service = harness.start(MemoryBatching::PerConversation);
    service.enqueueTurn(kUser, "这边第一句", "好的", 1, 2, kHere);
    service.enqueueTurn(kUser, "那边第一句", "好的", 3, 4, kThere);
    service.shutdown();
    EXPECT_TRUE(harness.sentRequests().empty());
    EXPECT_TRUE(harness.backlog.list(MemoryService::kBacklogKind).empty());
}
