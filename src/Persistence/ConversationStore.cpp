#include "ConversationStore.h"
#include "SqliteColumns.h"
#include "../Log/Log.h"
#include "../Memory/TextRecall.h"
#include "../utils/FsUtil.h"
#include <algorithm>
#include <unordered_map>
#include <utility>

namespace
{
std::string escapeLikePattern(const std::string &value)
{
    std::string escaped;
    escaped.reserve(value.size());
    for (char character : value)
    {
        if (character == '%' || character == '_' || character == '\\')
            escaped.push_back('\\');
        escaped.push_back(character);
    }
    return escaped;
}

// 一行会话；查询的列依次是 id、role、content、timestamp、origin
TimestampedMessage readMessage(sqlite3_stmt *stmt)
{
    TimestampedMessage message;
    message.id = static_cast<int64_t>(sqlite3_column_int64(stmt, 0));
    message.role = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
    message.content = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
    message.timestamp = static_cast<time_t>(sqlite3_column_int64(stmt, 3));
    message.origin = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 4));
    return message;
}
}

ConversationStore::ConversationStore(const std::string &dbPath)
{
    utils::ensureParentDirectories(dbPath);
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK)
    {
        LOG_ERROR("SQLite 打开失败，对话将仅存内存：" + std::string(sqlite3_errmsg(db)));
        sqlite3_close(db);
        db = nullptr;
        return;
    }
    sqlite3_busy_timeout(db, 5000);
    // WAL 提升并发写稳定性
    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);

    const char *ddl =
        "CREATE TABLE IF NOT EXISTS conversations ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " user_id INTEGER NOT NULL,"
        " role TEXT NOT NULL,"
        " content TEXT NOT NULL,"
        " timestamp INTEGER NOT NULL,"
        " origin TEXT NOT NULL DEFAULT '');";
    char *err = nullptr;
    if (sqlite3_exec(db, ddl, nullptr, nullptr, &err) != SQLITE_OK)
    {
        LOG_ERROR("SQLite 建表失败，对话将仅存内存：" + std::string(err ? err : "?"));
        sqlite3_free(err);
        sqlite3_close(db);
        db = nullptr;
        return;
    }
    // 来源（ADR-049）：之前建的表没有这一列，旧行补成“不知道来源”
    if (!addColumnIfMissing(db, "conversations", "origin", "TEXT NOT NULL DEFAULT ''"))
    {
        LOG_ERROR("会话表缺来源列，对话将仅存内存");
        sqlite3_close(db);
        db = nullptr;
        return;
    }
    sqlite3_exec(db,
        "CREATE INDEX IF NOT EXISTS idx_user_time ON conversations(user_id, timestamp);",
        nullptr, nullptr, nullptr);
    // 上下文起点表：#重置对话 轻重置的持久化边界，只影响冷启动加载，不删历史行
    sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS context_state ("
        " user_id INTEGER PRIMARY KEY,"
        " context_start_id INTEGER NOT NULL DEFAULT 0);",
        nullptr, nullptr, nullptr);
    // 用户人格表：#设置人格 的持久化，重启后还原；clearUser 不动这张表，
    // #重置上下文 删历史但保留人格的语义由调用方保证
    sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS user_persona ("
        " user_id INTEGER PRIMARY KEY,"
        " prompt TEXT NOT NULL);",
        nullptr, nullptr, nullptr);
}

ConversationStore::~ConversationStore()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db)
        sqlite3_close(db);
}

int64_t ConversationStore::append(uint64_t user_id, const std::string &role,
                                  const std::string &content, time_t timestamp, const std::string &origin)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return 0; // 降级：纯内存模式
    const char *sql =
        "INSERT INTO conversations (user_id, role, content, timestamp, origin) VALUES (?,?,?,?,?);";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("append prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return 0;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    sqlite3_bind_text(stmt, 2, role.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, content.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(timestamp));
    sqlite3_bind_text(stmt, 5, origin.c_str(), -1, SQLITE_TRANSIENT);
    int64_t insertedId = 0;
    if (sqlite3_step(stmt) != SQLITE_DONE)
        LOG_ERROR("append step 失败：" + std::string(sqlite3_errmsg(db)));
    else
        insertedId = static_cast<int64_t>(sqlite3_last_insert_rowid(db));
    sqlite3_finalize(stmt);
    return insertedId;
}

std::vector<TimestampedMessage> ConversationStore::loadAll(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::vector<TimestampedMessage> out;
    if (!db)
        return out;
    const char *sql =
        "SELECT id, role, content, timestamp, origin FROM conversations "
        "WHERE user_id=? ORDER BY id ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("loadAll prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return out;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        out.push_back(readMessage(stmt));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<TimestampedMessage> ConversationStore::loadFrom(uint64_t user_id,
                                                            int64_t startId)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::vector<TimestampedMessage> out;
    if (!db)
        return out;
    if (startId < 0)
        startId = 0;
    const char *sql =
        "SELECT id, role, content, timestamp, origin FROM conversations "
        "WHERE user_id=? AND id>=? ORDER BY id ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("loadFrom prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return out;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(startId));
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        out.push_back(readMessage(stmt));
    }
    sqlite3_finalize(stmt);
    return out;
}

int64_t ConversationStore::contextStartId(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return 0;
    const char *sql = "SELECT context_start_id FROM context_state WHERE user_id=?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("contextStartId prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return 0;
    }
    int64_t startId = 0;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    if (sqlite3_step(stmt) == SQLITE_ROW)
        startId = static_cast<int64_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return startId;
}

void ConversationStore::setContextStartId(uint64_t user_id, int64_t startId)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return;
    if (startId < 0)
        startId = 0;
    const char *sql =
        "INSERT INTO context_state (user_id, context_start_id) VALUES (?,?) "
        "ON CONFLICT(user_id) DO UPDATE SET context_start_id=excluded.context_start_id;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("setContextStartId prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(startId));
    if (sqlite3_step(stmt) != SQLITE_DONE)
        LOG_ERROR("setContextStartId step 失败：" + std::string(sqlite3_errmsg(db)));
    sqlite3_finalize(stmt);
}

std::string ConversationStore::loadPersona(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return {};
    const char *sql = "SELECT prompt FROM user_persona WHERE user_id=?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("loadPersona prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return {};
    }
    std::string prompt;
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    if (sqlite3_step(stmt) == SQLITE_ROW)
    {
        const unsigned char *text = sqlite3_column_text(stmt, 0);
        if (text != nullptr)
            prompt = reinterpret_cast<const char *>(text);
    }
    sqlite3_finalize(stmt);
    return prompt;
}

void ConversationStore::savePersona(uint64_t user_id, const std::string &prompt)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return;
    const char *sql =
        "INSERT INTO user_persona (user_id, prompt) VALUES (?,?) "
        "ON CONFLICT(user_id) DO UPDATE SET prompt=excluded.prompt;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("savePersona prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    sqlite3_bind_text(stmt, 2, prompt.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE)
        LOG_ERROR("savePersona step 失败：" + std::string(sqlite3_errmsg(db)));
    sqlite3_finalize(stmt);
}

void ConversationStore::clearPersona(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return;
    const char *sql = "DELETE FROM user_persona WHERE user_id=?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("clearPersona prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    if (sqlite3_step(stmt) != SQLITE_DONE)
        LOG_ERROR("clearPersona step 失败：" + std::string(sqlite3_errmsg(db)));
    sqlite3_finalize(stmt);
}

std::vector<TimestampedMessage> ConversationStore::search(uint64_t user_id, const std::string &keyword)
{
    auto result = searchMany(user_id, {keyword}, 30);
    std::sort(result.begin(), result.end(), [](const TimestampedMessage &left,
                                               const TimestampedMessage &right) {
        return left.id < right.id;
    });
    return result;
}

std::vector<TimestampedMessage> ConversationStore::searchMany(
    uint64_t user_id, const std::vector<std::string> &queries, std::size_t limit,
    int64_t excludeMessageId, const RecallReach &reach)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db || queries.empty() || limit == 0)
        return {};

    const RecallQueryPlan plan = buildRecallQueryPlan(queries);
    if (plan.terms.empty())
        return {};

    std::unordered_map<int64_t, TimestampedMessage> candidates;
    const std::size_t candidateLimit = std::max<std::size_t>(30, limit * 8);
    const char *sql =
        "SELECT id, role, content, timestamp, origin FROM conversations "
        "WHERE user_id=? AND (?=0 OR id<>?) AND content LIKE ? ESCAPE '\\' "
        "ORDER BY id DESC;";
    for (const auto &term : plan.terms)
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        {
            LOG_ERROR("searchMany prepare 失败：" + std::string(sqlite3_errmsg(db)));
            break;
        }
        const std::string pattern = "%" + escapeLikePattern(term.text) + "%";
        sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
        sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(excludeMessageId));
        sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(excludeMessageId));
        sqlite3_bind_text(stmt, 4, pattern.c_str(), -1, SQLITE_TRANSIENT);
        // 边读边数，不写成 SQL 的 LIMIT：够不着的不能占名额
        std::size_t visibleRows = 0;
        while (visibleRows < candidateLimit && sqlite3_step(stmt) == SQLITE_ROW)
        {
            TimestampedMessage message = readMessage(stmt);
            if (!reach.canSee(message.origin))
                continue;
            ++visibleRows;
            message.relevance = scoreRecallText(plan, message.content);
            auto iterator = candidates.find(message.id);
            if (iterator == candidates.end() || iterator->second.relevance < message.relevance)
                candidates[message.id] = std::move(message);
        }
        sqlite3_finalize(stmt);
    }

    std::vector<TimestampedMessage> result;
    result.reserve(candidates.size());
    for (auto &entry : candidates)
        result.push_back(std::move(entry.second));
    std::sort(result.begin(), result.end(), [](const TimestampedMessage &left,
                                               const TimestampedMessage &right) {
        if (left.relevance != right.relevance)
            return left.relevance > right.relevance;
        return left.id > right.id;
    });
    if (result.size() > limit)
        result.resize(limit);
    return result;
}

std::vector<TimestampedMessage> ConversationStore::loadByIdRange(
    uint64_t user_id, int64_t start_id, int64_t end_id, int padding, const RecallReach &reach)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    std::vector<TimestampedMessage> out;
    if (!db || start_id <= 0 || end_id <= 0)
        return out;

    if (start_id > end_id)
        std::swap(start_id, end_id);
    const int64_t lowerBound = std::max<int64_t>(1, start_id - std::max(0, padding));
    const int64_t upperBound = end_id + std::max(0, padding);

    const char *sql =
        "SELECT id, role, content, timestamp, origin FROM conversations "
        "WHERE user_id=? AND id BETWEEN ? AND ? ORDER BY id ASC;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("loadByIdRange prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return out;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(lowerBound));
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(upperBound));
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        TimestampedMessage message = readMessage(stmt);
        if (reach.canSee(message.origin))
            out.push_back(std::move(message));
    }
    sqlite3_finalize(stmt);
    return out;
}

int64_t ConversationStore::latestId()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return 0;
    // 不用 MAX(id)：最后几行被撤回后它会变小，之后借用它的反而排到前面
    const char *sql = "SELECT seq FROM sqlite_sequence WHERE name='conversations';";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("latestId prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return 0;
    }
    int64_t id = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        id = static_cast<int64_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return id;
}

std::optional<time_t> ConversationStore::lastTimestamp(uint64_t user_id, const std::string &origin)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db || origin.empty())
        return std::nullopt;
    const char *sql =
        "SELECT timestamp FROM conversations WHERE user_id=? AND origin=? ORDER BY id DESC LIMIT 1;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("lastTimestamp prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return std::nullopt;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    sqlite3_bind_text(stmt, 2, origin.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<time_t> timestamp;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        timestamp = static_cast<time_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return timestamp;
}

std::optional<bool> ConversationStore::hasMessages(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    const char *sql = "SELECT 1 FROM conversations WHERE user_id=? LIMIT 1;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("hasMessages prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return std::nullopt;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    std::optional<bool> found;
    const int result = sqlite3_step(stmt);
    if (result == SQLITE_ROW || result == SQLITE_DONE)
        found = result == SQLITE_ROW;
    else
        LOG_ERROR("hasMessages step 失败：" + std::string(sqlite3_errmsg(db)));
    sqlite3_finalize(stmt);
    return found;
}

bool ConversationStore::clearUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return false;
    const char *sql = "DELETE FROM conversations WHERE user_id=?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("clearUser prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return false;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    const bool cleared = sqlite3_step(stmt) == SQLITE_DONE;
    if (!cleared)
        LOG_ERROR("clearUser step 失败：" + std::string(sqlite3_errmsg(db)));
    sqlite3_finalize(stmt);
    return cleared;
}

bool ConversationStore::removeFrom(uint64_t user_id, int64_t firstId)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db || firstId <= 0)
        return false;
    const char *sql = "DELETE FROM conversations WHERE user_id=? AND id>=?;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        LOG_ERROR("removeFrom prepare 失败：" + std::string(sqlite3_errmsg(db)));
        return false;
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(user_id));
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(firstId));
    const bool removed = sqlite3_step(stmt) == SQLITE_DONE;
    if (!removed)
        LOG_ERROR("removeFrom step 失败：" + std::string(sqlite3_errmsg(db)));
    sqlite3_finalize(stmt);
    return removed;
}
