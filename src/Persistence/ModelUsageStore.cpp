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

constexpr const char *kCreateTable =
    "CREATE TABLE IF NOT EXISTS model_usage ("
    " local_date TEXT NOT NULL,"
    " model TEXT NOT NULL,"
    " label TEXT NOT NULL,"
    " calls INTEGER NOT NULL DEFAULT 0,"
    " failures INTEGER NOT NULL DEFAULT 0,"
    " input_tokens INTEGER NOT NULL DEFAULT 0,"
    " cached_input_tokens INTEGER NOT NULL DEFAULT 0,"
    " output_tokens INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY (local_date, model, label));";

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

constexpr const char *kTotalsByLabel =
    "SELECT label, SUM(calls), SUM(failures), SUM(input_tokens), SUM(cached_input_tokens), SUM(output_tokens) "
    "FROM model_usage WHERE local_date BETWEEN ? AND ? "
    "GROUP BY label ORDER BY SUM(input_tokens) DESC, SUM(calls) DESC, label;";

constexpr const char *kTotalsByModel =
    "SELECT model, SUM(calls), SUM(failures), SUM(input_tokens), SUM(cached_input_tokens), SUM(output_tokens) "
    "FROM model_usage WHERE local_date BETWEEN ? AND ? "
    "GROUP BY model ORDER BY SUM(input_tokens) DESC, SUM(calls) DESC, model;";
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
    if (sqlite3_exec(db, kCreateTable, nullptr, nullptr, &error) != SQLITE_OK)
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

void ModelUsageStore::report(const ModelUsage &usage)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return;
    const std::time_t now = clock ? static_cast<std::time_t>(clock()) : std::time(nullptr);
    const std::string today = localDateIsoOf(now);

    sqlite3_stmt *stmt = nullptr;
    bool added = false;
    if (sqlite3_prepare_v2(db, kAddUsage, -1, &stmt, nullptr) == SQLITE_OK)
    {
        sqlite3_bind_text(stmt, 1, today.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, usage.model.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, usage.label.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 4, usage.ok ? 0 : 1);
        sqlite3_bind_int(stmt, 5, usage.input_tokens);
        sqlite3_bind_int(stmt, 6, usage.cached_input_tokens);
        sqlite3_bind_int(stmt, 7, usage.output_tokens);
        added = sqlite3_step(stmt) == SQLITE_DONE;
    }
    sqlite3_finalize(stmt);
    if (!added)
        LOG_WARNING("模型用量没记上：" + std::string(sqlite3_errmsg(db)));
}

std::vector<ModelUsageTotal> ModelUsageStore::totalsByLabel(const std::string &firstDate,
                                                            const std::string &lastDate)
{
    return readTotals(kTotalsByLabel, firstDate, lastDate);
}

std::vector<ModelUsageTotal> ModelUsageStore::totalsByModel(const std::string &firstDate,
                                                            const std::string &lastDate)
{
    return readTotals(kTotalsByModel, firstDate, lastDate);
}

std::vector<ModelUsageTotal> ModelUsageStore::readTotals(const char *sql, const std::string &firstDate,
                                                         const std::string &lastDate)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::vector<ModelUsageTotal> totals;
    if (db == nullptr)
        return totals;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_WARNING("模型用量读不出来：" + std::string(sqlite3_errmsg(db)));
        return totals;
    }
    sqlite3_bind_text(stmt, 1, firstDate.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, lastDate.c_str(), -1, SQLITE_TRANSIENT);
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
        totals.push_back(std::move(total));
    }
    sqlite3_finalize(stmt);
    return totals;
}
