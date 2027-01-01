#include "KnowledgeLedger.h"

#include "KnowledgeChanges.h"
#include "KnowledgeGuard.h"
#include "KnowledgeRows.h"
#include "../Log/Log.h"
#include "../Persistence/SchemaUpgrade.h"
#include "../Persistence/SqliteStatement.h"
#include "../utils/StoredText.h"
#include "../utils/UniqueId.h"

#include <sqlite3.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <utility>

namespace affect
{
using namespace knowledge_rows;

KnowledgeLedger::KnowledgeLedger(std::string dbPath, std::function<std::int64_t()> clock)
    : path(std::move(dbPath)),
      clock(clock ? std::move(clock)
                  : [] { return static_cast<std::int64_t>(std::time(nullptr)); })
{
}

bool KnowledgeLedger::open()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db != nullptr)
        return true;
    if (openAttempted)
        return false; // 打开失败过：不反复重试、不反复打日志
    openAttempted = true;

    db = openStore(path, "knowledge", {createTables}, "认识账本不可用");
    return db != nullptr;
}

bool KnowledgeLedger::isOpen() const
{
    std::lock_guard<std::mutex> lock(mutex);
    return db != nullptr;
}

namespace
{
std::string newRunId(const KnowledgeRunContext &context)
{
    if (!context.runId.empty())
        return context.runId;
    return utils::uniqueId(context.origin == "teaching" ? "teach" : context.origin == "consolidation" ? "tidy" : "run");
}

// 日志只记条数、编号与原因，不记正文（设计 §8）
void logRun(const KnowledgeRunResult &result, const std::string &origin)
{
    std::string ids;
    for (std::int64_t id : result.written)
        ids += (ids.empty() ? "#" : "、#") + std::to_string(id);
    LOG_INFO("认识账本：运行 " + result.runId + "（" + origin + "）写入 " + std::to_string(result.written.size()) +
             " 条" + (ids.empty() ? "" : "（" + ids + "）") + "，丢弃 " + std::to_string(result.rejected.size()) +
             " 条");
    for (const RejectedChange &rejected : result.rejected)
        LOG_INFO("认识账本：运行 " + result.runId + " 第 " + std::to_string(rejected.index + 1) +
                 " 条丢弃：" + KnowledgeGuard::reasonForLog(rejected.reason));
}
} // namespace

KnowledgeRunResult KnowledgeLedger::apply(const std::vector<KnowledgeChange> &changes,
                                          const KnowledgeRunContext &context)
{
    KnowledgeRunResult result;
    result.runId = newRunId(context);
    if (!isOpen())
    {
        result.error = "认识账本未打开";
        return result;
    }
    const std::vector<GuardedChange> guarded = guard(changes, context, result.runId);

    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
    {
        result.error = "认识账本未打开";
        return result;
    }
    const RollbackIfOpen rollback{db};
    if (!exec(db, "BEGIN IMMEDIATE;"))
    {
        result.error = "认识账本开事务失败";
        return result;
    }
    if (!writeLocked(guarded, context, result) || !exec(db, "COMMIT;"))
    {
        result.error = std::string("认识账本写入失败：") + sqlite3_errmsg(db); // 离开时才回滚，此刻取得到原因
        result.written.clear();
        result.applied.clear();
        LOG_ERROR("认识账本：运行 " + result.runId + " 写入失败，已整体撤销");
        return result;
    }
    result.ok = true;
    logRun(result, context.origin);
    return result;
}

// 代码校验（结构、长度、作用域、照抄、依据核对）只看改动与本次上下文，不依赖账本状态：在取账本锁、
// 开写事务之前做完，事务里只用结果。依据核对会读决策库（取 DecisionStore.mutex）；放在锁外，
// 账本锁与库文件写锁就都不会和决策库的锁嵌套（技术设计 §20.2，卷22 §4）
std::vector<KnowledgeLedger::GuardedChange> KnowledgeLedger::guard(const std::vector<KnowledgeChange> &changes,
                                                                   const KnowledgeRunContext &context,
                                                                   const std::string &runId) const
{
    std::vector<GuardedChange> guarded = withOwnKinds(changes);
    // 条数上限也在这里数：她写的改动与检验（confirm / contradict）分开计，超出的不校验、直接不收。
    // 整理要过一遍全部条目，改动的上限单独算（ADR-041）
    const std::size_t authoredMax = context.origin == "consolidation" ? KnowledgeRules::kMaxConsolidationChanges
                                                                      : KnowledgeRules::kMaxChangesPerRun;
    std::size_t authored = 0;
    std::size_t checks = 0;
    for (std::size_t index = 0; index < guarded.size(); ++index)
    {
        GuardedChange &item = guarded[index];
        if (isCheckOp(item.change.op) && checks++ >= KnowledgeRules::kMaxChecksPerRun)
            item.rejected = "每次至多 " + std::to_string(KnowledgeRules::kMaxChecksPerRun) + " 条检验";
        else if (!isCheckOp(item.change.op) && authored++ >= authoredMax)
            item.rejected = "每次至多 " + std::to_string(authoredMax) + " 条改动";
        else
            KnowledgeGuard::check(item.change, context, item.rejected);

        // 理由会留在只增不删的历史里：不能长期保存的只丢掉理由，那一条照常处理
        const std::string problem = utils::whyNotStorable(item.change.why, context.material);
        if (problem.empty())
            continue;
        item.change.why.clear();
        LOG_INFO("认识账本：运行 " + runId + " 第 " + std::to_string(index + 1) + " 条的理由没存（why_" + problem +
                 "）");
    }
    return guarded;
}

// 按编号改已有条目时，护栏按那一条自己的 kind 选规则（ADR-044）：改动里写的 kind 不算数，免得写一个
// kind 就换了一套检查。条目的 kind 写定后不再变，所以先在锁里读一次、锁外过护栏不会读到过时的值；
// 找不到的那一条留空 kind（按最严的规则查），事务里再以“没有这一条”挡下
std::vector<KnowledgeLedger::GuardedChange> KnowledgeLedger::withOwnKinds(
    const std::vector<KnowledgeChange> &changes) const
{
    std::vector<GuardedChange> result;
    std::lock_guard<std::mutex> lock(mutex);
    for (const KnowledgeChange &change : changes)
    {
        GuardedChange item{change, {}};
        if (change.targetId > 0)
        {
            const std::optional<KnowledgeEntry> target = db != nullptr ? entryById(db, change.targetId) : std::nullopt;
            item.change.kind = target ? target->kind : std::string();
        }
        result.push_back(std::move(item));
    }
    return result;
}

bool KnowledgeLedger::writeLocked(const std::vector<GuardedChange> &guarded, const KnowledgeRunContext &context,
                                  KnowledgeRunResult &result)
{
    KnowledgeChangeWriter writer(db, context, result.runId);
    for (std::size_t index = 0; index < guarded.size(); ++index)
    {
        std::string rejected = guarded[index].rejected;
        if (rejected.empty() && !writer.write(guarded[index].change, now(), rejected, result))
            return false;
        if (!rejected.empty())
            result.rejected.push_back({index, std::move(rejected)});
    }
    return true;
}

namespace
{
bool sameState(const KnowledgeEntry &entry, const KnowledgeHistoryRow &row)
{
    return entry.text == row.text && entry.searchText == row.searchText &&
           entry.status == row.status && std::fabs(entry.strength - row.strength) < 1e-9;
}

// 回滚的唯一实现（锁内、事务内）：kept 判断某条历史是否在回滚点之前
bool rollbackLocked(sqlite3 *db, const std::function<bool(const KnowledgeHistoryRow &)> &kept,
                    const std::string &label, const std::string &runId, std::int64_t now,
                    std::size_t &changed, const std::set<std::int64_t> *only = nullptr)
{
    for (KnowledgeEntry entry : entriesWhere(db, std::string(), {}))
    {
        if (only != nullptr && only->count(entry.id) == 0)
            continue; // 只撤某一次运行动过的条目（undoRun）
        std::vector<KnowledgeHistoryRow> rows;
        for (KnowledgeHistoryRow &row : historyDesc(db, entry.id))
            if (kept(row))
                rows.push_back(std::move(row));
        nlohmann::json evidence{{"to", label}};
        if (rows.empty())
        {
            // 那时还没有这一条：不删，记为撤回
            if (entry.status == "withdrawn")
                continue;
            entry.status = "withdrawn";
            evidence["to_version"] = 0;
            evidence["restored_origin"] = "";
        }
        else
        {
            const KnowledgeHistoryRow &target = rows.front();
            if (sameState(entry, target))
                continue;
            entry.text = target.text;
            entry.searchText = target.searchText;
            entry.strength = target.strength;
            entry.status = target.status;
            // 上次印证 = 回滚点之前最近一次 add / modify / strengthen / confirm
            entry.lastConfirmedAt = target.createdAt;
            for (const KnowledgeHistoryRow &row : rows)
                if (row.change == "add" || row.change == "modify" || row.change == "strengthen" ||
                    row.change == "confirm" || row.change == "merge")
                {
                    entry.lastConfirmedAt = row.createdAt;
                    break;
                }
            evidence["to_version"] = target.version;
            evidence["restored_origin"] = authorFrom(rows);
        }
        if (!writeVersion(db, entry, false, "rollback", "rollback", evidence, runId, now))
            return false;
        ++changed;
    }
    return true;
}
} // namespace

KnowledgeRollbackResult KnowledgeLedger::rollbackTo(std::int64_t at)
{
    KnowledgeRollbackResult result;
    result.runId = utils::uniqueId("rollback");
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
    {
        result.error = "认识账本未打开";
        return result;
    }
    const RollbackIfOpen rollback{db};
    if (!exec(db, "BEGIN IMMEDIATE;"))
        return result;
    const bool ok = rollbackLocked(
        db, [at](const KnowledgeHistoryRow &row) { return row.createdAt <= at; },
        "time:" + std::to_string(at), result.runId, now(), result.changed);
    if (!ok || !exec(db, "COMMIT;"))
    {
        result.changed = 0;
        result.error = "认识账本回滚失败";
        LOG_ERROR("认识账本：回滚到 " + std::to_string(at) + " 失败，已整体撤销");
        return result;
    }
    result.ok = true;
    LOG_INFO("认识账本：回滚到 " + std::to_string(at) + "（运行 " + result.runId + "），改动 " +
             std::to_string(result.changed) + " 条");
    return result;
}

KnowledgeRollbackResult KnowledgeLedger::rollbackBefore(const std::string &runId)
{
    KnowledgeRollbackResult result;
    result.runId = utils::uniqueId("rollback");
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
    {
        result.error = "认识账本未打开";
        return result;
    }
    std::int64_t firstRow = 0;
    {
        Statement statement(db, "SELECT MIN(id) FROM affect_knowledge_history WHERE run_id=?1;");
        if (statement && statement.text(1, runId) && sqlite3_step(statement.handle) == SQLITE_ROW &&
            sqlite3_column_type(statement.handle, 0) != SQLITE_NULL)
            firstRow = sqlite3_column_int64(statement.handle, 0);
    }
    if (runId.empty() || firstRow == 0)
    {
        result.ok = true;
        result.runFound = false;
        return result;
    }
    const RollbackIfOpen rollback{db};
    if (!exec(db, "BEGIN IMMEDIATE;"))
        return result;
    const bool ok = rollbackLocked(
        db, [firstRow](const KnowledgeHistoryRow &row) { return row.id < firstRow; },
        "before_run:" + runId, result.runId, now(), result.changed);
    if (!ok || !exec(db, "COMMIT;"))
    {
        result.changed = 0;
        result.error = "认识账本回滚失败";
        LOG_ERROR("认识账本：回滚到运行 " + runId + " 之前失败，已整体撤销");
        return result;
    }
    result.ok = true;
    LOG_INFO("认识账本：回滚到运行 " + runId + " 之前（运行 " + result.runId + "），改动 " +
             std::to_string(result.changed) + " 条");
    return result;
}

KnowledgeRollbackResult KnowledgeLedger::undoRun(const std::string &runId)
{
    KnowledgeRollbackResult result;
    result.runId = utils::uniqueId("rollback");
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
    {
        result.error = "认识账本未打开";
        return result;
    }
    std::int64_t firstRow = 0;
    std::set<std::int64_t> touched;
    {
        Statement statement(db, "SELECT id, knowledge_id FROM affect_knowledge_history WHERE run_id=?1 ORDER BY id;");
        if (statement && !runId.empty() && statement.text(1, runId))
            while (sqlite3_step(statement.handle) == SQLITE_ROW)
            {
                if (firstRow == 0)
                    firstRow = sqlite3_column_int64(statement.handle, 0);
                touched.insert(sqlite3_column_int64(statement.handle, 1));
            }
    }
    if (firstRow == 0)
    {
        result.ok = true;
        result.runFound = false;
        return result;
    }
    const RollbackIfOpen rollback{db};
    if (!exec(db, "BEGIN IMMEDIATE;"))
        return result;
    const bool ok = rollbackLocked(
        db, [firstRow](const KnowledgeHistoryRow &row) { return row.id < firstRow; }, "undo_run:" + runId,
        result.runId, now(), result.changed, &touched);
    if (!ok || !exec(db, "COMMIT;"))
    {
        result.changed = 0;
        result.error = "认识账本回滚失败";
        LOG_ERROR("认识账本：撤回运行 " + runId + " 失败，已整体撤销");
        return result;
    }
    result.ok = true;
    LOG_INFO("认识账本：撤回运行 " + runId + "（运行 " + result.runId + "），改动 " + std::to_string(result.changed) +
             " 条");
    return result;
}

namespace
{
bool putMeta(sqlite3 *db, const std::string &key, const std::string &value)
{
    Statement statement(db, "INSERT INTO perception_meta(key, value) VALUES (?1, ?2)"
                            " ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
    return statement && statement.text(1, key) && statement.text(2, value) &&
           sqlite3_step(statement.handle) == SQLITE_DONE;
}

bool deleteWhere(sqlite3 *db, const std::string &sql, std::uint64_t value)
{
    Statement statement(db, sql.c_str());
    return statement && statement.integer(1, static_cast<std::int64_t>(value)) &&
           sqlite3_step(statement.handle) == SQLITE_DONE;
}

// 当前条目、历史与 alongside 在一个事务里：要么都成，要么都没动（返回空）
std::optional<std::size_t> forgetWhere(sqlite3 *db, const std::string &column, std::uint64_t value,
                                       const std::optional<KnowledgeMeta> &alongside)
{
    const RollbackIfOpen rollback{db};
    if (!exec(db, "BEGIN IMMEDIATE;"))
        return std::nullopt;
    bool ok = deleteWhere(db,
                          "DELETE FROM affect_knowledge_history WHERE knowledge_id IN"
                          " (SELECT id FROM affect_knowledge WHERE " + column + "=?1);",
                          value) &&
              deleteWhere(db, "DELETE FROM affect_knowledge WHERE " + column + "=?1;", value);
    const std::size_t removed = ok ? static_cast<std::size_t>(sqlite3_changes(db)) : 0;
    ok = ok && (!alongside || putMeta(db, alongside->key, alongside->value));
    if (!ok || !exec(db, "COMMIT;"))
        return std::nullopt;
    return removed;
}
} // namespace

std::optional<std::size_t> KnowledgeLedger::forgetPerson(std::uint64_t userId)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr || userId == 0)
        return std::nullopt;
    const std::optional<std::size_t> removed = forgetWhere(db, "scope_user", userId, std::nullopt);
    if (removed)
        LOG_INFO("认识账本：按人清除 " + std::to_string(*removed) + " 条");
    else
        LOG_ERROR("认识账本：按人清除失败，已整体撤销");
    return removed;
}

std::optional<std::size_t> KnowledgeLedger::forgetGroup(std::uint64_t groupId,
                                                        const std::optional<KnowledgeMeta> &alongside)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr || groupId == 0)
        return std::nullopt;
    const std::optional<std::size_t> removed = forgetWhere(db, "scope_group", groupId, alongside);
    const std::string group = "（群 " + std::to_string(groupId) + "）";
    if (removed)
        LOG_INFO("认识账本：按群清除 " + std::to_string(*removed) + " 条" + group);
    else
        LOG_ERROR("认识账本：按群清除失败，已整体撤销" + group);
    return removed;
}

std::optional<KnowledgeEntry> KnowledgeLedger::find(std::int64_t id) const
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return std::nullopt;
    return entryById(db, id);
}

std::vector<KnowledgeEntry> KnowledgeLedger::query(const KnowledgeQuery &filter) const
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return {};
    std::string where = filter.includeWithdrawn ? "1=1" : "status<>'withdrawn'";
    if (filter.kind)
        where += " AND kind=?1";
    if (filter.scopeGroup)
        where += " AND scope_group=?2";
    if (filter.scopeUser)
        where += " AND scope_user=?3";
    return entriesWhere(db, where, [&filter](Statement &statement)
                        {
                            bool ok = true;
                            if (filter.kind)
                                ok = ok && statement.text(1, *filter.kind);
                            if (filter.scopeGroup)
                                ok = ok && statement.integer(2, static_cast<std::int64_t>(*filter.scopeGroup));
                            if (filter.scopeUser)
                                ok = ok && statement.integer(3, static_cast<std::int64_t>(*filter.scopeUser));
                            return ok;
                        });
}

std::vector<KnowledgeHistoryRow> KnowledgeLedger::history(std::int64_t id) const
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return {};
    return historyDesc(db, id);
}

bool KnowledgeLedger::alreadyChecked(std::int64_t id, const std::string &decisionId) const
{
    // 检验的依据只有一项，就是那一次经历（KnowledgeGuard 核对）
    const nlohmann::json ids = {"decision:" + decisionId};
    const std::vector<KnowledgeHistoryRow> rows = history(id);
    return std::any_of(rows.begin(), rows.end(),
                       [&ids](const KnowledgeHistoryRow &row)
                       {
                           if (!isCheckOp(row.change))
                               return false;
                           const nlohmann::json evidence = nlohmann::json::parse(row.evidenceJson, nullptr, false);
                           return evidence.is_object() && evidence.value("ids", nlohmann::json()) == ids;
                       });
}

std::string KnowledgeLedger::authorOf(std::int64_t id) const
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return {};
    return authorFrom(historyDesc(db, id));
}

std::vector<KnowledgeEntry> KnowledgeLedger::candidatesFor(std::uint64_t groupId,
                                                           const std::vector<std::uint64_t> &people) const
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return {};
    const std::set<std::uint64_t> present(people.begin(), people.end());
    std::vector<KnowledgeEntry> rows = entriesWhere(
        db, "status='active' AND (scope_group=0 OR scope_group=?1)",
        [groupId](Statement &statement)
        { return statement.integer(1, static_cast<std::int64_t>(groupId)); });
    std::vector<std::pair<double, KnowledgeEntry>> kept;
    for (KnowledgeEntry &entry : rows)
    {
        // 说话方式（style）不在这条旧取用路径里，由 KnowledgeRecall 的 selectStyle 按现场信号带（ADR-044）
        const bool inScope =
            entry.kind == "habit" ||
            (entry.kind == "group" && groupId != 0 && entry.scopeGroup == groupId) ||
            (entry.kind == "person" && present.count(entry.scopeUser) > 0);
        if (!inScope)
            continue;
        if (entry.strength >= KnowledgeRules::kUseThreshold)
            kept.emplace_back(entry.strength, std::move(entry));
    }
    std::stable_sort(kept.begin(), kept.end(),
                     [](const auto &a, const auto &b) { return a.first > b.first; });
    std::vector<KnowledgeEntry> result;
    for (auto &item : kept)
        result.push_back(std::move(item.second));
    return result;
}

std::string KnowledgeLedger::readMeta(const std::string &key) const
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return {};
    Statement statement(db, "SELECT value FROM perception_meta WHERE key=?1;");
    if (!statement || !statement.text(1, key) || sqlite3_step(statement.handle) != SQLITE_ROW)
        return {};
    return statement.columnText(0);
}

bool KnowledgeLedger::writeMeta(const std::string &key, const std::string &value)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return false;
    const bool ok = putMeta(db, key, value);
    if (!ok)
        LOG_ERROR("认识账本：进度写入失败：" + std::string(sqlite3_errmsg(db)));
    return ok;
}

std::vector<RecalledKnowledge> KnowledgeLedger::allActive() const
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return {};
    std::vector<RecalledKnowledge> all;
    for (KnowledgeEntry &entry : entriesWhere(db, "status='active'", {}))
    {
        const std::vector<KnowledgeHistoryRow> rows = historyDesc(db, entry.id);
        RecalledKnowledge item;
        item.teaching = authorFrom(rows) == "teaching";
        tallyChecks(rows, item.held, item.failed);
        item.entry = std::move(entry);
        all.push_back(std::move(item));
    }
    std::sort(all.begin(), all.end(),
              [](const RecalledKnowledge &a, const RecalledKnowledge &b) { return a.entry.id < b.entry.id; });
    return all;
}

std::vector<RecalledKnowledge> KnowledgeLedger::recallPool(std::uint64_t groupId) const
{
    // 与其它读方法同一把锁：判定在工作线程跑，账本工具在私聊路径上写，连接只在锁内用
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return {};
    std::vector<KnowledgeEntry> rows = entriesWhere(
        db, "status='active' AND (scope_group=0 OR scope_group=?1)",
        [groupId](Statement &statement)
        { return statement.integer(1, static_cast<std::int64_t>(groupId)); });
    std::vector<RecalledKnowledge> pool;
    pool.reserve(rows.size());
    for (KnowledgeEntry &entry : rows)
    {
        const std::vector<KnowledgeHistoryRow> rows = historyDesc(db, entry.id);
        RecalledKnowledge item;
        item.teaching = authorFrom(rows) == "teaching";
        tallyChecks(rows, item.held, item.failed);
        item.entry = std::move(entry);
        pool.push_back(std::move(item));
    }
    return pool;
}
} // namespace affect
