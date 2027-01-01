#include "ModelUsageStore.h"
#include "SchemaUpgrade.h"
#include "SqliteStatement.h"
#include "../utils/LocalDate.h"

#include <ctime>
#include <utility>

namespace
{
// 比别的库短（它们是 5 秒）：有人在等模型的回复，不值得为一次统计等那么久
constexpr int kBusyTimeoutMs = 1000;

void createTables(sqlite3 *db)
{
    executeSql(db,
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
               "CREATE INDEX IF NOT EXISTS idx_model_calls_conversation ON model_calls(conversation_id, called_at);");
}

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

// 名单里有几个标签就留几个参数；名单为空时 IN () 恒为假，什么也查不到
std::string totalsByDateSql(std::size_t labelCount)
{
    std::string parameters;
    for (std::size_t index = 0; index < labelCount; ++index)
        parameters += index == 0 ? "?" : ",?";
    return "SELECT local_date, SUM(calls), SUM(failures), SUM(input_tokens), SUM(cached_input_tokens),"
           " SUM(output_tokens) FROM model_usage WHERE local_date BETWEEN ? AND ? AND label IN (" +
           parameters + ") GROUP BY local_date ORDER BY local_date;";
}

constexpr const char *kConversationTotals =
    "SELECT label, COUNT(*), SUM(ok=0), SUM(input_tokens), SUM(cached_input_tokens), SUM(output_tokens) "
    "FROM model_calls WHERE conversation_id=? AND called_at>=? AND called_at<? "
    "GROUP BY label ORDER BY SUM(input_tokens) DESC, COUNT(*) DESC, label;";

// 六列：名字、次数、失败、输入、命中、输出
std::vector<ModelUsageTotal> readTotals(SqliteStatement &rows)
{
    std::vector<ModelUsageTotal> totals;
    while (rows.next())
        totals.push_back({rows.text(0), rows.integer(1), rows.integer(2), rows.integer(3), rows.integer(4),
                          rows.integer(5)});
    return totals;
}
} // namespace

ModelUsageStore::ModelUsageStore(const std::string &dbPath, Clock clock)
    : db(openStore(dbPath, "model_usage", {createTables}, "模型用量不会被记录", kBusyTimeoutMs)), clock(std::move(clock))
{
}

std::int64_t ModelUsageStore::now() const
{
    return clock ? clock() : static_cast<std::int64_t>(std::time(nullptr));
}

void ModelUsageStore::report(const ModelUsage &usage)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return;
    const std::int64_t calledAt = now();
    const std::string today = localDateIsoOf(static_cast<std::time_t>(calledAt));
    writeTogether(db, "记模型用量", [&]
    {
        SqliteStatement(db, kAddUsage)
            .bind(today, usage.model, usage.label, !usage.ok, usage.input_tokens, usage.cached_input_tokens,
                  usage.output_tokens)
            .run();
        SqliteStatement(db, kAddCall)
            .bind(calledAt, usage.conversation_id, usage.model, usage.label, usage.ok, usage.input_tokens,
                  usage.cached_input_tokens, usage.output_tokens)
            .run();
    });
}

std::optional<std::vector<ModelUsageTotal>> ModelUsageStore::totalsByDate(const std::string &firstDate,
                                                                          const std::string &lastDate,
                                                                          const std::vector<std::string> &labels)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    std::vector<ModelUsageTotal> totals;
    const bool read = readWhole("按天读模型用量", [&]
    {
        SqliteStatement rows(db, totalsByDateSql(labels.size()));
        rows.bind(firstDate, lastDate);
        for (const std::string &label : labels)
            rows.bind(label);
        totals = readTotals(rows);
    });
    if (!read)
        return std::nullopt;
    return totals;
}

std::optional<std::vector<ModelUsageTotal>> ModelUsageStore::conversationTotals(const std::string &conversationId,
                                                                                std::int64_t from,
                                                                                std::int64_t until)
{
    // 标识为空的是“不属于哪个会话”的调用，不能被当成一个会话查出来
    if (conversationId.empty())
        return std::vector<ModelUsageTotal>{};
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    std::vector<ModelUsageTotal> totals;
    const bool read = readWhole("按会话读模型用量", [&]
    {
        SqliteStatement rows(db, kConversationTotals);
        rows.bind(conversationId, from, until);
        totals = readTotals(rows);
    });
    if (!read)
        return std::nullopt;
    return totals;
}

std::size_t ModelUsageStore::pruneCalls()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return 0;
    std::size_t removed = 0;
    const bool pruned = writeTogether(db, "清理模型调用明细", [&]
    {
        removed = SqliteStatement(db, "DELETE FROM model_calls WHERE called_at<?;").bind(now() - kCallKeepSeconds).run();
    });
    return pruned ? removed : 0;
}
