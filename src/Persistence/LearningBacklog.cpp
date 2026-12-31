#include "LearningBacklog.h"
#include "SchemaUpgrade.h"
#include "SqliteStatement.h"
#include "../Log/Log.h"

#include <ctime>
#include <utility>

namespace
{
constexpr const char *kColumns =
    "id, kind, owner, system_prompt, user_prompt, context_json, stored_at, failures, retry_after";

LearningBacklogEntry readEntry(const SqliteStatement &row)
{
    LearningBacklogEntry entry;
    entry.id = row.integer(0);
    entry.kind = row.text(1);
    entry.owner = static_cast<std::uint64_t>(row.integer(2));
    entry.systemPrompt = row.text(3);
    entry.userPrompt = row.text(4);
    entry.contextJson = row.text(5);
    entry.storedAt = row.integer(6);
    entry.failures = static_cast<int>(row.integer(7));
    entry.retryAfter = row.integer(8);
    return entry;
}

void createTables(sqlite3 *db)
{
    executeSql(db,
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
               "CREATE INDEX IF NOT EXISTS idx_learning_backlog_owner ON learning_backlog(kind, owner);");
}
} // namespace

LearningBacklog::LearningBacklog(const std::string &dbPath, Clock clock)
    : db(openStore(dbPath, "learning_backlog", {createTables}, "没做成的学习不会留下来补做")), clock(std::move(clock))
{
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
    const std::int64_t at = now();
    std::int64_t id = 0;
    const bool stored = writeTogether(db, "存一条学习积压", [&]
    {
        SqliteStatement entry(db, "INSERT INTO learning_backlog "
                                  "(kind, owner, system_prompt, user_prompt, context_json, stored_at, failures, "
                                  "retry_after) VALUES (?, ?, ?, ?, ?, ?, 1, ?);");
        entry.bind(kind, owner, systemPrompt, userPrompt, contextJson, at,
                   at + LearningBacklogRules::kRetryIntervalSeconds);
        id = entry.insert();
    });
    return stored ? id : 0;
}

bool LearningBacklog::hasDue(const std::string &kind)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return false;
    bool found = false;
    readWhole("查有没有到点的学习积压", [&]
    {
        SqliteStatement row(
            db, "SELECT 1 FROM learning_backlog WHERE kind=? AND retry_after>0 AND retry_after<=? LIMIT 1;");
        found = row.bind(kind, now()).next();
    });
    return found;
}

std::optional<LearningBacklogEntry> LearningBacklog::due(const std::string &kind)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    std::optional<LearningBacklogEntry> entry;
    readWhole("读到点的学习积压", [&]
    {
        SqliteStatement row(db, std::string("SELECT ") + kColumns +
                                    " FROM learning_backlog WHERE kind=? AND retry_after>0 AND retry_after<=? "
                                    "ORDER BY retry_after, id LIMIT 1;");
        if (row.bind(kind, now()).next())
            entry = readEntry(row);
    });
    return entry;
}

bool LearningBacklog::done(std::int64_t id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return false;
    return writeTogether(db, "删一条学习积压",
                         [&] { SqliteStatement(db, "DELETE FROM learning_backlog WHERE id=?;").bind(id).run(); });
}

bool LearningBacklog::updateContext(std::int64_t id, const std::string &contextJson)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return false;
    return writeTogether(db, "换学习积压的上下文", [&]
    { SqliteStatement(db, "UPDATE learning_backlog SET context_json=? WHERE id=?;").bind(contextJson, id).run(); });
}

LearningBacklogEntry LearningBacklog::failedAgain(std::int64_t id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return {};
    LearningBacklogEntry entry;
    const bool recorded = writeTogether(db, "给学习积压排下一次重试", [&]
    {
        SqliteStatement row(db, std::string("SELECT ") + kColumns + " FROM learning_backlog WHERE id=?;");
        if (!row.bind(id).next())
            return;
        entry = readEntry(row);
        ++entry.failures;
        // 存进来那次算第 1 次没成，之后每次重试没成加一：还在 3 次重试以内就 10 分钟后再试，用完等模型恢复
        entry.retryAfter = entry.failures <= LearningBacklogRules::kMaxRetries
                               ? now() + LearningBacklogRules::kRetryIntervalSeconds
                               : 0;
        SqliteStatement(db, "UPDATE learning_backlog SET failures=?, retry_after=? WHERE id=?;")
            .bind(entry.failures, entry.retryAfter, id)
            .run();
    });
    return recorded ? entry : LearningBacklogEntry{};
}

std::size_t LearningBacklog::recovered()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return 0;
    std::size_t rearmed = 0;
    const bool written = writeTogether(db, "把学习积压重新排上", [&]
    {
        rearmed = SqliteStatement(db, "UPDATE learning_backlog SET failures=0, retry_after=?1 "
                                      "WHERE retry_after=0 OR retry_after>?1;")
                      .bind(now())
                      .run();
    });
    if (!written)
        return 0;
    if (rearmed > 0)
        LOG_INFO("学习积压：模型恢复了，" + std::to_string(rearmed) + " 条积压重新排上，一条一条补");
    return rearmed;
}

std::size_t LearningBacklog::expire()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return 0;
    std::size_t dropped = 0;
    const bool written = writeTogether(db, "丢掉过期的学习积压", [&]
    {
        dropped = SqliteStatement(db, "DELETE FROM learning_backlog WHERE stored_at<?;")
                      .bind(now() - LearningBacklogRules::kMaxKeepSeconds)
                      .run();
    });
    if (!written)
        return 0;
    if (dropped > 0)
        LOG_WARNING("学习积压：" + std::to_string(dropped) + " 条存满 7 天还没补上，丢弃");
    return dropped;
}

std::optional<std::size_t> LearningBacklog::clearOwner(const std::string &kind, std::uint64_t owner)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
    {
        LOG_ERROR("学习积压：库没打开，没法按属主清除（" + kind + "）");
        return std::nullopt;
    }
    std::size_t removed = 0;
    const bool cleared = writeTogether(db, "按属主清除学习积压（" + kind + "）", [&]
    {
        removed = SqliteStatement(db, "DELETE FROM learning_backlog WHERE kind=? AND owner=?;").bind(kind, owner).run();
    });
    if (!cleared)
        return std::nullopt;
    return removed;
}

std::optional<std::vector<LearningBacklogEntry>> LearningBacklog::list(const std::string &kind)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    std::vector<LearningBacklogEntry> entries;
    const bool read = readWhole("读全部学习积压", [&]
    {
        SqliteStatement rows(db, std::string("SELECT ") + kColumns + " FROM learning_backlog WHERE kind=? ORDER BY id;");
        rows.bind(kind);
        while (rows.next())
            entries.push_back(readEntry(rows));
    });
    if (!read)
        return std::nullopt;
    return entries;
}
