#include <gtest/gtest.h>

#include "Affect/DecisionRecord.h"
#include "Affect/DecisionStore.h"
#include "Memory/MemoryOptions.h"
#include "Memory/MemoryService.h"
#include "Memory/MemoryStore.h"
#include "ModelApiCaller/Dock.hpp"
#include "ModelRegistry/ModelRegistry.h"
#include "Persistence/ConversationStore.h"
#include "Port/RecallTrace.h"
#include "utils/Live.h"

#include <sqlite3.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

// 可追溯（S3d，ADR-039）：一次回应拿到的条目编号怎么合并、怎么存，召回怎么报出它返回了哪些条目。
// 两条群聊路径写进执行记录的那一份在 EngagementTests 与 InboundCoalescerTests。数据都是假的

namespace
{
class TempDir
{
public:
    TempDir()
        : dir(std::filesystem::temp_directory_path() /
              ("kleinbot-traceability-" + std::to_string(reinterpret_cast<std::uintptr_t>(this))))
    {
        std::filesystem::create_directories(dir);
    }
    ~TempDir()
    {
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
    std::string path(const std::string &name) const { return (dir / name).string(); }

private:
    std::filesystem::path dir;
};

MemoryItem openMemory(std::uint64_t user, const std::string &key, const std::string &text,
                      const std::string &searchText, std::int64_t source)
{
    MemoryItem item;
    item.user_id = user;
    item.memory_key = key;
    item.memory_type = "fact";
    item.canonical_text = text;
    item.search_text = searchText;
    item.importance = 0.8;
    item.confidence = 0.9;
    item.source_start_id = source;
    item.source_end_id = source + 1;
    return item;
}

std::int64_t memoryId(const std::string &databasePath, std::uint64_t user, const std::string &key)
{
    sqlite3 *db = nullptr;
    std::int64_t id = 0;
    if (sqlite3_open(databasePath.c_str(), &db) == SQLITE_OK)
    {
        sqlite3_stmt *statement = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT id FROM memories WHERE user_id=?1 AND memory_key=?2;", -1,
                               &statement, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(statement, 1, static_cast<sqlite3_int64>(user));
            sqlite3_bind_text(statement, 2, key.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(statement) == SQLITE_ROW)
                id = sqlite3_column_int64(statement, 0);
        }
        sqlite3_finalize(statement);
    }
    sqlite3_close(db);
    return id;
}
} // namespace

// 合并：按拿到的先后接在后面，已有的（包括这一份里自己重复的）不再加
TEST(RecallTraceTest, MergeKeepsOrderAndDropsRepeats)
{
    RecallTrace trace;
    trace.knowledge = {3, 1};
    RecallTrace more;
    more.knowledge = {1, 7, 7};
    more.facts = {factRef(10, "user:self", "city"), factRef(10, "user:self", "city")};
    more.groupMessages = {42};
    trace.merge(more);
    EXPECT_EQ(trace.knowledge, (std::vector<std::int64_t>{3, 1, 7}));
    EXPECT_EQ(trace.facts, (std::vector<std::string>{"10|user:self|city"}));
    EXPECT_EQ(trace.groupMessages, (std::vector<std::int64_t>{42}));
    EXPECT_FALSE(trace.empty());
    EXPECT_TRUE(RecallTrace().empty());
}

// 存法：回复前的与工具里查到的分开放，空的那份与没有的种类不写；读回来一样
TEST(RecallTraceTest, JsonSplitsBeforeAndToolsAndOmitsEmpty)
{
    EXPECT_EQ(recallJson({}, {}), "{}");

    RecallTrace before;
    before.knowledge = {2, 5};
    before.personCards = {10001};
    before.groupCards = {20001};
    RecallTrace tools;
    tools.memories = {8};
    tools.conversations = {30, 31};
    const nlohmann::json both = nlohmann::json::parse(recallJson(before, tools));
    EXPECT_EQ(both["before"]["knowledge"], nlohmann::json::array({2, 5}));
    EXPECT_EQ(both["before"]["person_cards"], nlohmann::json::array({10001}));
    EXPECT_EQ(both["before"]["group_cards"], nlohmann::json::array({20001}));
    EXPECT_FALSE(both["before"].contains("facts")) << "没有的种类不写";
    EXPECT_EQ(both["tools"]["memories"], nlohmann::json::array({8}));

    const nlohmann::json onlyBefore = nlohmann::json::parse(recallJson(before, {}));
    EXPECT_FALSE(onlyBefore.contains("tools"));

    const RecallTrace back = RecallTrace::fromJson(both["tools"]);
    EXPECT_EQ(back.conversations, tools.conversations);
    EXPECT_EQ(back.memories, tools.memories);
    EXPECT_TRUE(RecallTrace::fromJson(nlohmann::json("坏的")).empty());
}

// 召回报出它返回了哪些条目：结构化事实、开放记忆、原始对话各记各的编号；没找到时什么也不加
TEST(TraceabilityTest, RecallReportsWhatItReturned)
{
    TempDir dir;
    const std::string databasePath = dir.path("memory.db");
    const std::string modelPath = dir.path("models.json");
    std::ofstream(modelPath) << R"({"Models":[]})";
    {
        MemoryStore seed(databasePath);
        MemoryItem city = openMemory(10, "user:self.city", "用户住在杭州", "杭州 住 城市", 1001);
        city.subject_key = "user:self";
        city.subject_type = "user";
        city.subject_name = "用户";
        city.predicate = "city";
        city.value_text = "杭州";
        seed.upsert(city);
        seed.upsert(openMemory(10, "pet.cat", "用户养了一只叫团子的猫", "团子 猫 宠物", 1003));
    }
    ConversationStore conversations(databasePath);
    const std::int64_t trip = conversations.append(10, "user", "我下周三要去成都出差", 1700000000);
    std::atomic<bool> running{true};
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network, &running);
    ModelRegistry models(modelPath);
    MemoryOptions options;
    options.enabled = true;
    options.model = "unused";
    options.idleMinutes = 60;
    Live<MemoryOptions> liveOptions(options);
    MemoryService service(databasePath, conversations, dock, models, liveOptions);

    RecallTrace trace;
    service.recall(10, {"杭州"}, 5, {{"user:self", "city", "current"}}, 0, &trace);
    EXPECT_EQ(trace.facts, (std::vector<std::string>{"10|user:self|city"}));
    EXPECT_TRUE(trace.memories.empty()) << "与事实同一条的记忆不重复列";

    service.recall(10, {"团子"}, 5, {}, 0, &trace);
    EXPECT_EQ(trace.memories, (std::vector<std::int64_t>{memoryId(databasePath, 10, "pet.cat")}));

    service.recall(10, {"成都出差"}, 5, {}, 0, &trace);
    EXPECT_EQ(trace.conversations, (std::vector<std::int64_t>{trip}));

    RecallTrace nothing;
    service.recall(10, {"量子力学"}, 5, {}, 0, &nothing);
    EXPECT_TRUE(nothing.empty());
    EXPECT_TRUE(service.recallForMessage(10, "今天天气不错", 0, &nothing).empty());
    EXPECT_TRUE(nothing.empty()) << "没有召回意图时不召回，也不记";
    service.shutdown();
}

// 执行记录存下 recall_json；S3d 之前建的执行表打开时补上这一列，旧行读出来是 "{}"
TEST(TraceabilityTest, ExecutionKeepsRecallJsonAndOldTablesGainTheColumn)
{
    TempDir dir;
    const std::string databasePath = dir.path("affect.db");
    {
        sqlite3 *db = nullptr;
        ASSERT_EQ(sqlite3_open(databasePath.c_str(), &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db,
                               "CREATE TABLE affect_executions ("
                               " execution_id TEXT PRIMARY KEY, decision_id TEXT NOT NULL,"
                               " created_at INTEGER NOT NULL, status TEXT NOT NULL,"
                               " actual_text TEXT NOT NULL DEFAULT '',"
                               " outbound_message_id TEXT NOT NULL DEFAULT '',"
                               " deviation_reason TEXT NOT NULL DEFAULT '');"
                               "INSERT INTO affect_executions (execution_id, decision_id, created_at, status)"
                               " VALUES ('exe_old', 'dec_1', 1, 'sent');",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        sqlite3_close(db);
    }
    affect::DecisionStore store(databasePath);
    ASSERT_TRUE(store.open());

    RecallTrace before;
    before.knowledge = {4};
    affect::ExecutionRecord execution;
    execution.executionId = "exe_new";
    execution.decisionId = "dec_1";
    execution.createdAt = 2;
    execution.status = "queued";
    execution.recallJson = recallJson(before, {});
    std::string error;
    ASSERT_TRUE(store.appendExecution(execution, &error)) << error;

    const std::vector<affect::ExecutionRecord> rows = store.executionsFor("dec_1");
    ASSERT_EQ(rows.size(), 2U);
    EXPECT_EQ(rows[0].recallJson, "{}");
    EXPECT_EQ(rows[1].recallJson, R"({"before":{"knowledge":[4]}})");
    ASSERT_TRUE(store.findExecution("exe_new").has_value());
    EXPECT_EQ(store.findExecution("exe_new")->recallJson, rows[1].recallJson);
}
