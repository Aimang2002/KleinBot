#include "SqliteConnection.h"
#include "SqliteStatement.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"

namespace
{
// WAL 让读写互不阻塞。设不上时库照样能用，只是并发时等得更多，所以说一声就继续
void switchToWal(sqlite3 *db)
{
    std::string reason;
    try
    {
        SqliteStatement statement(db, "PRAGMA journal_mode=WAL;");
        // 换不过去时它不一定报错，而是返回现在的模式
        const std::string mode = statement.next() ? statement.text(0) : "";
        if (mode == "wal")
            return;
        reason = "现在是 " + mode;
    }
    catch (const SqliteError &error)
    {
        reason = log_text::reasonOf(error);
    }
    LOG_WARNING("数据库没能切到 WAL 模式，照常使用：" + reason);
}
} // namespace

SqliteConnection::SqliteConnection(const std::string &path, int flags, int busyTimeoutMs)
{
    sqlite3 *opened = nullptr;
    const int result = sqlite3_open_v2(path.c_str(), &opened, flags, nullptr);
    handle.reset(opened); // 打不开时 SQLite 也会给一个连接，同样要关
    if (result != SQLITE_OK)
        throw SqliteError(opened);
    sqlite3_busy_timeout(opened, busyTimeoutMs);
}

SqliteConnection SqliteConnection::openOrCreate(const std::string &path, int busyTimeoutMs)
{
    SqliteConnection connection(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, busyTimeoutMs);
    switchToWal(connection);
    return connection;
}

SqliteConnection SqliteConnection::openExisting(const std::string &path)
{
    return SqliteConnection(path, SQLITE_OPEN_READWRITE, kDefaultBusyTimeoutMs);
}

SqliteConnection SqliteConnection::openReadOnly(const std::string &path)
{
    return SqliteConnection(path, SQLITE_OPEN_READONLY, kDefaultBusyTimeoutMs);
}
