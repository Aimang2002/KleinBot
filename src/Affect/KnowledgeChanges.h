#ifndef AFFECT_KNOWLEDGE_CHANGES_H
#define AFFECT_KNOWLEDGE_CHANGES_H

/*
 * 认识账本的一次运行里，每一条改动怎么落：先对照账本现在的状态核对，再写。每种操作一个函数。
 * 只给 KnowledgeLedger::apply 用：调用时已经过了代码护栏、在账本锁与写事务里。
 * 核对不过的单条不收、其余照常；库没写进去就停下，由调用方把整次撤销。
 */
#include "KnowledgeLedger.h"

#include <sqlite3.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace affect
{
class KnowledgeChangeWriter
{
public:
    // db 与 context 须比本对象活得久；runId 写进每一行历史
    KnowledgeChangeWriter(sqlite3 *db, const KnowledgeRunContext &context, std::string runId);

    // change 是过了护栏的那一份：按编号改的，kind 已经换成护栏读到的那条自己的。
    // 返回 false = 库没写进去。没收时 rejected 写原因；写成了时 written / applied 各添一项
    bool write(const KnowledgeChange &change, std::int64_t at, std::string &rejected, KnowledgeRunResult &result);

private:
    // 核对通过之后要写的那一版；rejected 非空 = 不收，其余各项没有意义
    struct Planned
    {
        std::string rejected;
        std::string recordedAs; // 历史里记的 change
        KnowledgeEntry entry;
        bool isNew = false;
    };
    struct Merging
    {
        std::string rejected;
        std::vector<KnowledgeEntry> sources;
        KnowledgeEntry merged;
        bool isNew = false;
    };

    // ---- 除合并以外：找到要动的那一条 → 每种操作各自核对 → 写一版 ----
    std::optional<KnowledgeEntry> locate(const KnowledgeChange &change, std::string &rejected) const;
    Planned plan(const KnowledgeChange &change, std::int64_t at) const;
    Planned planAdd(const KnowledgeChange &change, const std::optional<KnowledgeEntry> &same, std::int64_t at) const;
    Planned planModify(const KnowledgeChange &change, const KnowledgeEntry &existing, std::int64_t at) const;
    Planned planTaughtAgain(const KnowledgeEntry &existing, std::int64_t at) const;
    static Planned planCheck(const KnowledgeChange &change, const KnowledgeEntry &existing, std::int64_t at);
    static Planned planRetire(const KnowledgeEntry &existing);
    static Planned planWithdraw(const KnowledgeEntry &existing);

    // ---- 合并（只有整理能用）：新增一条全局的习惯，被合并的放下并记下去向 ----
    Merging planMerge(const KnowledgeChange &change, std::int64_t at) const;
    std::string whyNotMergeable(std::int64_t id, const std::optional<KnowledgeEntry> &source) const;
    bool writeMerge(const KnowledgeChange &change, Merging &merging, std::int64_t at);

    bool taught(std::int64_t id) const; // 现在起作用的作者是教导
    bool teaching() const { return context.origin == "teaching"; }
    nlohmann::json evidenceOf(const KnowledgeChange &change) const;

    sqlite3 *const db;
    const KnowledgeRunContext &context;
    const std::string runId;
};
} // namespace affect

#endif // AFFECT_KNOWLEDGE_CHANGES_H
