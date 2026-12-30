#include "LearningBacklog.h"
#include "../Log/Log.h"
#include "../utils/FsUtil.h"

#include <ctime>
#include <utility>

namespace
{
// 预编译一条语句；失败返回空（调用方什么都不做）
sqlite3_stmt *prepare(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        sqlite3_finalize(stmt);
        return nullptr;
    }
    return stmt;
}

std::string columnText(sqlite3_stmt *stmt, int column)
{
    const unsigned char *text = sqlite3_column_text(stmt, column);
    return text ? reinterpret_cast<const char *>(text) : std::string();
}

constexpr const char *kColumns =
    "id, kind, owner, system_prompt, user_prompt, context_json, stored_at, failures, retry_after";

LearningBacklogEntry readEntry(sqlite3_stmt *stmt)
{
    LearningBacklogEntry entry;
    entry.id = sqlite3_column_int64(stmt, 0);
    entry.kind = columnText(stmt, 1);
    entry.owner = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 2));
    entry.systemPrompt = columnText(stmt, 3);
    entry.userPrompt = columnText(stmt, 4);
    entry.contextJson = columnText(stmt, 5);
    entry.storedAt = sqlite3_column_int64(stmt, 6);
    entry.failures = sqlite3_column_int(stmt, 7);
    entry.retryAfter = sqlite3_column_int64(stmt, 8);
    return entry;
}
} // namespace

LearningBacklog::LearningBacklog(const std::string &dbPath, Clock clock) : clock(std::move(clock))
{
    utils::ensureParentDirectories(dbPath);
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK)
    {
        LOG_ERROR("学习积压打不开：" + std::string(sqlite3_errmsg(db)));
        sqlite3_close(db);
        db = nullptr;
        return;
    }
    sqlite3_busy_timeout(db, 5000);
    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    const char *ddl =
        "CREATE TABLE IF NOT EXISTS learning_backlog ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " kind TEXT NOT NULL,"
        " owner INTEGER NOT NULL,"
        " system_prompt TEXT NOT NULL,"
        " user_prompt TEXT NOT NULL,"
        " context_json TEXT NOT NULL DEFAULT '{}',"
        " stored_at INTEGER NOT NULL,"
        " failures INTEGER NOT NULL DEFAULT 1,"
        " retry_after INTEGER NOT NULL DEFAULT 0);"
        "CREATE INDEX IF NOT EXISTS idx_learning_backlog_due ON learning_backlog(kind, retry_after);"
        "CREATE INDEX IF NOT EXISTS idx_learning_backlog_owner ON learning_backlog(kind, owner);";
    char *error = nullptr;
    if (sqlite3_exec(db, ddl, nullptr, nullptr, &error) != SQLITE_OK)
    {
        LOG_ERROR("学习积压建表失败：" + std::string(error ? error : "?"));
        sqlite3_free(error);
        sqlite3_close(db);
        db = nullptr;
    }
}

LearningBacklog::~LearningBacklog()
{
    if (db != nullptr)
        sqlite3_close(db);
}

std::int64_t LearningBacklog::now() const
{
    return clock ? clock() : static_cast<std::int64_t>(std::time(nullptr));
}

std::int64_t LearningBacklog::store(const std::string &kind, std::uint64_t owner, const std::string &systemPrompt,
                                    const std::string &userPrompt, const std::string &contextJson)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return 0;
    sqlite3_stmt *stmt = prepare(db, "INSERT INTO learning_backlog "
                                     "(kind, owner, system_prompt, user_prompt, context_json, stored_at, failures, "
                                     "retry_after) VALUES (?, ?, ?, ?, ?, ?, 1, ?);");
    if (stmt == nullptr)
        return 0;
    const std::int64_t at = now();
    sqlite3_bind_text(stmt, 1, kind.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(owner));
    sqlite3_bind_text(stmt, 3, systemPrompt.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, userPrompt.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, contextJson.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(at));
    sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(at + LearningBacklogRules::kRetryIntervalSeconds));
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok ? static_cast<std::int64_t>(sqlite3_last_insert_rowid(db)) : 0;
}

bool LearningBacklog::hasDue(const std::string &kind)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return false;
    sqlite3_stmt *stmt =
        prepare(db, "SELECT 1 FROM learning_backlog WHERE kind=? AND retry_after>0 AND retry_after<=? LIMIT 1;");
    if (stmt == nullptr)
        return false;
    sqlite3_bind_text(stmt, 1, kind.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(now()));
    const bool found = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return found;
}

std::optional<LearningBacklogEntry> LearningBacklog::due(const std::string &kind)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    const std::string sql = std::string("SELECT ") + kColumns +
                            " FROM learning_backlog WHERE kind=? AND retry_after>0 AND retry_after<=? "
                            "ORDER BY retry_after, id LIMIT 1;";
    sqlite3_stmt *stmt = prepare(db, sql.c_str());
    if (stmt == nullptr)
        return std::nullopt;
    sqlite3_bind_text(stmt, 1, kind.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(now()));
    std::optional<LearningBacklogEntry> entry;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        entry = readEntry(stmt);
    sqlite3_finalize(stmt);
    return entry;
}

bool LearningBacklog::done(std::int64_t id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return false;
    sqlite3_stmt *stmt = prepare(db, "DELETE FROM learning_backlog WHERE id=?;");
    if (stmt == nullptr)
        return false;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(id));
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool LearningBacklog::updateContext(std::int64_t id, const std::string &contextJson)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return false;
    sqlite3_stmt *stmt = prepare(db, "UPDATE learning_backlog SET context_json=? WHERE id=?;");
    if (stmt == nullptr)
        return false;
    sqlite3_bind_text(stmt, 1, contextJson.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(id));
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

LearningBacklogEntry LearningBacklog::failedAgain(std::int64_t id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    LearningBacklogEntry entry;
    if (db == nullptr)
        return entry;
    sqlite3_stmt *read = prepare(db, (std::string("SELECT ") + kColumns + " FROM learning_backlog WHERE id=?;").c_str());
    if (read == nullptr)
        return entry;
    sqlite3_bind_int64(read, 1, static_cast<sqlite3_int64>(id));
    if (sqlite3_step(read) == SQLITE_ROW)
        entry = readEntry(read);
    sqlite3_finalize(read);
    if (entry.id == 0)
        return entry;
    ++entry.failures;
    // 存进来那次算第 1 次没成，之后每次重试没成加一：还在 3 次重试以内就 10 分钟后再试，用完等模型恢复
    entry.retryAfter =
        entry.failures <= LearningBacklogRules::kMaxRetries ? now() + LearningBacklogRules::kRetryIntervalSeconds : 0;
    sqlite3_stmt *write = prepare(db, "UPDATE learning_backlog SET failures=?, retry_after=? WHERE id=?;");
    if (write == nullptr)
        return entry;
    sqlite3_bind_int(write, 1, entry.failures);
    sqlite3_bind_int64(write, 2, static_cast<sqlite3_int64>(entry.retryAfter));
    sqlite3_bind_int64(write, 3, static_cast<sqlite3_int64>(id));
    sqlite3_step(write);
    sqlite3_finalize(write);
    return entry;
}

std::size_t LearningBacklog::recovered()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return 0;
    sqlite3_stmt *stmt = prepare(db, "UPDATE learning_backlog SET failures=0, retry_after=?1 "
                                     "WHERE retry_after=0 OR retry_after>?1;");
    if (stmt == nullptr)
        return 0;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(now()));
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    const std::size_t rearmed = static_cast<std::size_t>(sqlite3_changes(db));
    if (rearmed > 0)
        LOG_INFO("学习积压：模型恢复了，" + std::to_string(rearmed) + " 条积压重新排上，一条一条补");
    return rearmed;
}

std::size_t LearningBacklog::expire()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return 0;
    sqlite3_stmt *stmt = prepare(db, "DELETE FROM learning_backlog WHERE stored_at<?;");
    if (stmt == nullptr)
        return 0;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(now() - LearningBacklogRules::kMaxKeepSeconds));
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    const std::size_t dropped = static_cast<std::size_t>(sqlite3_changes(db));
    if (dropped > 0)
        LOG_WARNING("学习积压：" + std::to_string(dropped) + " 条存满 7 天还没补上，丢弃");
    return dropped;
}

std::optional<std::size_t> LearningBacklog::clearOwner(const std::string &kind, std::uint64_t owner)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::optional<std::size_t> removed;
    sqlite3_stmt *stmt =
        db != nullptr ? prepare(db, "DELETE FROM learning_backlog WHERE kind=? AND owner=?;") : nullptr;
    if (stmt != nullptr)
    {
        sqlite3_bind_text(stmt, 1, kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(owner));
        if (sqlite3_step(stmt) == SQLITE_DONE)
            removed = static_cast<std::size_t>(sqlite3_changes(db));
        sqlite3_finalize(stmt);
    }
    if (!removed)
        LOG_ERROR("学习积压：按属主清除失败（" + kind + "）");
    return removed;
}

std::vector<LearningBacklogEntry> LearningBacklog::list(const std::string &kind)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::vector<LearningBacklogEntry> entries;
    if (db == nullptr)
        return entries;
    const std::string sql = std::string("SELECT ") + kColumns + " FROM learning_backlog WHERE kind=? ORDER BY id;";
    sqlite3_stmt *stmt = prepare(db, sql.c_str());
    if (stmt == nullptr)
        return entries;
    sqlite3_bind_text(stmt, 1, kind.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        entries.push_back(readEntry(stmt));
    sqlite3_finalize(stmt);
    return entries;
}
