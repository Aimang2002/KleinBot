#include "SchemaUpgrade.h"
#include "SqliteStatement.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../utils/FsUtil.h"

#include <cstdint>

namespace
{
// 库里记着的版本；没有 schema_meta 表（以前的库）或没有这一行都算第 0 版
std::int64_t storedVersion(sqlite3 *db, const std::string &component)
{
    if (!SqliteStatement(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='schema_meta';").next())
        return 0;
    SqliteStatement statement(db, "SELECT version FROM schema_meta WHERE component=?;");
    statement.bind(component);
    return statement.next() ? statement.integer(0) : 0;
}

void saveVersion(sqlite3 *db, const std::string &component, std::int64_t version)
{
    executeSql(db, "CREATE TABLE IF NOT EXISTS schema_meta ("
                   " component TEXT PRIMARY KEY,"
                   " version INTEGER NOT NULL);");
    SqliteStatement(db, "INSERT INTO schema_meta (component, version) VALUES (?, ?) "
                        "ON CONFLICT(component) DO UPDATE SET version=excluded.version;")
        .bind(component, version)
        .run();
}
} // namespace

bool upgradeSchema(sqlite3 *db, const std::string &component, const std::vector<SchemaStep> &steps)
{
    const auto latest = static_cast<std::int64_t>(steps.size());
    std::int64_t version = 0;
    try
    {
        version = storedVersion(db, component);
    }
    catch (const SqliteError &error)
    {
        LOG_ERROR("读不出表结构的版本（" + component + "）：" + log_text::reasonOf(error));
        return false;
    }

    while (version < latest)
    {
        const std::string purpose = "表结构升级（" + component + "，第 " + std::to_string(version) + " 版到第 " +
                                    std::to_string(version + 1) + " 版）";
        const bool done = writeTogether(db, purpose, [&]
            {
                // 等写锁的时候，别的连接可能已经升过了：以拿到锁之后读到的为准
                const std::int64_t current = storedVersion(db, component);
                if (current != version)
                {
                    version = current;
                    return;
                }
                steps[static_cast<std::size_t>(version)](db);
                saveVersion(db, component, version + 1);
                ++version;
            });
        if (!done)
            return false;
    }

    // 换回旧程序时会这样。升级以加表加列为主，旧程序照样能读写；不打开等于让她忘掉所有事
    if (version > latest)
        LOG_WARNING("表结构比程序新，不改动、照常使用（" + component + "：库里第 " + std::to_string(version) +
                    " 版，程序认识到第 " + std::to_string(latest) + " 版）");
    return true;
}

SqliteConnection openStore(const std::string &path, const std::string &component,
                           const std::vector<SchemaStep> &steps, const std::string &consequence, int busyTimeoutMs)
{
    utils::ensureParentDirectories(path);
    try
    {
        SqliteConnection connection = SqliteConnection::openOrCreate(path, busyTimeoutMs);
        if (upgradeSchema(connection, component, steps))
            return connection;
        LOG_ERROR("数据库的表没准备好，" + consequence);
    }
    catch (const SqliteError &error)
    {
        LOG_ERROR("数据库打不开，" + consequence + "：" + log_text::reasonOf(error));
    }
    return {};
}

bool hasColumn(sqlite3 *db, const std::string &table, const std::string &column)
{
    SqliteStatement columns(db, "PRAGMA table_info(" + table + ");");
    while (columns.next())
        if (columns.text(1) == column)
            return true;
    return false;
}

void addColumnIfMissing(sqlite3 *db, const std::string &table, const std::string &column,
                        const std::string &definition)
{
    if (!hasColumn(db, table, column))
        executeSql(db, "ALTER TABLE " + table + " ADD COLUMN " + column + " " + definition + ";");
}
