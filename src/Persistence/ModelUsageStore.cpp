#include "ModelUsageStore.h"
#include "../Log/Log.h"
#include "../utils/FsUtil.h"
#include "../utils/LocalDate.h"

#include <ctime>
#include <utility>

namespace
{
// 比别的库短（它们是 5 秒）：有人在等模型的回复，不值得为一次统计等那么久
constexpr int kBusyTimeoutMs = 1000;

constexpr const char *kCreateTables =
    "CREATE TABLE IF NOT EXISTS model_usage ("
    " local_date TEXT NOT NULL,"
    " model TEXT NOT NULL,"
    " label TEXT NOT NULL,"
    " calls INTEGER NOT NULL DEFAULT 0,"
    " failures INTEGER NOT NULL DEFAULT 0,"
    " input_tokens INTEGER NOT NULL DEFAULT 0,"
    " cached_input_tokens INTEGER NOT NULL DEFAULT 0,"
    " output_tokens INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY (local_date, model, label));"
    "CREATE TABLE IF NOT EXISTS model_calls ("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " called_at INTEGER NOT NULL,"
    " conversation_id TEXT NOT NULL,"
    " model TEXT NOT NULL,"
    " label TEXT NOT NULL,"
    " ok INTEGER NOT NULL,"
    " input_tokens INTEGER NOT NULL,"
    " cached_input_tokens INTEGER NOT NULL,"
    " output_tokens INTEGER NOT NULL);"
    "CREATE INDEX IF NOT EXISTS idx_model_calls_conversation ON model_calls(conversation_id, called_at);";

constexpr const char *kAddUsage =
    "INSERT INTO model_usage "
    "(local_date, model, label, calls, failures, input_tokens, cached_input_tokens, output_tokens) "
    "VALUES (?, ?, ?, 1, ?, ?, ?, ?) "
    "ON CONFLICT(local_date, model, label) DO UPDATE SET"
    " calls=calls+1,"
    " failures=failures+excluded.failures,"
    " input_tokens=input_tokens+excluded.input_tokens,"
    " cached_input_tokens=cached_input_tokens+excluded.cached_input_tokens,"
    " output_tokens=output_tokens+excluded.output_tokens;";

constexpr const char *kAddCall =
    "INSERT INTO model_calls "
    "(called_at, conversation_id, model, label, ok, input_tokens, cached_input_tokens, output_tokens) "
    "VALUES (?, ?, ?, ?, ?, ?, ?, ?);";

constexpr const char *kLargestInputFirst = "SUM(input_tokens) DESC, SUM(calls) DESC, ";

constexpr int kFirstSelectedLabelParameter = 3; // ?1、?2 是首尾两天

// 按 nameColumn 合计。名单里有几个标签就留几个参数；名单为空时 IN () 恒为假，那两列是 0
std::string totalsSql(const std::string &nameColumn, const std::string &order, std::size_t selectedLabelCount)
{
    std::string parameters;
    for (std::size_t index = 0; index < selectedLabelCount; ++index)
        parameters += (index == 0 ? "?" : ",?") + std::to_string(kFirstSelectedLabelParameter + index);
    const std::string ifSelected = "SUM(CASE WHEN label IN (" + parameters + ") THEN ";

    return "SELECT " + nameColumn +
           ", SUM(calls), SUM(failures), SUM(input_tokens), SUM(cached_input_tokens), SUM(output_tokens), " +
           ifSelected + "input_tokens ELSE 0 END), " + ifSelected + "cached_input_tokens ELSE 0 END) " +
           "FROM model_usage WHERE local_date BETWEEN ?1 AND ?2 "
           "GROUP BY " + nameColumn + " ORDER BY " + order + ";";
}

constexpr const char *kConversationTotals =
    "SELECT label, COUNT(*), SUM(ok=0), SUM(input_tokens), SUM(cached_input_tokens), SUM(output_tokens), 0, 0 "
    "FROM model_calls WHERE conversation_id=? AND called_at>=? AND called_at<? "
    "GROUP BY label ORDER BY SUM(input_tokens) DESC, COUNT(*) DESC, label;";

// 八列：名字、次数、失败、输入、命中、输出、名单内的输入、名单内的命中。读完即释放语句
std::vector<ModelUsageTotal> readRows(sqlite3_stmt *stmt)
{
    std::vector<ModelUsageTotal> totals;
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        ModelUsageTotal total;
        const unsigned char *name = sqlite3_column_text(stmt, 0);
        total.name = name != nullptr ? reinterpret_cast<const char *>(name) : "";
        total.calls = sqlite3_column_int64(stmt, 1);
        total.failures = sqlite3_column_int64(stmt, 2);
        total.input_tokens = sqlite3_column_int64(stmt, 3);
        total.cached_input_tokens = sqlite3_column_int64(stmt, 4);
        total.output_tokens = sqlite3_column_int64(stmt, 5);
        total.selected_input_tokens = sqlite3_column_int64(stmt, 6);
        total.selected_cached_input_tokens = sqlite3_column_int64(stmt, 7);
        totals.push_back(std::move(total));
    }
    sqlite3_finalize(stmt);
    return totals;
}
} // namespace

ModelUsageStore::ModelUsageStore(const std::string &dbPath, Clock clock) : clock(std::move(clock))
{
    utils::ensureParentDirectories(dbPath);
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK)
    {
        LOG_ERROR("模型用量库打不开，用量不会被记录：" + std::string(sqlite3_errmsg(db)));
        sqlite3_close(db);
        db = nullptr;
        return;
    }
    sqlite3_busy_timeout(db, kBusyTimeoutMs);
    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    char *error = nullptr;
    if (sqlite3_exec(db, kCreateTables, nullptr, nullptr, &error) != SQLITE_OK)
    {
        LOG_ERROR("模型用量建表失败，用量不会被记录：" + std::string(error ? error : "?"));
        sqlite3_free(error);
        sqlite3_close(db);
        db = nullptr;
    }
}

ModelUsageStore::~ModelUsageStore()
{
    if (db != nullptr)
        sqlite3_close(db);
}

std::int64_t ModelUsageStore::now() const
{
    return clock ? clock() : static_cast<std::int64_t>(std::time(nullptr));
}

bool ModelUsageStore::execute(const char *sql)
{
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

void ModelUsageStore::report(const ModelUsage &usage)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return;
    const std::int64_t calledAt = now();
    const std::string today = localDateIsoOf(static_cast<std::time_t>(calledAt));

    if (execute("BEGIN IMMEDIATE;"))
    {
        if (addToDay(usage, today) && addCall(usage, calledAt) && execute("COMMIT;"))
            return;
        LOG_WARNING("模型用量没记上：" + std::string(sqlite3_errmsg(db)));
        execute("ROLLBACK;");
        return;
    }
    LOG_WARNING("模型用量没记上：" + std::string(sqlite3_errmsg(db)));
}

bool ModelUsageStore::addToDay(const ModelUsage &usage, const std::string &localDate)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, kAddUsage, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, localDate.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, usage.model.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, usage.label.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, usage.ok ? 0 : 1);
    sqlite3_bind_int(stmt, 5, usage.input_tokens);
    sqlite3_bind_int(stmt, 6, usage.cached_input_tokens);
    sqlite3_bind_int(stmt, 7, usage.output_tokens);
    const bool added = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return added;
}

bool ModelUsageStore::addCall(const ModelUsage &usage, std::int64_t calledAt)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, kAddCall, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(calledAt));
    sqlite3_bind_text(stmt, 2, usage.conversation_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, usage.model.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, usage.label.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 5, usage.ok ? 1 : 0);
    sqlite3_bind_int(stmt, 6, usage.input_tokens);
    sqlite3_bind_int(stmt, 7, usage.cached_input_tokens);
    sqlite3_bind_int(stmt, 8, usage.output_tokens);
    const bool added = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return added;
}

std::vector<ModelUsageTotal> ModelUsageStore::totalsByLabel(const std::string &firstDate,
                                                            const std::string &lastDate,
                                                            const std::vector<std::string> &selectedLabels)
{
    return readTotals("label", std::string(kLargestInputFirst) + "label", firstDate, lastDate, selectedLabels);
}

std::vector<ModelUsageTotal> ModelUsageStore::totalsByModel(const std::string &firstDate,
                                                            const std::string &lastDate,
                                                            const std::vector<std::string> &selectedLabels)
{
    return readTotals("model", std::string(kLargestInputFirst) + "model", firstDate, lastDate, selectedLabels);
}

std::vector<ModelUsageTotal> ModelUsageStore::totalsByDate(const std::string &firstDate,
                                                           const std::string &lastDate,
                                                           const std::vector<std::string> &selectedLabels)
{
    return readTotals("local_date", "local_date", firstDate, lastDate, selectedLabels);
}

std::vector<ModelUsageTotal> ModelUsageStore::readTotals(const std::string &nameColumn, const std::string &order,
                                                         const std::string &firstDate,
                                                         const std::string &lastDate,
                                                         const std::vector<std::string> &selectedLabels)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return {};
    const std::string sql = totalsSql(nameColumn, order, selectedLabels.size());
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_WARNING("模型用量读不出来：" + std::string(sqlite3_errmsg(db)));
        return {};
    }
    sqlite3_bind_text(stmt, 1, firstDate.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, lastDate.c_str(), -1, SQLITE_TRANSIENT);
    int parameter = kFirstSelectedLabelParameter;
    for (const std::string &label : selectedLabels)
        sqlite3_bind_text(stmt, parameter++, label.c_str(), -1, SQLITE_TRANSIENT);
    return readRows(stmt);
}

std::vector<ModelUsageTotal> ModelUsageStore::conversationTotals(const std::string &conversationId,
                                                                 std::int64_t from, std::int64_t until)
{
    // 标识为空的是“不属于哪个会话”的调用，不能被当成一个会话查出来
    if (conversationId.empty())
        return {};
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return {};
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, kConversationTotals, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_WARNING("模型用量读不出来：" + std::string(sqlite3_errmsg(db)));
        return {};
    }
    sqlite3_bind_text(stmt, 1, conversationId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(from));
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(until));
    return readRows(stmt);
}

std::size_t ModelUsageStore::pruneCalls()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return 0;
    sqlite3_stmt *stmt = nullptr;
    bool pruned = false;
    if (sqlite3_prepare_v2(db, "DELETE FROM model_calls WHERE called_at<?;", -1, &stmt, nullptr) == SQLITE_OK)
    {
        sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(now() - kCallKeepSeconds));
        pruned = sqlite3_step(stmt) == SQLITE_DONE;
    }
    sqlite3_finalize(stmt);
    if (!pruned)
    {
        LOG_WARNING("模型调用明细没清成：" + std::string(sqlite3_errmsg(db)));
        return 0;
    }
    return static_cast<std::size_t>(sqlite3_changes(db));
}
