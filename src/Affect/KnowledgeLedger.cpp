#include "KnowledgeLedger.h"

#include "KnowledgeGuard.h"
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
namespace
{
const char *const kEntryColumns =
    "id, kind, scope_group, scope_user, key, text, search_text, strength, status, version,"
    " created_at, updated_at, last_confirmed_at";
const char *const kHistoryColumns =
    "id, knowledge_id, version, text, search_text, strength, status, change, origin,"
    " evidence_json, run_id, created_at";

// 预编译语句的 RAII 外壳
struct Statement
{
    sqlite3_stmt *handle = nullptr;
    Statement(sqlite3 *db, const char *sql)
    {
        if (sqlite3_prepare_v2(db, sql, -1, &handle, nullptr) != SQLITE_OK)
        {
            LOG_ERROR("认识账本 SQL 准备失败：" + std::string(sqlite3_errmsg(db)));
            handle = nullptr;
        }
    }
    ~Statement() { sqlite3_finalize(handle); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;
    explicit operator bool() const { return handle != nullptr; }
    bool text(int index, const std::string &value)
    {
        return sqlite3_bind_text(handle, index, value.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
    }
    bool integer(int index, std::int64_t value)
    {
        return sqlite3_bind_int64(handle, index, static_cast<sqlite3_int64>(value)) == SQLITE_OK;
    }
    bool real(int index, double value)
    {
        return sqlite3_bind_double(handle, index, value) == SQLITE_OK;
    }
    std::string columnText(int index) const
    {
        const unsigned char *value = sqlite3_column_text(handle, index);
        return value != nullptr ? std::string(reinterpret_cast<const char *>(value)) : std::string();
    }
};

bool exec(sqlite3 *db, const char *sql)
{
    char *error = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK)
    {
        LOG_ERROR("认识账本执行失败：" + std::string(error ? error : "?"));
        sqlite3_free(error);
        return false;
    }
    return true;
}

KnowledgeEntry readEntry(const Statement &statement)
{
    KnowledgeEntry entry;
    entry.id = sqlite3_column_int64(statement.handle, 0);
    entry.kind = statement.columnText(1);
    entry.scopeGroup = static_cast<std::uint64_t>(sqlite3_column_int64(statement.handle, 2));
    entry.scopeUser = static_cast<std::uint64_t>(sqlite3_column_int64(statement.handle, 3));
    entry.key = statement.columnText(4);
    entry.text = statement.columnText(5);
    entry.searchText = statement.columnText(6);
    entry.strength = sqlite3_column_double(statement.handle, 7);
    entry.status = statement.columnText(8);
    entry.version = sqlite3_column_int(statement.handle, 9);
    entry.createdAt = sqlite3_column_int64(statement.handle, 10);
    entry.updatedAt = sqlite3_column_int64(statement.handle, 11);
    entry.lastConfirmedAt = sqlite3_column_int64(statement.handle, 12);
    return entry;
}

KnowledgeHistoryRow readHistory(const Statement &statement)
{
    KnowledgeHistoryRow row;
    row.id = sqlite3_column_int64(statement.handle, 0);
    row.knowledgeId = sqlite3_column_int64(statement.handle, 1);
    row.version = sqlite3_column_int(statement.handle, 2);
    row.text = statement.columnText(3);
    row.searchText = statement.columnText(4);
    row.strength = sqlite3_column_double(statement.handle, 5);
    row.status = statement.columnText(6);
    row.change = statement.columnText(7);
    row.origin = statement.columnText(8);
    row.evidenceJson = statement.columnText(9);
    row.runId = statement.columnText(10);
    row.createdAt = sqlite3_column_int64(statement.handle, 11);
    return row;
}

std::optional<KnowledgeEntry> entryById(sqlite3 *db, std::int64_t id)
{
    const std::string sql = std::string("SELECT ") + kEntryColumns + " FROM affect_knowledge WHERE id=?1;";
    Statement statement(db, sql.c_str());
    if (!statement || !statement.integer(1, id))
        return std::nullopt;
    if (sqlite3_step(statement.handle) != SQLITE_ROW)
        return std::nullopt;
    return readEntry(statement);
}

std::optional<KnowledgeEntry> entryByKey(sqlite3 *db, const std::string &kind, std::uint64_t scopeGroup,
                                         std::uint64_t scopeUser, const std::string &key)
{
    const std::string sql = std::string("SELECT ") + kEntryColumns +
                            " FROM affect_knowledge WHERE kind=?1 AND scope_group=?2 AND"
                            " scope_user=?3 AND key=?4;";
    Statement statement(db, sql.c_str());
    if (!statement || !statement.text(1, kind) ||
        !statement.integer(2, static_cast<std::int64_t>(scopeGroup)) ||
        !statement.integer(3, static_cast<std::int64_t>(scopeUser)) || !statement.text(4, key))
        return std::nullopt;
    if (sqlite3_step(statement.handle) != SQLITE_ROW)
        return std::nullopt;
    return readEntry(statement);
}

std::vector<KnowledgeEntry> entriesWhere(sqlite3 *db, const std::string &where,
                                         const std::function<bool(Statement &)> &bind)
{
    std::vector<KnowledgeEntry> result;
    const std::string sql = std::string("SELECT ") + kEntryColumns + " FROM affect_knowledge" +
                            (where.empty() ? std::string() : " WHERE " + where) +
                            " ORDER BY kind, scope_group, scope_user, id;";
    Statement statement(db, sql.c_str());
    if (!statement || (bind && !bind(statement)))
        return result;
    while (sqlite3_step(statement.handle) == SQLITE_ROW)
        result.push_back(readEntry(statement));
    return result;
}

std::vector<KnowledgeHistoryRow> historyDesc(sqlite3 *db, std::int64_t id)
{
    std::vector<KnowledgeHistoryRow> rows;
    const std::string sql = std::string("SELECT ") + kHistoryColumns +
                            " FROM affect_knowledge_history WHERE knowledge_id=?1 ORDER BY id DESC;";
    Statement statement(db, sql.c_str());
    if (!statement || !statement.integer(1, id))
        return rows;
    while (sqlite3_step(statement.handle) == SQLITE_ROW)
        rows.push_back(readHistory(statement));
    return rows;
}

// 当前起作用的作者（见 KnowledgeLedger::authorOf）；rows 新的在前
std::string authorFrom(const std::vector<KnowledgeHistoryRow> &rows)
{
    for (const KnowledgeHistoryRow &row : rows)
    {
        if (row.origin == "reflection" || row.origin == "teaching" || row.origin == "consolidation")
            return row.origin;
        if (row.origin == "rollback")
        {
            std::string restored;
            try
            {
                const nlohmann::json evidence = nlohmann::json::parse(row.evidenceJson);
                restored = evidence.value("restored_origin", std::string());
            }
            catch (const std::exception &)
            {
            }
            return (restored == "reflection" || restored == "teaching" || restored == "consolidation")
                       ? restored
                       : std::string("rollback");
        }
        // decay：遗忘不改作者，往前找
    }
    return {};
}

// 这个作用域里现在就是这一句的那条。认的是当前正文，不是 key：改写只换正文，key 还是最初那句的哈希。
// 有几条一样的（按编号改写可以改成一样）：在用的优先，其次是教导的——部署者撤回的，回想不能借另一条写回来
std::optional<KnowledgeEntry> entryByText(sqlite3 *db, const std::string &kind, std::uint64_t scopeGroup,
                                          std::uint64_t scopeUser, const std::string &text)
{
    std::optional<KnowledgeEntry> found;
    for (const KnowledgeEntry &entry :
         entriesWhere(db, "kind=?1 AND scope_group=?2 AND scope_user=?3 AND text=?4",
                      [&](Statement &statement)
                      {
                          return statement.text(1, kind) &&
                                 statement.integer(2, static_cast<std::int64_t>(scopeGroup)) &&
                                 statement.integer(3, static_cast<std::int64_t>(scopeUser)) &&
                                 statement.text(4, text);
                      }))
    {
        if (entry.status == "active")
            return entry;
        if (!found || authorFrom(historyDesc(db, entry.id)) == "teaching")
            found = entry;
    }
    return found;
}

bool insertEntry(sqlite3 *db, KnowledgeEntry &entry)
{
    // 改写过的旧条目还占着它最初那句的 key（同一作用域里唯一）
    if (entryByKey(db, entry.kind, entry.scopeGroup, entry.scopeUser, entry.key))
        entry.key = utils::uniqueId("k");
    Statement statement(db,
                        "INSERT INTO affect_knowledge (kind, scope_group, scope_user, key, text,"
                        " search_text, strength, status, version, created_at, updated_at,"
                        " last_confirmed_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12);");
    const bool ok = statement && statement.text(1, entry.kind) &&
                    statement.integer(2, static_cast<std::int64_t>(entry.scopeGroup)) &&
                    statement.integer(3, static_cast<std::int64_t>(entry.scopeUser)) &&
                    statement.text(4, entry.key) && statement.text(5, entry.text) &&
                    statement.text(6, entry.searchText) && statement.real(7, entry.strength) &&
                    statement.text(8, entry.status) && statement.integer(9, entry.version) &&
                    statement.integer(10, entry.createdAt) && statement.integer(11, entry.updatedAt) &&
                    statement.integer(12, entry.lastConfirmedAt) &&
                    sqlite3_step(statement.handle) == SQLITE_DONE;
    if (ok)
        entry.id = sqlite3_last_insert_rowid(db);
    return ok;
}

bool updateEntry(sqlite3 *db, const KnowledgeEntry &entry)
{
    Statement statement(db,
                        "UPDATE affect_knowledge SET text=?1, search_text=?2, strength=?3, status=?4,"
                        " version=?5, updated_at=?6, last_confirmed_at=?7 WHERE id=?8;");
    return statement && statement.text(1, entry.text) && statement.text(2, entry.searchText) &&
           statement.real(3, entry.strength) && statement.text(4, entry.status) &&
           statement.integer(5, entry.version) && statement.integer(6, entry.updatedAt) &&
           statement.integer(7, entry.lastConfirmedAt) && statement.integer(8, entry.id) &&
           sqlite3_step(statement.handle) == SQLITE_DONE;
}

// 写一个新版本：当前表插入或更新，历史表追加一行（结果状态）
bool writeVersion(sqlite3 *db, KnowledgeEntry &entry, bool isNew, const std::string &change,
                  const std::string &origin, const nlohmann::json &evidence, const std::string &runId,
                  std::int64_t now)
{
    entry.version = isNew ? 1 : entry.version + 1;
    entry.updatedAt = now;
    if (isNew)
        entry.createdAt = now;
    if (!(isNew ? insertEntry(db, entry) : updateEntry(db, entry)))
        return false;
    Statement statement(db,
                        "INSERT INTO affect_knowledge_history (knowledge_id, version, text, search_text,"
                        " strength, status, change, origin, evidence_json, run_id, created_at)"
                        " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);");
    return statement && statement.integer(1, entry.id) && statement.integer(2, entry.version) &&
           statement.text(3, entry.text) && statement.text(4, entry.searchText) &&
           statement.real(5, entry.strength) && statement.text(6, entry.status) &&
           statement.text(7, change) && statement.text(8, origin) &&
           statement.text(9, evidence.dump()) && statement.text(10, runId) &&
           statement.integer(11, now) && sqlite3_step(statement.handle) == SQLITE_DONE;
}

// 这个作用域（kind, scope_group, scope_user）里 active 的条数；规模上限用（ADR-034：满了拒绝新增）
std::size_t activeInScope(sqlite3 *db, const std::string &kind, std::uint64_t scopeGroup,
                          std::uint64_t scopeUser)
{
    return entriesWhere(db, "kind=?1 AND scope_group=?2 AND scope_user=?3 AND status='active'",
                        [&](Statement &statement)
                        {
                            return statement.text(1, kind) &&
                                   statement.integer(2, static_cast<std::int64_t>(scopeGroup)) &&
                                   statement.integer(3, static_cast<std::int64_t>(scopeUser));
                        })
        .size();
}

bool isCheckOp(const std::string &op)
{
    return op == "confirm" || op == "contradict";
}

// 强度只留两位小数：检验一步 0.1 / 0.2，免得浮点误差让它在阈值两边来回
double roundStrength(double value)
{
    return std::round(value * 100.0) / 100.0;
}

// 检验记录（ADR-040）：这一条立起来以来成立、不成立各几次。rows 新的在前，数到新增、合并或回滚的那一行为止。
// 改写（modify）不截断：改几个字不该把之前的不成立一笔勾销（ADR-042）
void tallyChecks(const std::vector<KnowledgeHistoryRow> &rows, int &held, int &failed)
{
    held = 0;
    failed = 0;
    for (const KnowledgeHistoryRow &row : rows)
    {
        if (row.change == "confirm")
            ++held;
        else if (row.change == "contradict")
            ++failed;
        else if (row.change == "add" || row.change == "merge" || row.change == "rollback")
            break;
    }
}

bool sameState(const KnowledgeEntry &entry, const KnowledgeHistoryRow &row)
{
    return entry.text == row.text && entry.searchText == row.searchText &&
           entry.status == row.status && std::fabs(entry.strength - row.strength) < 1e-9;
}

void createTables(sqlite3 *db)
{
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS affect_knowledge ("
               " id INTEGER PRIMARY KEY AUTOINCREMENT,"
               " kind TEXT NOT NULL,"
               " scope_group INTEGER NOT NULL DEFAULT 0,"
               " scope_user INTEGER NOT NULL DEFAULT 0,"
               " key TEXT NOT NULL,"
               " text TEXT NOT NULL,"
               " search_text TEXT NOT NULL DEFAULT '',"
               " strength REAL NOT NULL,"
               " status TEXT NOT NULL,"
               " version INTEGER NOT NULL,"
               " created_at INTEGER NOT NULL,"
               " updated_at INTEGER NOT NULL,"
               " last_confirmed_at INTEGER NOT NULL,"
               " UNIQUE(kind, scope_group, scope_user, key));"
               "CREATE INDEX IF NOT EXISTS idx_affect_knowledge_scope"
               " ON affect_knowledge(scope_group, scope_user, status);"
               "CREATE TABLE IF NOT EXISTS affect_knowledge_history ("
               " id INTEGER PRIMARY KEY AUTOINCREMENT,"
               " knowledge_id INTEGER NOT NULL,"
               " version INTEGER NOT NULL,"
               " text TEXT NOT NULL,"
               " search_text TEXT NOT NULL DEFAULT '',"
               " strength REAL NOT NULL,"
               " status TEXT NOT NULL,"
               " change TEXT NOT NULL,"
               " origin TEXT NOT NULL,"
               " evidence_json TEXT NOT NULL DEFAULT '{}',"
               " run_id TEXT NOT NULL DEFAULT '',"
               " created_at INTEGER NOT NULL);"
               "CREATE INDEX IF NOT EXISTS idx_affect_knowledge_history_entry"
               " ON affect_knowledge_history(knowledge_id, id);"
               "CREATE INDEX IF NOT EXISTS idx_affect_knowledge_history_run"
               " ON affect_knowledge_history(run_id);"
               // 回想进度（E3）：与观察通道同一张键值表（同一 DDL，幂等），不新增表
               "CREATE TABLE IF NOT EXISTS perception_meta ("
               " key TEXT PRIMARY KEY,"
               " value TEXT NOT NULL);");
}
} // namespace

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

KnowledgeRunResult KnowledgeLedger::apply(const std::vector<KnowledgeChange> &changes,
                                          const KnowledgeRunContext &context)
{
    KnowledgeRunResult result;
    result.runId = !context.runId.empty()
                       ? context.runId
                       : utils::uniqueId(context.origin == "teaching" ? "teach"
                                         : context.origin == "consolidation" ? "tidy" : "run");
    if (!isOpen())
    {
        result.error = "认识账本未打开";
        return result;
    }
    // 代码校验（结构、长度、作用域、照抄、依据核对）只看改动与本次上下文，不依赖账本状态：在取账本锁、
    // 开写事务之前做完，事务里只用结果。依据核对会读决策库（取 DecisionStore.mutex）；放在锁外，
    // 账本锁与库文件写锁就都不会和决策库的锁嵌套（技术设计 §20.2，卷22 §4）
    // 条数上限也在这里数：她写的改动与检验（confirm / contradict）分开计，超出的不校验、直接不收
    std::vector<bool> guardPassed(changes.size(), false);
    std::vector<std::string> guardReasons(changes.size());
    // 按编号改已有条目时，护栏按那一条自己的 kind 选规则（ADR-044）：改动里写的 kind 不算数，免得写一个
    // kind 就换了一套检查。条目的 kind 写定后不再变，所以先在锁里读一次、锁外过护栏不会读到过时的值；
    // 找不到的那一条留空 kind（按最严的规则查），事务里再以“没有这一条”挡下
    std::vector<KnowledgeChange> guarded = changes;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (KnowledgeChange &change : guarded)
        {
            if (change.targetId <= 0)
                continue;
            const std::optional<KnowledgeEntry> target = db != nullptr ? entryById(db, change.targetId) : std::nullopt;
            change.kind = target ? target->kind : std::string();
        }
    }
    {
        // 整理要过一遍全部条目，改动的上限单独算（ADR-041）
        const std::size_t authoredMax = context.origin == "consolidation" ? KnowledgeRules::kMaxConsolidationChanges
                                                                          : KnowledgeRules::kMaxChangesPerRun;
        std::size_t authored = 0;
        std::size_t checks = 0;
        for (std::size_t index = 0; index < changes.size(); ++index)
        {
            const bool isCheck = isCheckOp(changes[index].op);
            if (isCheck ? checks++ >= KnowledgeRules::kMaxChecksPerRun : authored++ >= authoredMax)
            {
                guardReasons[index] = isCheck ? "每次至多 " + std::to_string(KnowledgeRules::kMaxChecksPerRun) + " 条检验"
                                              : "每次至多 " + std::to_string(authoredMax) + " 条改动";
                continue;
            }
            guardPassed[index] = KnowledgeGuard::check(guarded[index], context, guardReasons[index]);
        }
    }
    // 理由会留在只增不删的历史里：不能长期保存的只丢掉理由，那一条照常处理
    for (std::size_t index = 0; index < guarded.size(); ++index)
    {
        const std::string problem = utils::whyNotStorable(guarded[index].why, context.material);
        if (problem.empty())
            continue;
        guarded[index].why.clear();
        LOG_INFO("认识账本：运行 " + result.runId + " 第 " + std::to_string(index + 1) + " 条的理由没存（why_" +
                 problem + "）");
    }

    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
    {
        result.error = "认识账本未打开";
        return result;
    }
    if (!exec(db, "BEGIN IMMEDIATE;"))
    {
        result.error = "认识账本开事务失败";
        return result;
    }

    const auto reject = [&result](std::size_t index, std::string reason)
    { result.rejected.push_back({index, std::move(reason)}); };
    bool failed = false;
    for (std::size_t index = 0; index < changes.size() && !failed; ++index)
    {
        const KnowledgeChange &change = changes[index];
        if (!guardPassed[index])
        {
            reject(index, guardReasons[index]);
            continue;
        }
        std::string reason;

        // ---- 合并（只有整理能用，护栏已核对）：新增一条全局的习惯，被合并的放下并记下去向 ----
        if (change.op == "merge")
        {
            std::vector<KnowledgeEntry> sources;
            double strongest = 0.0;
            std::size_t freed = 0; // 被合并的条目里本来就占着“全局习惯”名额的
            for (const std::int64_t id : change.mergeFrom)
            {
                const std::string label = "#" + std::to_string(id);
                const std::optional<KnowledgeEntry> source = entryById(db, id);
                if (!source)
                    reason = "没有 " + label + " 这一条";
                else if (source->status != "active")
                    reason = label + " 现在不在用";
                else if (source->kind != "habit")
                    reason = source->kind == "style" ? label + " 是说话方式，不参与整理"
                                                     : label + " 是关于群或人的，这次不动";
                else if (authorFrom(historyDesc(db, id)) == "teaching")
                    reason = label + " 是教导的，不参与合并";
                if (!reason.empty())
                    break;
                strongest = std::max(strongest, source->strength);
                freed += source->scopeGroup == 0 && source->scopeUser == 0 ? 1 : 0;
                sources.push_back(*source);
            }
            // 合成之后的正文和已有的某条一字不差时：那条就是被合并的之一 → 留下它，只并掉其余的；
            // 那条不在用（比如上一次整理被撤回留下的）→ 重新启用它；是别的在用条目、或教导留下的 → 不收
            std::optional<KnowledgeEntry> same;
            bool keepsSource = false;
            if (reason.empty())
            {
                same = entryByText(db, "habit", 0, 0, change.text);
                if (same)
                {
                    keepsSource = std::any_of(sources.begin(), sources.end(),
                                              [&same](const KnowledgeEntry &source) { return source.id == same->id; });
                    if (!keepsSource &&
                        (same->status == "active" || authorFrom(historyDesc(db, same->id)) == "teaching"))
                        reason = "已经有一样的一条（#" + std::to_string(same->id) + "）";
                }
                if (reason.empty() && !keepsSource &&
                    activeInScope(db, "habit", 0, 0) + 1 > KnowledgeRules::kMaxActivePerScope + freed)
                    reason = "这一类认识已满 " + std::to_string(KnowledgeRules::kMaxActivePerScope) + " 条，先整理再加";
            }
            if (!reason.empty())
            {
                reject(index, reason);
                continue;
            }
            const std::int64_t at = now();
            nlohmann::json evidence = context.note.is_object() ? context.note : nlohmann::json::object();
            if (!guarded[index].why.empty())
                evidence["why"] = guarded[index].why;
            KnowledgeEntry merged = same ? *same : KnowledgeEntry{};
            merged.kind = "habit";
            merged.key = change.key;
            merged.text = change.text;
            merged.searchText = change.searchText;
            merged.strength = strongest;
            merged.status = "active";
            merged.lastConfirmedAt = at;
            nlohmann::json mergedEvidence = evidence;
            mergedEvidence["merged_from"] = change.mergeFrom;
            failed = !writeVersion(db, merged, !same, "merge", context.origin, mergedEvidence, result.runId, at);
            for (std::size_t each = 0; each < sources.size() && !failed; ++each)
            {
                if (sources[each].id == merged.id)
                    continue; // 留下的就是它自己
                KnowledgeEntry source = sources[each];
                source.status = "retired";
                nlohmann::json sourceEvidence = evidence;
                sourceEvidence["merged_into"] = merged.id;
                failed = !writeVersion(db, source, false, "retire", context.origin, sourceEvidence, result.runId, at);
            }
            if (failed)
                break;
            result.written.push_back(merged.id);
            result.applied.push_back("merge");
            continue;
        }

        std::optional<KnowledgeEntry> existing;
        if (change.targetId != 0)
        {
            existing = entryById(db, change.targetId);
            if (!existing)
            {
                reject(index, "没有这一条");
                continue;
            }
            // 护栏是按锁外读到的 kind 过的：这期间它变了（正常不会，kind 写定后不改），这一条按哪套规则
            // 都没核对过，不收
            if (existing->kind != guarded[index].kind)
            {
                reject(index, "#" + std::to_string(existing->id) + " 在核对之后变了种类，这次不改");
                continue;
            }
            // 部署者在私聊里按编号改、撤回：哪个范围都行；在群里只能动全局或本群的（不跨群）。
            // 回想按编号改时同样按本次所在的群查
            const bool deployerInPrivate = context.origin == "teaching" && context.groupId == 0;
            const bool tidying = context.origin == "consolidation"; // 整理不挂群，放下哪个范围的都行
            if (!deployerInPrivate && !tidying &&
                !KnowledgeGuard::scopeLegal(existing->kind, existing->scopeGroup,
                                            existing->scopeUser, context, reason))
            {
                reject(index, reason);
                continue;
            }
        }
        else if (change.op == "add")
        {
            existing = entryByText(db, change.kind, change.scopeGroup, change.scopeUser, change.text);
        }
        else
        {
            existing = entryByKey(db, change.kind, change.scopeGroup, change.scopeUser, change.key);
        }
        // 教导过的认识，回想不能动（设计 §6.2）：只有新的教导或回滚能改它
        if (existing && context.origin != "teaching" &&
            authorFrom(historyDesc(db, existing->id)) == "teaching")
        {
            reject(index, "教导过的认识，回想不能改");
            continue;
        }

        const bool teaching = context.origin == "teaching";
        const std::int64_t at = now();
        nlohmann::json evidence = context.note.is_object() ? context.note : nlohmann::json::object();
        evidence["ids"] = change.evidence;
        if (!guarded[index].why.empty())
            evidence["why"] = guarded[index].why;

        std::string op = change.op;
        if (op == "add" && existing)
        {
            if (existing->status != "active")
                op = "modify"; // 不在用的同一句：重新启用
            else if (teaching)
                op = "strengthen"; // 部署者把同一句再教一遍：强度回到教导的强度，作者改成教导
            else
            {
                // 回想把已有的一句原样再写一遍不算数：强度只随检验变（ADR-040）
                reject(index, "这一条已经有了（#" + std::to_string(existing->id) + "）");
                continue;
            }
        }
        if (op != "add" && !existing)
        {
            reject(index, "没有这一条");
            continue;
        }
        if (op == "withdraw" && existing->status == "withdrawn")
        {
            reject(index, "这一条已经撤回了");
            continue;
        }
        if ((isCheckOp(op) || op == "retire") && existing->status != "active")
        {
            reject(index, existing->status == "withdrawn" ? "这一条已经撤回了" : "这一条已经放下了");
            continue;
        }

        KnowledgeEntry entry;
        bool isNew = false;
        if (op == "add")
        {
            isNew = true;
            entry.kind = change.kind;
            entry.scopeGroup = change.scopeGroup;
            entry.scopeUser = change.scopeUser;
            entry.key = change.key;
            entry.text = change.text;
            entry.searchText = change.searchText;
            entry.strength = teaching ? KnowledgeRules::kTeachingStrength
                                      : KnowledgeRules::kReflectionStrength;
            entry.status = "active";
            entry.lastConfirmedAt = at;
        }
        else
        {
            entry = *existing;
            if (op == "modify")
            {
                entry.text = change.text;
                if (!change.searchText.empty())
                    entry.searchText = change.searchText;
                // 她自己改写的保持原强度：抬回初始值的话，一条屡次不成立的认识改几个字就洗白了（ADR-042）
                if (teaching)
                    entry.strength = KnowledgeRules::kTeachingStrength;
                entry.status = "active";
                entry.lastConfirmedAt = at;
            }
            else if (op == "strengthen") // 只有教导走得到这里
            {
                entry.strength = KnowledgeRules::kTeachingStrength;
                entry.lastConfirmedAt = at;
            }
            else if (op == "confirm")
            {
                entry.strength = roundStrength(
                    std::min(KnowledgeRules::kMaxStrength, entry.strength + KnowledgeRules::kConfirmStep));
                entry.lastConfirmedAt = at;
            }
            else if (op == "contradict")
            {
                // 只降强度，不改状态：不成立之后收窄、改写还是放下，由她在回想里定
                entry.strength = roundStrength(
                    std::max(KnowledgeRules::kMinStrength, entry.strength - KnowledgeRules::kContradictStep));
            }
            else if (op == "retire")
            {
                entry.status = "retired"; // 她自己放下：不再取用，历史留着
            }
            else // withdraw
            {
                entry.status = "withdrawn";
            }
        }

        // 规模上限（ADR-034）：这一条要变成 active、而作用域里已满，就不写——不自动淡掉旧的
        if (entry.status == "active" && (isNew || existing->status != "active") &&
            activeInScope(db, entry.kind, entry.scopeGroup, entry.scopeUser) >=
                KnowledgeRules::kMaxActivePerScope)
        {
            reject(index, "这一类认识已满 " + std::to_string(KnowledgeRules::kMaxActivePerScope) +
                              " 条，先整理再加");
            continue;
        }
        if (!writeVersion(db, entry, isNew, op, context.origin, evidence, result.runId, at))
        {
            failed = true;
            break;
        }
        result.written.push_back(entry.id);
        result.applied.push_back(op);
    }

    if (failed || !exec(db, "COMMIT;"))
    {
        result.error = std::string("认识账本写入失败：") + sqlite3_errmsg(db); // 先取原因：回滚会把它盖掉
        exec(db, "ROLLBACK;");
        result.written.clear();
        result.applied.clear();
        LOG_ERROR("认识账本：运行 " + result.runId + " 写入失败，已整体撤销");
        return result;
    }
    result.ok = true;
    // 日志只记条数、编号与原因，不记正文（设计 §8）
    std::string ids;
    for (std::int64_t id : result.written)
        ids += (ids.empty() ? "#" : "、#") + std::to_string(id);
    LOG_INFO("认识账本：运行 " + result.runId + "（" + context.origin + "）写入 " +
             std::to_string(result.written.size()) + " 条" + (ids.empty() ? "" : "（" + ids + "）") +
             "，丢弃 " + std::to_string(result.rejected.size()) + " 条");
    for (const RejectedChange &rejected : result.rejected)
        LOG_INFO("认识账本：运行 " + result.runId + " 第 " + std::to_string(rejected.index + 1) +
                 " 条丢弃：" + KnowledgeGuard::reasonForLog(rejected.reason));
    return result;
}

namespace
{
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
    if (!exec(db, "BEGIN IMMEDIATE;"))
        return result;
    const bool ok = rollbackLocked(
        db, [at](const KnowledgeHistoryRow &row) { return row.createdAt <= at; },
        "time:" + std::to_string(at), result.runId, now(), result.changed);
    if (!ok || !exec(db, "COMMIT;"))
    {
        exec(db, "ROLLBACK;");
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
    if (!exec(db, "BEGIN IMMEDIATE;"))
        return result;
    const bool ok = rollbackLocked(
        db, [firstRow](const KnowledgeHistoryRow &row) { return row.id < firstRow; },
        "before_run:" + runId, result.runId, now(), result.changed);
    if (!ok || !exec(db, "COMMIT;"))
    {
        exec(db, "ROLLBACK;");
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
    if (!exec(db, "BEGIN IMMEDIATE;"))
        return result;
    const bool ok = rollbackLocked(
        db, [firstRow](const KnowledgeHistoryRow &row) { return row.id < firstRow; }, "undo_run:" + runId,
        result.runId, now(), result.changed, &touched);
    if (!ok || !exec(db, "COMMIT;"))
    {
        exec(db, "ROLLBACK;");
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
    {
        exec(db, "ROLLBACK;");
        return std::nullopt;
    }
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
