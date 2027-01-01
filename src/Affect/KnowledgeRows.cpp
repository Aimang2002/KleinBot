#include "KnowledgeRows.h"

#include "../Log/Log.h"
#include "../Persistence/SchemaUpgrade.h"
#include "../Persistence/SqliteStatement.h"
#include "../utils/UniqueId.h"

namespace affect
{
namespace knowledge_rows
{
namespace
{
const char *const kEntryColumns =
    "id, kind, scope_group, scope_user, key, text, search_text, strength, status, version,"
    " created_at, updated_at, last_confirmed_at";
const char *const kHistoryColumns =
    "id, knowledge_id, version, text, search_text, strength, status, change, origin,"
    " evidence_json, run_id, created_at";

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
} // namespace

Statement::Statement(sqlite3 *db, const char *sql)
{
    if (sqlite3_prepare_v2(db, sql, -1, &handle, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("认识账本 SQL 准备失败：" + std::string(sqlite3_errmsg(db)));
        handle = nullptr;
    }
}

bool Statement::text(int index, const std::string &value)
{
    return sqlite3_bind_text(handle, index, value.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
}

bool Statement::integer(int index, std::int64_t value)
{
    return sqlite3_bind_int64(handle, index, static_cast<sqlite3_int64>(value)) == SQLITE_OK;
}

bool Statement::real(int index, double value)
{
    return sqlite3_bind_double(handle, index, value) == SQLITE_OK;
}

std::string Statement::columnText(int index) const
{
    const unsigned char *value = sqlite3_column_text(handle, index);
    return value != nullptr ? std::string(reinterpret_cast<const char *>(value)) : std::string();
}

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

namespace
{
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
} // namespace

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
} // namespace knowledge_rows
} // namespace affect
