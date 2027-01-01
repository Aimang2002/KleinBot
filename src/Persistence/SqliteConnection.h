#ifndef SQLITE_CONNECTION_H
#define SQLITE_CONNECTION_H

#include <memory>
#include <sqlite3.h>
#include <string>

// 一条数据库连接，析构时关闭。没打开时等于空指针；打开后直接当 sqlite3 * 传给 sqlite3_* 函数
class SqliteConnection
{
public:
    static constexpr int kDefaultBusyTimeoutMs = 5000; // 别的连接占着写锁时，最多等这么久

    SqliteConnection() = default;

    // 打开一个库，没有文件就新建，并切到 WAL。打不开抛 SqliteError；切不到 WAL 只记 WARNING，照常能用
    static SqliteConnection openOrCreate(const std::string &path, int busyTimeoutMs = kDefaultBusyTimeoutMs);
    // 打开已经有的库：不新建文件，也不改它的日志模式。打不开抛 SqliteError
    static SqliteConnection openExisting(const std::string &path);
    // 只读打开已经有的库：经这条连接写什么都会报错。打不开抛 SqliteError
    static SqliteConnection openReadOnly(const std::string &path);

    operator sqlite3 *() const { return handle.get(); }

private:
    SqliteConnection(const std::string &path, int flags, int busyTimeoutMs);

    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> handle{nullptr, sqlite3_close};
};

#endif // SQLITE_CONNECTION_H
