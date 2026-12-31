#include "SqliteStatement.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"

namespace
{
void require(sqlite3 *db, bool ok)
{
    if (!ok)
        throw SqliteError(db);
}

// 离开时事务还开着就撤销：没走到提交、提交没成、中途抛了别的异常都算
struct RollbackIfOpen
{
    sqlite3 *const db;
    ~RollbackIfOpen()
    {
        if (sqlite3_get_autocommit(db) == 0)
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
};
} // namespace

SqliteStatement::SqliteStatement(sqlite3 *db, const std::string &sql) : db(db)
{
    require(db, sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK);
}

bool SqliteStatement::next()
{
    const int result = sqlite3_step(stmt);
    require(db, result == SQLITE_ROW || result == SQLITE_DONE);
    return result == SQLITE_ROW;
}

std::size_t SqliteStatement::run()
{
    while (next())
    {
    }
    return static_cast<std::size_t>(sqlite3_changes(db));
}

std::int64_t SqliteStatement::insert()
{
    run();
    return sqlite3_last_insert_rowid(db);
}

std::string SqliteStatement::text(int column) const
{
    const unsigned char *value = sqlite3_column_text(stmt, column);
    return value != nullptr ? reinterpret_cast<const char *>(value) : std::string();
}

void SqliteStatement::bindOne(int index, std::int64_t value)
{
    require(db, sqlite3_bind_int64(stmt, index, value) == SQLITE_OK);
}

void SqliteStatement::bindOne(int index, double value)
{
    require(db, sqlite3_bind_double(stmt, index, value) == SQLITE_OK);
}

void SqliteStatement::bindOne(int index, const std::string &value)
{
    require(db, sqlite3_bind_text(stmt, index, value.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
}

void SqliteStatement::bindOne(int index, const std::optional<std::int64_t> &value)
{
    if (value)
        bindOne(index, *value);
    else
        require(db, sqlite3_bind_null(stmt, index) == SQLITE_OK);
}

void executeSql(sqlite3 *db, const std::string &sql)
{
    require(db, sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
}

bool writeTogether(sqlite3 *db, const std::string &purpose, const std::function<void()> &write)
{
    const RollbackIfOpen rollback{db};
    try
    {
        executeSql(db, "BEGIN IMMEDIATE;");
        write();
        executeSql(db, "COMMIT;");
        return true;
    }
    catch (const SqliteError &error)
    {
        LOG_ERROR(purpose + "没成：" + log_text::reasonOf(error));
        return false;
    }
}

bool readWhole(const std::string &purpose, const std::function<void()> &read)
{
    try
    {
        read();
        return true;
    }
    catch (const SqliteError &error)
    {
        LOG_ERROR(purpose + "没成：" + log_text::reasonOf(error));
        return false;
    }
}
