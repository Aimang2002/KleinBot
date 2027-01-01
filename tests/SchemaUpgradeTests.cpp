// 表结构的版本与升级（ADR-057）：全部模块开同一个文件，各记各的版本
#include <gtest/gtest.h>

#include "Affect/DecisionStore.h"
#include "Affect/KnowledgeLedger.h"
#include "Asset/ImageAssetStore.h"
#include "Memory/MemoryStore.h"
#include "Perception/GroupContextStore.h"
#include "Perception/GroupListService.h"
#include "Persistence/ConversationStore.h"
#include "Persistence/LearningBacklog.h"
#include "Persistence/ModelUsageStore.h"
#include "Persistence/ReminderStore.h"
#include "Persistence/SchemaUpgrade.h"
#include "Persistence/SqliteStatement.h"
#include "FakeJoinedGroups.h"
#include "TestTempPath.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <sqlite3.h>
#include <string>
#include <thread>
#include <vector>

namespace
{
// 有版本号之前的程序建出来的全部表与索引，由当时的代码导出：类型|名字|定义，按类型与名字排。
// 每个模块的第 1 版必须与它一字不差。以后给某个模块接了新的步骤，差别写在断言里，不改这份清单
const std::vector<std::string> kSchemaBeforeVersions = {
    "index|idx_affect_decisions_group_time|CREATE INDEX idx_affect_decisions_group_time ON affect_decisions(group_id, created_at)",
    "index|idx_affect_executions_decision|CREATE INDEX idx_affect_executions_decision ON affect_executions(decision_id)",
    "index|idx_affect_feedback_decision|CREATE INDEX idx_affect_feedback_decision ON affect_feedback(decision_id)",
    "index|idx_affect_knowledge_history_entry|CREATE INDEX idx_affect_knowledge_history_entry ON affect_knowledge_history(knowledge_id, id)",
    "index|idx_affect_knowledge_history_run|CREATE INDEX idx_affect_knowledge_history_run ON affect_knowledge_history(run_id)",
    "index|idx_affect_knowledge_scope|CREATE INDEX idx_affect_knowledge_scope ON affect_knowledge(scope_group, scope_user, status)",
    "index|idx_group_image_assets_user_time|CREATE INDEX idx_group_image_assets_user_time ON group_image_assets(user_id, created_at DESC)",
    "index|idx_group_messages_group|CREATE INDEX idx_group_messages_group ON group_messages(group_id, seq)",
    "index|idx_image_assets_user_time|CREATE INDEX idx_image_assets_user_time ON image_assets(user_id, created_at DESC)",
    "index|idx_learning_backlog_due|CREATE INDEX idx_learning_backlog_due ON learning_backlog(kind, retry_after)",
    "index|idx_learning_backlog_owner|CREATE INDEX idx_learning_backlog_owner ON learning_backlog(kind, owner)",
    "index|idx_memories_user_active|CREATE INDEX idx_memories_user_active ON memories(user_id, active, updated_at)",
    "index|idx_memory_current_fact_lookup|"
    "CREATE INDEX idx_memory_current_fact_lookup ON memory_current_facts(user_id, subject_key, "
    "predicate, active)",
    "index|idx_memory_fact_history_lookup|"
    "CREATE INDEX idx_memory_fact_history_lookup ON memory_fact_history(user_id, subject_key, "
    "predicate, valid_from_source_id)",
    "index|idx_model_calls_conversation|CREATE INDEX idx_model_calls_conversation ON model_calls(conversation_id, called_at)",
    "index|idx_reminders_due|CREATE INDEX idx_reminders_due ON reminders(trigger_at)",
    "index|idx_reminders_user|CREATE INDEX idx_reminders_user ON reminders(user_id, trigger_at)",
    "index|idx_user_time|CREATE INDEX idx_user_time ON conversations(user_id, timestamp)",
    "index|sqlite_autoindex_affect_decisions_1|",
    "index|sqlite_autoindex_affect_executions_1|",
    "index|sqlite_autoindex_affect_feedback_1|",
    "index|sqlite_autoindex_affect_knowledge_1|",
    "index|sqlite_autoindex_affinity_1|",
    "index|sqlite_autoindex_group_image_assets_1|",
    "index|sqlite_autoindex_image_assets_1|",
    "index|sqlite_autoindex_memories_1|",
    "index|sqlite_autoindex_memory_current_facts_1|",
    "index|sqlite_autoindex_memory_entities_1|",
    "index|sqlite_autoindex_model_usage_1|",
    "index|sqlite_autoindex_perception_meta_1|",
    "table|affect_decisions|"
    "CREATE TABLE affect_decisions ( decision_id TEXT PRIMARY KEY, created_at INTEGER NOT NULL, "
    "source TEXT NOT NULL, group_id INTEGER NOT NULL DEFAULT 0, user_id INTEGER NOT NULL DEFAULT 0, "
    "trigger_message_id TEXT NOT NULL DEFAULT '', plan_json TEXT NOT NULL, "
    "policy_version TEXT NOT NULL DEFAULT '', plan_version TEXT NOT NULL DEFAULT '', "
    "state_json TEXT NOT NULL DEFAULT '{}', fallback_reason TEXT NOT NULL DEFAULT '')",
    "table|affect_executions|"
    "CREATE TABLE affect_executions ( execution_id TEXT PRIMARY KEY, decision_id TEXT NOT NULL, "
    "created_at INTEGER NOT NULL, status TEXT NOT NULL, actual_text TEXT NOT NULL DEFAULT '', "
    "outbound_message_id TEXT NOT NULL DEFAULT '', deviation_reason TEXT NOT NULL DEFAULT '', "
    "recall_json TEXT NOT NULL DEFAULT '{}')",
    "table|affect_feedback|"
    "CREATE TABLE affect_feedback ( feedback_id TEXT PRIMARY KEY, decision_id TEXT NOT NULL, "
    "created_at INTEGER NOT NULL, source TEXT NOT NULL, status TEXT NOT NULL, "
    "confidence REAL NOT NULL DEFAULT 0, evidence_json TEXT NOT NULL DEFAULT '{}')",
    "table|affect_knowledge|"
    "CREATE TABLE affect_knowledge ( id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL, "
    "scope_group INTEGER NOT NULL DEFAULT 0, scope_user INTEGER NOT NULL DEFAULT 0, "
    "key TEXT NOT NULL, text TEXT NOT NULL, search_text TEXT NOT NULL DEFAULT '', "
    "strength REAL NOT NULL, status TEXT NOT NULL, version INTEGER NOT NULL, "
    "created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL, last_confirmed_at INTEGER NOT NULL, "
    "UNIQUE(kind, scope_group, scope_user, key))",
    "table|affect_knowledge_history|"
    "CREATE TABLE affect_knowledge_history ( id INTEGER PRIMARY KEY AUTOINCREMENT, "
    "knowledge_id INTEGER NOT NULL, version INTEGER NOT NULL, text TEXT NOT NULL, "
    "search_text TEXT NOT NULL DEFAULT '', strength REAL NOT NULL, status TEXT NOT NULL, "
    "change TEXT NOT NULL, origin TEXT NOT NULL, evidence_json TEXT NOT NULL DEFAULT '{}', "
    "run_id TEXT NOT NULL DEFAULT '', created_at INTEGER NOT NULL)",
    "table|affinity|"
    "CREATE TABLE affinity ( user_id INTEGER NOT NULL, group_id INTEGER NOT NULL, "
    "observed_count INTEGER NOT NULL DEFAULT 0, interaction_count INTEGER NOT NULL DEFAULT 0, "
    "last_seen_ts INTEGER NOT NULL, PRIMARY KEY (user_id, group_id))",
    "table|context_state|"
    "CREATE TABLE context_state ( user_id INTEGER PRIMARY KEY, "
    "context_start_id INTEGER NOT NULL DEFAULT 0)",
    "table|conversations|"
    "CREATE TABLE conversations ( id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL, "
    "role TEXT NOT NULL, content TEXT NOT NULL, timestamp INTEGER NOT NULL, "
    "origin TEXT NOT NULL DEFAULT '')",
    "table|engagement_cold|"
    "CREATE TABLE engagement_cold ( group_id INTEGER PRIMARY KEY, "
    "hourly_ema REAL NOT NULL DEFAULT -1, armed_ts INTEGER NOT NULL DEFAULT 0, "
    "day_anchor INTEGER NOT NULL DEFAULT 0, cold_today INTEGER NOT NULL DEFAULT 0, "
    "cooldown_until INTEGER NOT NULL DEFAULT 0)",
    "table|group_cache|"
    "CREATE TABLE group_cache ( group_id INTEGER PRIMARY KEY, name TEXT NOT NULL DEFAULT '', "
    "member_count INTEGER NOT NULL DEFAULT 0, avatar_url TEXT NOT NULL DEFAULT '', "
    "monitored INTEGER NOT NULL DEFAULT 0, refreshed_ts INTEGER NOT NULL DEFAULT 0)",
    "table|group_image_assets|"
    "CREATE TABLE group_image_assets ( asset_id TEXT PRIMARY KEY, user_id INTEGER NOT NULL, "
    "source TEXT NOT NULL, local_path TEXT NOT NULL, mime_type TEXT NOT NULL, "
    "prompt TEXT NOT NULL DEFAULT '', source_message_id INTEGER NOT NULL DEFAULT 0, "
    "created_at INTEGER NOT NULL)",
    "table|group_messages|"
    "CREATE TABLE group_messages ( seq INTEGER PRIMARY KEY, group_id INTEGER NOT NULL, "
    "user_id INTEGER NOT NULL, nickname TEXT NOT NULL, text TEXT NOT NULL, ts INTEGER NOT NULL, "
    "mentions_bot INTEGER NOT NULL DEFAULT 0, is_self INTEGER NOT NULL DEFAULT 0, "
    "message_id TEXT NOT NULL DEFAULT '', reply_to_message_id TEXT NOT NULL DEFAULT '')",
    "table|image_assets|"
    "CREATE TABLE image_assets ( asset_id TEXT PRIMARY KEY, user_id INTEGER NOT NULL, "
    "source TEXT NOT NULL, local_path TEXT NOT NULL, mime_type TEXT NOT NULL, "
    "prompt TEXT NOT NULL DEFAULT '', source_message_id INTEGER NOT NULL DEFAULT 0, "
    "created_at INTEGER NOT NULL)",
    "table|learning_backlog|"
    "CREATE TABLE learning_backlog ( id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL, "
    "owner INTEGER NOT NULL, system_prompt TEXT NOT NULL, user_prompt TEXT NOT NULL, "
    "context_json TEXT NOT NULL DEFAULT '{}', stored_at INTEGER NOT NULL, "
    "failures INTEGER NOT NULL DEFAULT 1, retry_after INTEGER NOT NULL DEFAULT 0)",
    "table|memories|"
    "CREATE TABLE memories ( id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL, "
    "memory_key TEXT NOT NULL, memory_type TEXT NOT NULL, canonical_text TEXT NOT NULL, "
    "search_text TEXT NOT NULL, importance REAL NOT NULL DEFAULT 0.5, "
    "confidence REAL NOT NULL DEFAULT 0.5, source_start_id INTEGER NOT NULL DEFAULT 0, "
    "source_end_id INTEGER NOT NULL DEFAULT 0, active INTEGER NOT NULL DEFAULT 1, "
    "created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL, origin TEXT NOT NULL DEFAULT '', "
    "has_source_rows INTEGER NOT NULL DEFAULT 1, UNIQUE(user_id, memory_key))",
    "table|memory_current_facts|"
    "CREATE TABLE memory_current_facts ( user_id INTEGER NOT NULL, memory_key TEXT NOT NULL, "
    "subject_key TEXT NOT NULL, predicate TEXT NOT NULL, value_text TEXT NOT NULL, "
    "memory_type TEXT NOT NULL, canonical_text TEXT NOT NULL, search_text TEXT NOT NULL, "
    "importance REAL NOT NULL DEFAULT 0.5, confidence REAL NOT NULL DEFAULT 0.5, "
    "source_start_id INTEGER NOT NULL DEFAULT 0, source_end_id INTEGER NOT NULL DEFAULT 0, "
    "updated_at INTEGER NOT NULL, active INTEGER NOT NULL DEFAULT 1, "
    "origin TEXT NOT NULL DEFAULT '', has_source_rows INTEGER NOT NULL DEFAULT 1, "
    "PRIMARY KEY(user_id, subject_key, predicate))",
    "table|memory_entities|"
    "CREATE TABLE memory_entities ( user_id INTEGER NOT NULL, entity_key TEXT NOT NULL, "
    "entity_type TEXT NOT NULL, canonical_name TEXT NOT NULL, aliases TEXT NOT NULL DEFAULT '', "
    "created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL, origin TEXT NOT NULL DEFAULT '', "
    "PRIMARY KEY(user_id, entity_key))",
    "table|memory_fact_history|"
    "CREATE TABLE memory_fact_history ( id INTEGER PRIMARY KEY AUTOINCREMENT, "
    "user_id INTEGER NOT NULL, memory_key TEXT NOT NULL, subject_key TEXT NOT NULL, "
    "predicate TEXT NOT NULL, value_text TEXT NOT NULL, memory_type TEXT NOT NULL, "
    "canonical_text TEXT NOT NULL, search_text TEXT NOT NULL, importance REAL NOT NULL DEFAULT 0.5, "
    "confidence REAL NOT NULL DEFAULT 0.5, source_start_id INTEGER NOT NULL DEFAULT 0, "
    "source_end_id INTEGER NOT NULL DEFAULT 0, valid_from_source_id INTEGER NOT NULL DEFAULT 0, "
    "valid_to_source_id INTEGER, status TEXT NOT NULL, created_at INTEGER NOT NULL, "
    "origin TEXT NOT NULL DEFAULT '', has_source_rows INTEGER NOT NULL DEFAULT 1)",
    "table|model_calls|"
    "CREATE TABLE model_calls ( id INTEGER PRIMARY KEY AUTOINCREMENT, called_at INTEGER NOT NULL, "
    "conversation_id TEXT NOT NULL, model TEXT NOT NULL, label TEXT NOT NULL, ok INTEGER NOT NULL, "
    "input_tokens INTEGER NOT NULL, cached_input_tokens INTEGER NOT NULL, "
    "output_tokens INTEGER NOT NULL)",
    "table|model_usage|"
    "CREATE TABLE model_usage ( local_date TEXT NOT NULL, model TEXT NOT NULL, label TEXT NOT NULL, "
    "calls INTEGER NOT NULL DEFAULT 0, failures INTEGER NOT NULL DEFAULT 0, "
    "input_tokens INTEGER NOT NULL DEFAULT 0, cached_input_tokens INTEGER NOT NULL DEFAULT 0, "
    "output_tokens INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (local_date, model, label))",
    "table|monitored_groups|CREATE TABLE monitored_groups ( group_id INTEGER PRIMARY KEY)",
    "table|perception_meta|CREATE TABLE perception_meta ( key TEXT PRIMARY KEY, value TEXT NOT NULL)",
    "table|reminders|"
    "CREATE TABLE reminders ( id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL, "
    "content TEXT NOT NULL, trigger_at INTEGER NOT NULL, repeat_rule TEXT NOT NULL DEFAULT 'none', "
    "created_at INTEGER NOT NULL, state TEXT NOT NULL DEFAULT 'waiting', "
    "occurrence_at INTEGER NOT NULL DEFAULT 0, attempts INTEGER NOT NULL DEFAULT 0, "
    "origin TEXT NOT NULL DEFAULT '')",
    "table|sqlite_sequence|CREATE TABLE sqlite_sequence(name,seq)",
    "table|user_persona|CREATE TABLE user_persona ( user_id INTEGER PRIMARY KEY, prompt TEXT NOT NULL)",
};

// 现在的程序该有的表与索引：上面那份，去掉 group_list 第 2 步删掉的 affinity（连同它的主键索引），
// 加上 decision 第 2 步建的按时间查执行记录的索引、第 3 步补的 tools_json
std::vector<std::string> currentSchema()
{
    std::vector<std::string> schema;
    for (const std::string &row : kSchemaBeforeVersions)
        if (row.find("|affinity|") == std::string::npos && row.find("|sqlite_autoindex_affinity_") == std::string::npos)
            schema.push_back(row);
    const auto next = std::find_if(schema.begin(), schema.end(), [](const std::string &row)
                                   { return row.find("|idx_affect_feedback_decision|") != std::string::npos; });
    schema.insert(next, "index|idx_affect_executions_time|"
                        "CREATE INDEX idx_affect_executions_time ON affect_executions(created_at)");
    for (std::string &row : schema)
        if (row.find("table|affect_executions|") == 0)
            row.insert(row.size() - 1, ", tools_json TEXT");
    return schema;
}

const std::vector<std::string> kComponents = {
    "conversation", "decision", "group_context", "group_image_assets", "group_list",
    "image_assets", "knowledge", "learning_backlog", "memory", "model_usage", "reminder"};

class TemporaryDatabase
{
public:
    TemporaryDatabase() : directory(testTempPath("schema"))
    {
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
    }
    ~TemporaryDatabase() { std::filesystem::remove_all(directory); }

    std::string path() const { return (directory / "conversation.db").string(); }
    std::string images() const { return (directory / "images").string(); }

private:
    const std::filesystem::path directory;
};

// 除 GroupListService 外的全部模块，按组合根的方式打开同一个文件。
// 它每次启动都要写一次库（并回旧程序记的监控群），与表结构无关，所以单列
struct Stores
{
    explicit Stores(const TemporaryDatabase &database)
        : conversation(database.path()), backlog(database.path()), reminder(database.path()), usage(database.path()),
          memory(database.path()), images(database.path(), database.images()),
          groupImages(database.path(), database.images() + "/group", "group_image_assets", "gimg_"),
          decision(database.path()), knowledge(database.path()), groupContext(database.path())
    {
        EXPECT_TRUE(decision.open());
        EXPECT_TRUE(knowledge.open());
        EXPECT_TRUE(conversation.isOpen());
        EXPECT_TRUE(reminder.isOpen());
        EXPECT_TRUE(usage.isOpen());
        EXPECT_TRUE(memory.isOpen());
        EXPECT_TRUE(groupContext.isOpen());
    }

    ConversationStore conversation;
    LearningBacklog backlog;
    ReminderStore reminder;
    ModelUsageStore usage;
    MemoryStore memory;
    ImageAssetStore images;
    ImageAssetStore groupImages;
    affect::DecisionStore decision;
    affect::KnowledgeLedger knowledge;
    GroupContextStore groupContext;
};

// 查询的每一行，各列用 | 连起来
std::vector<std::string> rowsOf(sqlite3 *db, const std::string &sql)
{
    std::vector<std::string> rows;
    const auto addRow = [](void *result, int columns, char **values, char **)
    {
        std::string row;
        for (int column = 0; column < columns; ++column)
            row += (column == 0 ? "" : "|") + std::string(values[column] != nullptr ? values[column] : "");
        static_cast<std::vector<std::string> *>(result)->push_back(row);
        return 0;
    };
    EXPECT_EQ(sqlite3_exec(db, sql.c_str(), addRow, &rows, nullptr), SQLITE_OK) << sql << "：" << sqlite3_errmsg(db);
    return rows;
}

// 除版本表以外的全部表与索引
std::vector<std::string> schemaOf(sqlite3 *db)
{
    return rowsOf(db, "SELECT type, name, sql FROM sqlite_master WHERE tbl_name<>'schema_meta' ORDER BY type, name;");
}

std::vector<std::string> versionsOf(sqlite3 *db)
{
    return rowsOf(db, "SELECT component, version FROM schema_meta ORDER BY component;");
}

std::vector<std::string> tablesOf(sqlite3 *db)
{
    return rowsOf(db, "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'"
                      " AND name<>'schema_meta' ORDER BY name;");
}

std::string joined(const std::vector<std::string> &parts)
{
    std::string text;
    for (const std::string &part : parts)
        text += (text.empty() ? "" : ", ") + part;
    return text;
}

std::string columnsOf(sqlite3 *db, const std::string &table)
{
    return joined(rowsOf(db, "SELECT name FROM pragma_table_info('" + table + "') ORDER BY cid;"));
}

// 有版本号之前的程序留下的库：全部表都在，没有 schema_meta。每张表一行，文字列放“旧”，数字列放 1
void buildDatabaseBeforeVersions(sqlite3 *db)
{
    for (const std::string type : {"table|", "index|"}) // 先有表才能建索引
        for (const std::string &row : kSchemaBeforeVersions)
        {
            const std::string sql = row.substr(row.find('|', type.size()) + 1);
            const bool builtBySqlite = sql.empty() || sql.find("sqlite_sequence") != std::string::npos;
            if (row.compare(0, type.size(), type) == 0 && !builtBySqlite)
                executeSql(db, sql + ";");
        }
    for (const std::string &table : tablesOf(db))
    {
        const std::string values = joined(rowsOf(db, "SELECT iif(type='TEXT', quote('旧'), '1')"
                                                     " FROM pragma_table_info('" + table + "') ORDER BY cid;"));
        executeSql(db, "INSERT INTO " + table + " VALUES (" + values + ");");
    }
}

std::map<std::string, std::vector<std::string>> everyRow(sqlite3 *db)
{
    std::map<std::string, std::vector<std::string>> rows;
    for (const std::string &table : tablesOf(db))
        rows[table] = rowsOf(db, "SELECT * FROM " + table + ";");
    return rows;
}

// 升级之后各行该是什么样：affinity 不留；执行记录多一列 tools_json，旧行是空的
std::map<std::string, std::vector<std::string>> upgraded(std::map<std::string, std::vector<std::string>> rows)
{
    rows.erase("affinity");
    for (std::string &row : rows.at("affect_executions"))
        row += "|";
    return rows;
}

void openEveryStore(const TemporaryDatabase &database)
{
    const Stores stores(database);
    FakeJoinedGroups joinedGroups;
    const GroupListService groupList(database.path(), joinedGroups);
    EXPECT_TRUE(groupList.isOpen());
}

std::vector<std::string> everyComponentUpToDate()
{
    std::vector<std::string> versions;
    for (const std::string &component : kComponents)
        versions.push_back(component + (component == "decision" ? "|3" : component == "group_list" ? "|2" : "|1"));
    return versions;
}

// 别的连接每提交一次改动，这个数就变一次；没有真正写过就不变
std::string dataVersionOf(sqlite3 *db)
{
    return joined(rowsOf(db, "PRAGMA data_version;"));
}

std::string outputOf(const std::function<void()> &action)
{
    testing::internal::CaptureStdout();
    testing::internal::CaptureStderr();
    action();
    const std::string output = testing::internal::GetCapturedStdout();
    return output + testing::internal::GetCapturedStderr();
}

bool has(const std::string &output, const std::string &part)
{
    return output.find(part) != std::string::npos;
}
} // namespace

TEST(StoreSchemaTest, ANewDatabaseHasEveryTableAndAVersionForEachStore)
{
    TemporaryDatabase database;
    openEveryStore(database);

    const SqliteConnection db = SqliteConnection::openExisting(database.path());
    EXPECT_EQ(schemaOf(db), currentSchema());
    EXPECT_EQ(versionsOf(db), everyComponentUpToDate());
}

TEST(StoreSchemaTest, ADatabaseFromBeforeVersionsKeepsItsTablesAndRows)
{
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    buildDatabaseBeforeVersions(db);
    const auto rowsBefore = everyRow(db);
    ASSERT_EQ(rowsBefore.at("conversations"), std::vector<std::string>{"1|1|旧|旧|1|旧"});

    openEveryStore(database);

    EXPECT_EQ(schemaOf(db), currentSchema());
    EXPECT_EQ(everyRow(db), upgraded(rowsBefore));
    EXPECT_EQ(versionsOf(db), everyComponentUpToDate());
}

// 更早的库缺后来补上的列：补齐，旧行原有的列不变，补的列取约定的默认值
TEST(StoreSchemaTest, AnOlderDatabaseGetsTheMissingColumnsAndKeepsItsRows)
{
    struct AddedColumns
    {
        std::string table;
        std::vector<std::string> columns;
        std::string valuesInOldRow;
    };
    const std::vector<AddedColumns> added = {
        {"conversations", {"origin"}, ""},
        {"reminders", {"state", "occurrence_at", "attempts", "origin"}, "waiting|0|0|"},
        {"memories", {"origin", "has_source_rows"}, "|1"},
        {"memory_current_facts", {"origin", "has_source_rows"}, "|1"},
        {"memory_fact_history", {"origin", "has_source_rows"}, "|1"},
        {"memory_entities", {"origin"}, ""},
        {"affect_executions", {"recall_json"}, "{}"},
    };
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    buildDatabaseBeforeVersions(db);
    for (const AddedColumns &each : added)
        for (const std::string &column : each.columns)
            executeSql(db, "ALTER TABLE " + each.table + " DROP COLUMN " + column + ";");
    executeSql(db, "DROP TABLE affinity;"); // 它不留下，单有用例
    std::map<std::string, std::string> oldColumns;
    for (const std::string &table : tablesOf(db))
        oldColumns[table] = columnsOf(db, table);
    const auto rowsBefore = everyRow(db);

    openEveryStore(database);

    for (const auto &[table, columns] : oldColumns)
        EXPECT_EQ(rowsOf(db, "SELECT " + columns + " FROM " + table + ";"), rowsBefore.at(table)) << table;
    for (const AddedColumns &each : added)
        EXPECT_EQ(rowsOf(db, "SELECT " + joined(each.columns) + " FROM " + each.table + ";"),
                  std::vector<std::string>{each.valuesInOldRow})
            << each.table;
    EXPECT_EQ(versionsOf(db), everyComponentUpToDate());
}

// 上一版程序用着的库：每个模块都在第 1 版，affinity 里有数据
TEST(StoreSchemaTest, TheUnusedAffinityTableIsDroppedOnceAndNothingElseChanges)
{
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    buildDatabaseBeforeVersions(db);
    executeSql(db, "CREATE TABLE schema_meta (component TEXT PRIMARY KEY, version INTEGER NOT NULL);"
                   "INSERT INTO schema_meta VALUES ('affinity', 1);");
    for (const std::string &component : kComponents)
        executeSql(db, "INSERT INTO schema_meta VALUES ('" + component + "', 1);");
    const auto rowsBefore = everyRow(db);
    ASSERT_EQ(rowsBefore.at("affinity").size(), 1U);

    openEveryStore(database);
    EXPECT_EQ(schemaOf(db), currentSchema());
    EXPECT_EQ(everyRow(db), upgraded(rowsBefore));
    EXPECT_EQ(versionsOf(db), everyComponentUpToDate());

    // 再打开时已经是最新，一个字都不写
    const std::string dataVersion = dataVersionOf(db);
    openEveryStore(database);
    EXPECT_EQ(dataVersionOf(db), dataVersion);

    // 换回旧程序：版本记录也没了，它会从第 1 步起重新建表
    EXPECT_TRUE(upgradeSchema(db, "affinity", {[](sqlite3 *old)
        { executeSql(old, "CREATE TABLE affinity (user_id INTEGER);"); }}));
    EXPECT_TRUE(hasColumn(db, "affinity", "user_id"));
}

// 每次启动都走到这里。别的连接正写着库，也不该等它
TEST(StoreSchemaTest, OpeningAnUpToDateDatabaseDoesNotWaitForAWriter)
{
    TemporaryDatabase database;
    openEveryStore(database);
    const SqliteConnection writer = SqliteConnection::openExisting(database.path());
    executeSql(writer, "BEGIN IMMEDIATE;");

    const auto start = std::chrono::steady_clock::now();
    const std::string output = outputOf([&] { const Stores stores(database); });

    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(900)) << "最短的忙等是 1 秒";
    EXPECT_FALSE(has(output, "数据库")) << output;
    EXPECT_FALSE(has(output, "表结构")) << output;
    executeSql(writer, "ROLLBACK;");
}

// 补上了列、索引却建不成：补的列也撤掉，对话只存内存。别的模块不受影响
TEST(StoreSchemaTest, AFailedStepIsUndoneAndOnlyThatStoreDegrades)
{
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    executeSql(db, "CREATE TABLE conversations (id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL,"
                   " role TEXT NOT NULL, content TEXT NOT NULL, timestamp INTEGER NOT NULL);"
                   "INSERT INTO conversations (user_id, role, content, timestamp) VALUES (10, 'user', '旧话', 1);"
                   "CREATE TABLE idx_user_time (id INTEGER);"); // 占着索引的名字
    const auto schemaBefore = schemaOf(db);

    const std::string output = outputOf([&]
        {
            ConversationStore store(database.path());
            EXPECT_FALSE(store.isOpen());
            EXPECT_EQ(store.append(10, "user", "新话", 2), 0);
            EXPECT_TRUE(store.loadAll(10).empty());
        });

    EXPECT_TRUE(has(output, "conversation，第 0 版到第 1 版")) << output;
    EXPECT_TRUE(has(output, "对话将仅存内存")) << output;
    EXPECT_EQ(schemaOf(db), schemaBefore);
    EXPECT_EQ(rowsOf(db, "SELECT * FROM conversations;"), std::vector<std::string>{"1|10|user|旧话|1"});
    EXPECT_TRUE(rowsOf(db, "SELECT name FROM sqlite_master WHERE name='schema_meta';").empty());

    EXPECT_TRUE(ReminderStore(database.path()).isOpen());
    EXPECT_EQ(versionsOf(db), std::vector<std::string>{"reminder|1"});
}

// 决策库与认识账本用到时才打开，没成只试一次
TEST(StoreSchemaTest, LazyStoresTryOnlyOnce)
{
    TemporaryDatabase database;
    affect::DecisionStore decision(database.path());
    affect::KnowledgeLedger knowledge(database.path());
    EXPECT_FALSE(std::filesystem::exists(database.path())) << "没打开就不建库";

    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    executeSql(db, "CREATE TABLE idx_affect_feedback_decision (id INTEGER);"
                   "CREATE TABLE idx_affect_knowledge_scope (id INTEGER);");
    EXPECT_FALSE(decision.open());
    EXPECT_FALSE(knowledge.open());
    executeSql(db, "DROP TABLE idx_affect_feedback_decision; DROP TABLE idx_affect_knowledge_scope;");
    EXPECT_FALSE(decision.open());
    EXPECT_FALSE(knowledge.open());
    EXPECT_TRUE(tablesOf(db).empty());
}

// 换回旧程序：不改动、照常读写，说一声
TEST(StoreSchemaTest, ADatabaseNewerThanTheProgramIsUsedAsItIs)
{
    TemporaryDatabase database;
    ASSERT_GT(ConversationStore(database.path()).append(10, "user", "以前的话", 1), 0);
    const SqliteConnection db = SqliteConnection::openExisting(database.path());
    executeSql(db, "ALTER TABLE conversations ADD COLUMN later TEXT NOT NULL DEFAULT '以后的列';"
                   "UPDATE schema_meta SET version=3 WHERE component='conversation';");
    const auto schemaBefore = schemaOf(db);

    const std::string output = outputOf([&]
        {
            ConversationStore store(database.path());
            EXPECT_TRUE(store.isOpen());
            EXPECT_GT(store.append(10, "user", "现在的话", 2), 0);
            EXPECT_EQ(store.loadAll(10).size(), 2U);
        });

    EXPECT_TRUE(has(output, "表结构比程序新")) << output;
    EXPECT_EQ(schemaOf(db), schemaBefore);
    EXPECT_EQ(versionsOf(db), std::vector<std::string>{"conversation|3"});
}

// 早已废弃的结构（伪名列 speaker_id）还原不出是谁，整张表重建
TEST(StoreSchemaTest, ATableWithTheAbandonedSpeakerColumnIsRebuilt)
{
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    executeSql(db, "CREATE TABLE group_messages (seq INTEGER PRIMARY KEY, speaker_id TEXT NOT NULL, text TEXT);"
                   "INSERT INTO group_messages VALUES (1, '伪名', '旧消息');");

    GroupContextStore groupContext(database.path());

    ASSERT_TRUE(groupContext.isOpen());
    EXPECT_FALSE(hasColumn(db, "group_messages", "speaker_id"));
    EXPECT_TRUE(hasColumn(db, "group_messages", "user_id"));
    EXPECT_TRUE(rowsOf(db, "SELECT * FROM group_messages;").empty());
}

namespace
{
void createNotes(sqlite3 *db)
{
    executeSql(db, "CREATE TABLE notes (text TEXT); INSERT INTO notes VALUES ('旧');");
}

void addAuthor(sqlite3 *db)
{
    executeSql(db, "ALTER TABLE notes ADD COLUMN author TEXT NOT NULL DEFAULT '';");
}

void addAuthorThenFail(sqlite3 *db)
{
    addAuthor(db);
    executeSql(db, "UPDATE notes SET text='改了一半';");
    executeSql(db, "INSERT INTO nowhere VALUES (1);");
}

void countRun(sqlite3 *db)
{
    executeSql(db, "INSERT INTO runs VALUES (1);");
}

// 开始等写锁时通知一声，之后一直等下去
struct LockWait
{
    std::promise<void> started;
    bool told = false;

    static int keepWaiting(void *state, int)
    {
        auto *wait = static_cast<LockWait *>(state);
        if (!wait->told)
            wait->started.set_value();
        wait->told = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return 1;
    }
};
} // namespace

TEST(SchemaUpgradeTest, StepsBeforeTheFailedOneAreKept)
{
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());

    EXPECT_FALSE(upgradeSchema(db, "notes", {createNotes, addAuthorThenFail}));
    EXPECT_EQ(versionsOf(db), std::vector<std::string>{"notes|1"});
    EXPECT_EQ(rowsOf(db, "SELECT * FROM notes;"), std::vector<std::string>{"旧"}) << "列与内容都撤回";

    // 下次启动从停下的地方接着升，前面的步骤不再跑
    EXPECT_TRUE(upgradeSchema(db, "notes", {createNotes, addAuthor}));
    EXPECT_EQ(versionsOf(db), std::vector<std::string>{"notes|2"});
    EXPECT_EQ(rowsOf(db, "SELECT * FROM notes;"), std::vector<std::string>{"旧|"});
}

// 两个连接都看到旧版本，后拿到写锁的那个不能再做一遍
TEST(SchemaUpgradeTest, TwoConnectionsUpgradingAtOnceRunEachStepOnce)
{
    TemporaryDatabase database;
    const SqliteConnection first = SqliteConnection::openOrCreate(database.path());
    const SqliteConnection second = SqliteConnection::openOrCreate(database.path());
    executeSql(first, "CREATE TABLE runs (id INTEGER);");
    LockWait wait;
    sqlite3_busy_handler(second, &LockWait::keepWaiting, &wait);

    // 第一个连接占着写锁，等第二个读过版本、开始等锁了才提交
    std::thread other;
    const SchemaStep slowStep = [&](sqlite3 *db)
    {
        countRun(db);
        other = std::thread([&] { EXPECT_TRUE(upgradeSchema(second, "runs", {countRun})); });
        EXPECT_EQ(wait.started.get_future().wait_for(std::chrono::seconds(10)), std::future_status::ready);
    };
    EXPECT_TRUE(upgradeSchema(first, "runs", {slowStep}));
    other.join();

    EXPECT_EQ(rowsOf(first, "SELECT COUNT(*) FROM runs;"), std::vector<std::string>{"1"});
    EXPECT_EQ(versionsOf(first), std::vector<std::string>{"runs|1"});
}

TEST(SqliteConnectionTest, OpeningAnExistingDatabaseNeverCreatesOne)
{
    TemporaryDatabase database;
    EXPECT_THROW(SqliteConnection::openExisting(database.path()), SqliteError);
    EXPECT_FALSE(std::filesystem::exists(database.path()));
}

// 内存库没有 WAL：说一声，照常能用
TEST(SqliteConnectionTest, StaysUsableWithoutWal)
{
    const std::string output = outputOf([]
        {
            const SqliteConnection db = SqliteConnection::openOrCreate(":memory:");
            EXPECT_TRUE(upgradeSchema(db, "notes", {createNotes}));
        });
    EXPECT_TRUE(has(output, "WAL")) << output;
}
