#include "ReminderStore.h"
#include "SchemaUpgrade.h"
#include "SqliteStatement.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"

#include <cstddef>
#include <ctime>

namespace
{
// 还会触发：等着的，和正在送这一次、之后还有下一次的重复提醒
constexpr const char *kWillTrigger =
    "(state='waiting' OR (state='sending' AND repeat_rule<>'none'))";

void createTables(sqlite3 *db)
{
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS reminders ("
               " id INTEGER PRIMARY KEY AUTOINCREMENT,"
               " user_id INTEGER NOT NULL,"
               " content TEXT NOT NULL,"
               " trigger_at INTEGER NOT NULL,"
               " repeat_rule TEXT NOT NULL DEFAULT 'none',"
               " created_at INTEGER NOT NULL,"
               " state TEXT NOT NULL DEFAULT 'waiting',"
               " occurrence_at INTEGER NOT NULL DEFAULT 0,"
               " attempts INTEGER NOT NULL DEFAULT 0,"
               " origin TEXT NOT NULL DEFAULT '');");
    // 送达状态（#27）：之前建的表没有这三列。都带默认值，旧程序照常读写这张表；旧行就是“等着触发”
    addColumnIfMissing(db, "reminders", "state", "TEXT NOT NULL DEFAULT 'waiting'");
    addColumnIfMissing(db, "reminders", "occurrence_at", "INTEGER NOT NULL DEFAULT 0");
    addColumnIfMissing(db, "reminders", "attempts", "INTEGER NOT NULL DEFAULT 0");
    executeSql(db, "CREATE INDEX IF NOT EXISTS idx_reminders_due ON reminders(trigger_at);");
    executeSql(db, "CREATE INDEX IF NOT EXISTS idx_reminders_user ON reminders(user_id, trigger_at);");
}

// 之前建的表没有“在哪设的”这一列；旧行为空，算不知道。
// 不放进升级步骤：那里没成就整个不可用，而少了这一列提醒照样能响，不值得为它停掉
bool addOriginColumn(sqlite3 *db)
{
    try
    {
        addColumnIfMissing(db, "reminders", "origin", "TEXT NOT NULL DEFAULT ''");
        return true;
    }
    catch (const SqliteError &error)
    {
        LOG_ERROR("提醒表补不上来源列，照常提醒，只是不知道在哪设的：" + log_text::reasonOf(error));
        return false;
    }
}
}

ReminderStore::ReminderStore(const std::string &dbPath)
    : db(openStore(dbPath, "reminder", {createTables}, "提醒将不可持久化"))
{
    if (db != nullptr)
        hasOriginColumn = addOriginColumn(db);
}

std::string ReminderStore::selectColumns() const
{
    // 列的顺序与 rowToRecord 一致
    return std::string("SELECT id, user_id, content, trigger_at, repeat_rule, created_at,"
                       " state, occurrence_at, attempts, ") +
           (hasOriginColumn ? "origin" : "''") + " FROM reminders ";
}

ReminderRecord ReminderStore::rowToRecord(sqlite3_stmt *stmt)
{
    ReminderRecord record;
    record.id = static_cast<int64_t>(sqlite3_column_int64(stmt, 0));
    record.user_id = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
    record.content = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
    record.trigger_at = static_cast<int64_t>(sqlite3_column_int64(stmt, 3));
    const char *repeat = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 4));
    record.repeat_rule = repeat ? repeat : "none";
    record.created_at = static_cast<int64_t>(sqlite3_column_int64(stmt, 5));
    record.state = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 6));
    record.occurrence_at = static_cast<int64_t>(sqlite3_column_int64(stmt, 7));
    record.attempts = sqlite3_column_int(stmt, 8);
    record.origin = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 9));
    return record;
}

int64_t ReminderStore::insert(uint64_t user_id, const std::string &content,
                              int64_t trigger_at, const std::string &repeat_rule,
                              const std::string &origin)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return 0;
    const char *sql =
        hasOriginColumn
            ? "INSERT INTO reminders (user_id, content, trigger_at, repeat_rule, created_at, origin) "
              "VALUES (?,?,?,?,?,?);"
            : "INSERT INTO reminders (user_id, content, trigger_at, repeat_rule, created_at) "
              "VALUES (?,?,?,?,?);";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("reminders insert prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return 0;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    sqlite3_bind_text(stmt, 2, content.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(trigger_at));
    sqlite3_bind_text(stmt, 4, repeat_rule.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(std::time(nullptr)));
    if (hasOriginColumn)
        sqlite3_bind_text(stmt, 6, origin.c_str(), -1, SQLITE_TRANSIENT);
    int64_t insertedId = 0;
    if (sqlite3_step(stmt) != SQLITE_DONE)
        LOG_ERROR("reminders insert step 失败：" + std::string(sqlite3_errmsg(db)));
    else
        insertedId = static_cast<int64_t>(sqlite3_last_insert_rowid(db));
    sqlite3_finalize(stmt);
    return insertedId;
}

std::vector<ReminderRecord> ReminderStore::listForUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::vector<ReminderRecord> out;
    if (!db)
        return out;
    const std::string sql = selectColumns() + "WHERE user_id=? AND (" + kWillTrigger +
                            " OR state='failed') ORDER BY trigger_at ASC, id ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("reminders listForUser prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return out;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back(rowToRecord(stmt));
    sqlite3_finalize(stmt);
    return out;
}

std::size_t ReminderStore::countForUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::size_t count = 0;
    if (!db)
        return count;
    const std::string sql =
        std::string("SELECT COUNT(*) FROM reminders WHERE user_id=? AND ") + kWillTrigger + ";";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("reminders countForUser prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return count;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = static_cast<std::size_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return count;
}

std::vector<ReminderRecord> ReminderStore::loadPending()
{
    return loadByState(reminder_state::kWaiting);
}

std::vector<ReminderRecord> ReminderStore::loadSending()
{
    return loadByState(reminder_state::kSending);
}

std::vector<ReminderRecord> ReminderStore::loadByState(const char *state)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::vector<ReminderRecord> out;
    if (!db)
        return out;
    const std::string sql =
        selectColumns() + "WHERE state=? ORDER BY trigger_at ASC, id ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("reminders loadByState prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return out;
    }
    sqlite3_bind_text(stmt, 1, state, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back(rowToRecord(stmt));
    sqlite3_finalize(stmt);
    return out;
}

bool ReminderStore::updateRow(const char *operation, const char *sql, const std::vector<int64_t> &values)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("reminders " + std::string(operation) + " prepare 失败：" +
                  std::string(sqlite3_errmsg(db)));
        return false;
    }
    int index = 1;
    for (const int64_t value : values)
        sqlite3_bind_int64(stmt, index++, static_cast<sqlite3_int64>(value));
    const bool done = sqlite3_step(stmt) == SQLITE_DONE;
    if (!done)
        LOG_ERROR("reminders " + std::string(operation) + " step 失败：" +
                  std::string(sqlite3_errmsg(db)));
    const bool changed = done && sqlite3_changes(db) > 0;
    sqlite3_finalize(stmt);
    return changed;
}

bool ReminderStore::deleteById(int64_t id)
{
    return updateRow("delete", "DELETE FROM reminders WHERE id=?;", {id});
}

bool ReminderStore::updateTrigger(int64_t id, int64_t trigger_at)
{
    return updateRow("updateTrigger",
                     "UPDATE reminders SET trigger_at=?, state='waiting', occurrence_at=0, attempts=0"
                     " WHERE id=?;",
                     {trigger_at, id});
}

bool ReminderStore::markSending(int64_t id, int64_t occurrence_at, int attempts, int64_t nextTrigger)
{
    return updateRow("markSending",
                     "UPDATE reminders SET state='sending', occurrence_at=?, attempts=?, trigger_at=?"
                     " WHERE id=?;",
                     {occurrence_at, attempts, nextTrigger, id});
}

bool ReminderStore::scheduleRetry(int64_t id, int64_t retryAt)
{
    return updateRow("scheduleRetry",
                     "UPDATE reminders SET state='waiting', trigger_at=? WHERE id=?;", {retryAt, id});
}

bool ReminderStore::markFailed(int64_t id)
{
    return updateRow("markFailed", "UPDATE reminders SET state='failed' WHERE id=?;", {id});
}

bool ReminderStore::finishOccurrence(int64_t id)
{
    return updateRow("finishOccurrence",
                     "UPDATE reminders SET state='waiting', occurrence_at=0, attempts=0 WHERE id=?;",
                     {id});
}
