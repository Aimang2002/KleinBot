// 测试里的数据库不等数据真正落到磁盘（PRAGMA synchronous=OFF）。
// 每次提交都等落盘只防突然断电，哪个用例都验不了；临时库又小又多，光等落盘就占了一多半时间。
// 生产代码不变：只有这个测试程序里新开的连接会这样
#include <sqlite3.h>

namespace
{
int skipDiskSync(sqlite3 *db, const char **, const sqlite3_api_routines *)
{
    // 有的用例故意给坏库、给锁住的库，这一句就会失败。失败不能算在打开头上：
    // SQLite 看的是连接上最近一次的错误码，再做一句一定成的把它清掉
    if (sqlite3_exec(db, "PRAGMA synchronous=OFF;", nullptr, nullptr, nullptr) != SQLITE_OK)
        sqlite3_exec(db, "SELECT 1;", nullptr, nullptr, nullptr);
    return SQLITE_OK;
}

// 每个新连接打开时 SQLite 都会调它一次
[[maybe_unused]] const int registered = sqlite3_auto_extension(reinterpret_cast<void (*)()>(skipDiskSync));
} // namespace
