#include "ReminderStore.h"
#include "SchemaUpgrade.h"
#include "SqliteStatement.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"

#include <cstddef>
#include <ctime>

namespace
{
ReminderRecord readRecord(const SqliteStatement &row)
{
    ReminderRecord record;
    record.id = row.integer(0);
    record.user_id = static_cast<uint64_t>(row.integer(1));
    record.content = row.text(2);
    record.trigger_at = row.integer(3);
    record.repeat_rule = row.text(4);
    record.created_at = row.integer(5);
    record.state = row.text(6);
    record.occurrence_at = row.integer(7);
    record.attempts = static_cast<int>(row.integer(8));
    record.origin = row.text(9);
    return record;
}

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
    // 列的顺序与 readRecord 一致
    return std::string("SELECT id, user_id, content, trigger_at, repeat_rule, created_at,"
                       " state, occurrence_at, attempts, ") +
           (hasOriginColumn ? "origin" : "''") + " FROM reminders ";
}

int64_t ReminderStore::insert(uint64_t user_id, const std::string &content,
                              int64_t trigger_at, const std::string &repeat_rule,
                              const std::string &origin)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return 0;
    int64_t id = 0;
    const bool stored = writeTogether(db, "存一条提醒", [&]
    {
        SqliteStatement reminder(
            db, hasOriginColumn
                    ? "INSERT INTO reminders (user_id, content, trigger_at, repeat_rule, created_at, origin) "
                      "VALUES (?,?,?,?,?,?);"
                    : "INSERT INTO reminders (user_id, content, trigger_at, repeat_rule, created_at) "
                      "VALUES (?,?,?,?,?);");
        reminder.bind(user_id, content, trigger_at, repeat_rule, static_cast<int64_t>(std::time(nullptr)));
        if (hasOriginColumn)
            reminder.bind(origin);
        id = reminder.insert();
    });
    return stored ? id : 0;
}

std::optional<std::vector<ReminderRecord>> ReminderStore::listForUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    std::vector<ReminderRecord> records;
    const bool read = readWhole("读一个人的提醒", [&]
    {
        SqliteStatement rows(db, selectColumns() + "WHERE user_id=? AND (" + kWillTrigger +
                                     " OR state='failed') ORDER BY trigger_at ASC, id ASC;");
        rows.bind(user_id);
        while (rows.next())
            records.push_back(readRecord(rows));
    });
    if (!read)
        return std::nullopt;
    return records;
}

std::optional<std::size_t> ReminderStore::countForUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    std::size_t count = 0;
    const bool read = readWhole("数一个人的提醒", [&]
    {
        SqliteStatement row(
            db, std::string("SELECT COUNT(*) FROM reminders WHERE user_id=? AND ") + kWillTrigger + ";");
        if (row.bind(user_id).next())
            count = static_cast<std::size_t>(row.integer(0));
    });
    if (!read)
        return std::nullopt;
    return count;
}

std::optional<std::vector<ReminderRecord>> ReminderStore::loadPending()
{
    return loadByState(reminder_state::kWaiting);
}

std::optional<std::vector<ReminderRecord>> ReminderStore::loadSending()
{
    return loadByState(reminder_state::kSending);
}

std::optional<std::vector<ReminderRecord>> ReminderStore::loadByState(const char *state)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    std::vector<ReminderRecord> records;
    const bool read = readWhole(std::string("读状态为 ") + state + " 的提醒", [&]
    {
        SqliteStatement rows(db, selectColumns() + "WHERE state=? ORDER BY trigger_at ASC, id ASC;");
        rows.bind(state);
        while (rows.next())
            records.push_back(readRecord(rows));
    });
    if (!read)
        return std::nullopt;
    return records;
}

bool ReminderStore::updateRow(const std::string &purpose, const char *sql, const std::vector<int64_t> &values)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return false;
    std::size_t changed = 0;
    const bool written = writeTogether(db, purpose, [&]
    {
        SqliteStatement row(db, sql);
        for (const int64_t value : values)
            row.bind(value);
        changed = row.run();
    });
    return written && changed > 0;
}

bool ReminderStore::deleteById(int64_t id)
{
    return updateRow("删一条提醒", "DELETE FROM reminders WHERE id=?;", {id});
}

bool ReminderStore::updateTrigger(int64_t id, int64_t trigger_at)
{
    return updateRow("把提醒滚动到下一次",
                     "UPDATE reminders SET trigger_at=?, state='waiting', occurrence_at=0, attempts=0"
                     " WHERE id=?;",
                     {trigger_at, id});
}

bool ReminderStore::markSending(int64_t id, int64_t occurrence_at, int attempts, int64_t nextTrigger)
{
    return updateRow("把提醒标成发送中",
                     "UPDATE reminders SET state='sending', occurrence_at=?, attempts=?, trigger_at=?"
                     " WHERE id=?;",
                     {occurrence_at, attempts, nextTrigger, id});
}

bool ReminderStore::scheduleRetry(int64_t id, int64_t retryAt)
{
    return updateRow("给提醒排重试",
                     "UPDATE reminders SET state='waiting', trigger_at=? WHERE id=?;", {retryAt, id});
}

bool ReminderStore::markFailed(int64_t id)
{
    return updateRow("把提醒标成没送到", "UPDATE reminders SET state='failed' WHERE id=?;", {id});
}

bool ReminderStore::finishOccurrence(int64_t id)
{
    return updateRow("把提醒的这一次标成结束",
                     "UPDATE reminders SET state='waiting', occurrence_at=0, attempts=0 WHERE id=?;",
                     {id});
}
