#ifndef SQLITE_STATEMENT_H
#define SQLITE_STATEMENT_H

/*
 * 一条 SQL 从准备、绑定到执行。任何一步没成都抛 SqliteError，所以不用每句都查返回值：
 * 写放进 writeTogether，哪一句没成就整串撤销、返回假；读放进 readWhole，没读完就返回假。
 */
#include <cstdint>
#include <functional>
#include <optional>
#include <sqlite3.h>
#include <stdexcept>
#include <string>

class SqliteError : public std::runtime_error
{
public:
    explicit SqliteError(sqlite3 *db) : std::runtime_error(sqlite3_errmsg(db)) {}
};

class SqliteStatement
{
public:
    SqliteStatement(sqlite3 *db, const std::string &sql);
    ~SqliteStatement() { sqlite3_finalize(stmt); }
    SqliteStatement(const SqliteStatement &) = delete;
    SqliteStatement &operator=(const SqliteStatement &) = delete;

    // 按顺序绑定各个参数
    template <typename... Values>
    SqliteStatement &bind(const Values &...values)
    {
        (bindOne(++bound, values), ...);
        return *this;
    }
    // 走到下一行；没有了返回假
    bool next();
    // 执行到底，返回改动的行数
    std::size_t run();
    // 执行一条插入，返回新行的行号
    std::int64_t insert();

    std::int64_t integer(int column) const { return sqlite3_column_int64(stmt, column); }
    double real(int column) const { return sqlite3_column_double(stmt, column); }
    std::string text(int column) const; // NULL 当作空

private:
    void bindOne(int index, bool value) { bindOne(index, static_cast<std::int64_t>(value)); }
    void bindOne(int index, int value) { bindOne(index, static_cast<std::int64_t>(value)); }
    void bindOne(int index, std::int64_t value);
    void bindOne(int index, std::uint64_t value) { bindOne(index, static_cast<std::int64_t>(value)); }
    void bindOne(int index, double value);
    void bindOne(int index, const char *value) { bindOne(index, std::string(value)); }
    void bindOne(int index, const std::string &value);
    void bindOne(int index, const std::optional<std::int64_t> &value); // 空 = NULL

    sqlite3 *const db;
    sqlite3_stmt *stmt = nullptr;
    int bound = 0;
};

// 执行一条或几条不带参数、不取结果的 SQL；哪一条没成就抛 SqliteError，后面的不再执行
void executeSql(sqlite3 *db, const std::string &sql);

// 离开时事务还开着就撤销：没走到提交、提交没成、中途抛了别的异常都算。
// 一般用 writeTogether；自己开事务的，开之前或刚开完就放一个
struct RollbackIfOpen
{
    sqlite3 *const db;
    explicit RollbackIfOpen(sqlite3 *db) : db(db) {}
    ~RollbackIfOpen();
    RollbackIfOpen(const RollbackIfOpen &) = delete;
    RollbackIfOpen &operator=(const RollbackIfOpen &) = delete;
};

// 在一个事务里做完 write；其中抛出 SqliteError 就整串撤销、记 ERROR（“<purpose>没成：…”）、返回假
bool writeTogether(sqlite3 *db, const std::string &purpose, const std::function<void()> &write);

// 做完 read；其中抛出 SqliteError 就记 ERROR（“<purpose>没成：…”）、返回假。
// 返回假时 read 可能已经读到了一部分：那不是全部，调用方要丢掉，不能当成读完了
bool readWhole(const std::string &purpose, const std::function<void()> &read);

#endif // SQLITE_STATEMENT_H
