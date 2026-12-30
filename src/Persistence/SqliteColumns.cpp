#include "SqliteColumns.h"
#include "../Log/Log.h"

namespace
{
bool hasColumn(sqlite3 *db, const std::string &table, const std::string &column)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, ("PRAGMA table_info(" + table + ");").c_str(), -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    bool found = false;
    while (!found && sqlite3_step(stmt) == SQLITE_ROW)
    {
        const unsigned char *name = sqlite3_column_text(stmt, 1);
        found = name != nullptr && column == reinterpret_cast<const char *>(name);
    }
    sqlite3_finalize(stmt);
    return found;
}
} // namespace

bool addColumnIfMissing(sqlite3 *db, const std::string &table, const std::string &column,
                        const std::string &definition)
{
    if (hasColumn(db, table, column))
        return true;
    const std::string sql = "ALTER TABLE " + table + " ADD COLUMN " + column + " " + definition + ";";
    char *error = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error) == SQLITE_OK)
        return true;
    LOG_ERROR("补列失败（" + table + "." + column + "）：" + std::string(error ? error : "?"));
    sqlite3_free(error);
    return false;
}
