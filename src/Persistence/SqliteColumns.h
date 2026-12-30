#ifndef SQLITE_COLUMNS_H
#define SQLITE_COLUMNS_H

#include <sqlite3.h>
#include <string>

// 给以前建的表补一列；已经有了就什么都不做。补不上时记 ERROR、返回假
bool addColumnIfMissing(sqlite3 *db, const std::string &table, const std::string &column,
                        const std::string &definition);

#endif // SQLITE_COLUMNS_H
