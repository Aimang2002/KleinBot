#ifndef AFFECT_KNOWLEDGE_ROWS_H
#define AFFECT_KNOWLEDGE_ROWS_H

/*
 * 认识账本两张表的读写：一行怎么读、怎么找、怎么写下一个新版本，以及从历史里数出作者与检验次数。
 * 只给账本自己的实现用（KnowledgeLedger、KnowledgeChanges）：都要在账本锁里调，写的还要在事务里。
 * 例外是 authorFrom 与 tallyChecks：它们不碰库，学习页的统计（LearningReport）也用，两边才数得一样。
 */
#include "KnowledgeLedger.h"

#include <sqlite3.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace affect
{
namespace knowledge_rows
{
// 预编译语句的 RAII 外壳
struct Statement
{
    sqlite3_stmt *handle = nullptr;
    Statement(sqlite3 *db, const char *sql);
    ~Statement() { sqlite3_finalize(handle); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;
    explicit operator bool() const { return handle != nullptr; }
    bool text(int index, const std::string &value);
    bool integer(int index, std::int64_t value);
    bool real(int index, double value);
    std::string columnText(int index) const;
};

bool exec(sqlite3 *db, const char *sql);

std::optional<KnowledgeEntry> entryById(sqlite3 *db, std::int64_t id);
std::optional<KnowledgeEntry> entryByKey(sqlite3 *db, const std::string &kind, std::uint64_t scopeGroup,
                                         std::uint64_t scopeUser, const std::string &key);
// 这个作用域里现在就是这一句的那条。认的是当前正文，不是 key：改写只换正文，key 还是最初那句的哈希。
// 有几条一样的（按编号改写可以改成一样）：在用的优先，其次是教导的——部署者撤回的，回想不能借另一条写回来
std::optional<KnowledgeEntry> entryByText(sqlite3 *db, const std::string &kind, std::uint64_t scopeGroup,
                                          std::uint64_t scopeUser, const std::string &text);
// where 为空 = 全部
std::vector<KnowledgeEntry> entriesWhere(sqlite3 *db, const std::string &where,
                                         const std::function<bool(Statement &)> &bind);
// 这个作用域（kind, scope_group, scope_user）里 active 的条数；规模上限用（ADR-034：满了拒绝新增）
std::size_t activeInScope(sqlite3 *db, const std::string &kind, std::uint64_t scopeGroup,
                          std::uint64_t scopeUser);

// 新的在前
std::vector<KnowledgeHistoryRow> historyDesc(sqlite3 *db, std::int64_t id);
// 当前起作用的作者（见 KnowledgeLedger::authorOf）；rows 新的在前
std::string authorFrom(const std::vector<KnowledgeHistoryRow> &rows);
// 检验记录（ADR-040）：这一条立起来以来成立、不成立各几次。rows 新的在前，数到新增、合并或回滚的那一行为止。
// 改写（modify）不截断：改几个字不该把之前的不成立一笔勾销（ADR-042）
void tallyChecks(const std::vector<KnowledgeHistoryRow> &rows, int &held, int &failed);
bool isCheckOp(const std::string &op); // confirm / contradict

// 写一个新版本：当前表插入或更新，历史表追加一行（结果状态）。新增的写完后 entry 带上编号
bool writeVersion(sqlite3 *db, KnowledgeEntry &entry, bool isNew, const std::string &change,
                  const std::string &origin, const nlohmann::json &evidence, const std::string &runId,
                  std::int64_t now);

void createTables(sqlite3 *db);
} // namespace knowledge_rows
} // namespace affect

#endif // AFFECT_KNOWLEDGE_ROWS_H
