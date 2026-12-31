#ifndef SCHEMA_UPGRADE_H
#define SCHEMA_UPGRADE_H

/*
 * 各个存储模块共用的“打开库、建表、升级表结构”（ADR-057）。
 *
 * 这些模块打开的是同一个库文件，各管各的表，所以版本也各记各的：schema_meta 表里一个模块一行。
 * 每个模块给出一串有顺序的步骤，第 1 步把表从第 0 版（没有记录）升到第 1 版，第 2 步升到第 2 版，依此类推。
 * 以后要加列、加表，在末尾接一步；已有的步骤不要改，升过的库不会再跑它们。
 */
#include "SqliteConnection.h"

#include <functional>
#include <string>
#include <vector>

// 一步升级。在事务里运行，自己不要开事务；没成就抛 SqliteError，这一步做过的全部撤销
using SchemaStep = std::function<void(sqlite3 *)>;

// 打开库并把这个模块的表升到最新。不抛异常：打不开或没升成时记 ERROR，返回没打开的连接。
// component 是模块在 schema_meta 里的名字，定了就不能改；consequence 写进日志，说明没打开时会怎样
SqliteConnection openStore(const std::string &path, const std::string &component,
                           const std::vector<SchemaStep> &steps, const std::string &consequence,
                           int busyTimeoutMs = SqliteConnection::kDefaultBusyTimeoutMs);

// 只做升级这一段，返回表能不能用。已经是最新时只读一次版本，不写库、不等写锁
bool upgradeSchema(sqlite3 *db, const std::string &component, const std::vector<SchemaStep> &steps);

// 下面两个给步骤用，出错抛 SqliteError
bool hasColumn(sqlite3 *db, const std::string &table, const std::string &column);
// 已经有这一列就什么都不做
void addColumnIfMissing(sqlite3 *db, const std::string &table, const std::string &column,
                        const std::string &definition);

#endif // SCHEMA_UPGRADE_H
