#include "ConversationStore.h"
#include "SchemaUpgrade.h"
#include "SqliteStatement.h"
#include "../Memory/TextRecall.h"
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
TimestampedMessage readMessage(const SqliteStatement &row)
{
    TimestampedMessage message;
    message.id = row.integer(0);
    message.role = row.text(1);
    message.content = row.text(2);
    message.timestamp = static_cast<time_t>(row.integer(3));
    message.origin = row.text(4);
    return message;
}

void createTables(sqlite3 *db)
{
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS conversations ("
               " id INTEGER PRIMARY KEY AUTOINCREMENT,"
               " user_id INTEGER NOT NULL,"
               " role TEXT NOT NULL,"
               " content TEXT NOT NULL,"
               " timestamp INTEGER NOT NULL,"
               " origin TEXT NOT NULL DEFAULT '');");
    // 来源（ADR-049）：之前建的表没有这一列，旧行补成“不知道来源”
    addColumnIfMissing(db, "conversations", "origin", "TEXT NOT NULL DEFAULT ''");
    executeSql(db, "CREATE INDEX IF NOT EXISTS idx_user_time ON conversations(user_id, timestamp);");
    // 上下文起点表：#重置对话 轻重置的持久化边界，只影响冷启动加载，不删历史行
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS context_state ("
               " user_id INTEGER PRIMARY KEY,"
               " context_start_id INTEGER NOT NULL DEFAULT 0);");
    // 用户人格表：#设置人格 的持久化，重启后还原；clearUser 不动这张表，
    // #重置上下文 删历史但保留人格的语义由调用方保证
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS user_persona ("
               " user_id INTEGER PRIMARY KEY,"
               " prompt TEXT NOT NULL);");
}
}

ConversationStore::ConversationStore(const std::string &dbPath)
    : db(openStore(dbPath, "conversation", {createTables}, "对话将仅存内存"))
{
}

int64_t ConversationStore::append(uint64_t user_id, const std::string &role,
                                  const std::string &content, time_t timestamp, const std::string &origin)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return 0; // 降级：纯内存模式
    int64_t id = 0;
    const bool stored = writeTogether(db, "存一句对话", [&]
    {
        SqliteStatement message(
            db, "INSERT INTO conversations (user_id, role, content, timestamp, origin) VALUES (?,?,?,?,?);");
        id = message.bind(user_id, role, content, static_cast<int64_t>(timestamp), origin).insert();
    });
    return stored ? id : 0;
}

std::vector<TimestampedMessage> ConversationStore::loadAll(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return {};
    std::vector<TimestampedMessage> messages;
    const bool read = readWhole("读一个人的全部对话", [&]
    {
        SqliteStatement rows(db, "SELECT id, role, content, timestamp, origin FROM conversations "
                                 "WHERE user_id=? ORDER BY id ASC;");
        rows.bind(user_id);
        while (rows.next())
            messages.push_back(readMessage(rows));
    });
    if (!read)
        return {};
    return messages;
}

std::optional<std::vector<TimestampedMessage>> ConversationStore::loadFrom(uint64_t user_id, int64_t startId)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    std::vector<TimestampedMessage> messages;
    const bool read = readWhole("读上下文起点之后的对话", [&]
    {
        SqliteStatement rows(db, "SELECT id, role, content, timestamp, origin FROM conversations "
                                 "WHERE user_id=? AND id>=? ORDER BY id ASC;");
        rows.bind(user_id, std::max<int64_t>(0, startId));
        while (rows.next())
            messages.push_back(readMessage(rows));
    });
    if (!read)
        return std::nullopt;
    return messages;
}

std::optional<int64_t> ConversationStore::contextStartId(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    int64_t startId = 0;
    const bool read = readWhole("读上下文起点", [&]
    {
        SqliteStatement row(db, "SELECT context_start_id FROM context_state WHERE user_id=?;");
        if (row.bind(user_id).next())
            startId = row.integer(0);
    });
    if (!read)
        return std::nullopt;
    return startId;
}

void ConversationStore::setContextStartId(uint64_t user_id, int64_t startId)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return;
    writeTogether(db, "写上下文起点", [&]
    {
        SqliteStatement start(
            db, "INSERT INTO context_state (user_id, context_start_id) VALUES (?,?) "
                "ON CONFLICT(user_id) DO UPDATE SET context_start_id=excluded.context_start_id;");
        start.bind(user_id, std::max<int64_t>(0, startId)).run();
    });
}

std::optional<std::string> ConversationStore::loadPersona(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    std::string prompt;
    const bool read = readWhole("读一个人设置的人格", [&]
    {
        SqliteStatement row(db, "SELECT prompt FROM user_persona WHERE user_id=?;");
        if (row.bind(user_id).next())
            prompt = row.text(0);
    });
    if (!read)
        return std::nullopt;
    return prompt;
}

void ConversationStore::savePersona(uint64_t user_id, const std::string &prompt)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return;
    writeTogether(db, "存一个人设置的人格", [&]
    {
        SqliteStatement persona(db, "INSERT INTO user_persona (user_id, prompt) VALUES (?,?) "
                                    "ON CONFLICT(user_id) DO UPDATE SET prompt=excluded.prompt;");
        persona.bind(user_id, prompt).run();
    });
}

void ConversationStore::clearPersona(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return;
    writeTogether(db, "清掉一个人设置的人格",
                  [&] { SqliteStatement(db, "DELETE FROM user_persona WHERE user_id=?;").bind(user_id).run(); });
}

std::vector<TimestampedMessage> ConversationStore::search(uint64_t user_id, const std::string &keyword)
{
    std::vector<TimestampedMessage> result;
    if (auto found = searchMany(user_id, {keyword}, 30))
        result = std::move(*found);
    std::sort(result.begin(), result.end(), [](const TimestampedMessage &left,
                                               const TimestampedMessage &right) {
        return left.id < right.id;
    });
    return result;
}

std::optional<std::vector<TimestampedMessage>> ConversationStore::searchMany(
    uint64_t user_id, const std::vector<std::string> &queries, std::size_t limit,
    int64_t excludeMessageId, const RecallReach &reach)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    std::vector<TimestampedMessage> result;
    if (queries.empty() || limit == 0)
        return result;

    const RecallQueryPlan plan = buildRecallQueryPlan(queries);
    if (plan.terms.empty())
        return result;

    std::unordered_map<int64_t, TimestampedMessage> candidates;
    const std::size_t candidateLimit = std::max<std::size_t>(30, limit * 8);
    const bool read = readWhole("搜原始对话", [&]
    {
        for (const auto &term : plan.terms)
        {
            SqliteStatement rows(db, "SELECT id, role, content, timestamp, origin FROM conversations "
                                     "WHERE user_id=? AND (?=0 OR id<>?) AND content LIKE ? ESCAPE '\\' "
                                     "ORDER BY id DESC;");
            rows.bind(user_id, excludeMessageId, excludeMessageId, "%" + escapeLikePattern(term.text) + "%");
            // 边读边数，不写成 SQL 的 LIMIT：够不着的不能占名额
            std::size_t visibleRows = 0;
            while (visibleRows < candidateLimit && rows.next())
            {
                TimestampedMessage message = readMessage(rows);
                if (!reach.canSee(message.origin))
                    continue;
                ++visibleRows;
                message.relevance = scoreRecallText(plan, message.content);
                auto iterator = candidates.find(message.id);
                if (iterator == candidates.end() || iterator->second.relevance < message.relevance)
                    candidates[message.id] = std::move(message);
            }
        }
    });
    if (!read)
        return std::nullopt;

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
    if (!db || start_id <= 0 || end_id <= 0)
        return {};

    if (start_id > end_id)
        std::swap(start_id, end_id);
    const int64_t lowerBound = std::max<int64_t>(1, start_id - std::max(0, padding));
    const int64_t upperBound = end_id + std::max(0, padding);

    std::vector<TimestampedMessage> messages;
    const bool read = readWhole("按行号读对话", [&]
    {
        SqliteStatement rows(db, "SELECT id, role, content, timestamp, origin FROM conversations "
                                 "WHERE user_id=? AND id BETWEEN ? AND ? ORDER BY id ASC;");
        rows.bind(user_id, lowerBound, upperBound);
        while (rows.next())
        {
            TimestampedMessage message = readMessage(rows);
            if (reach.canSee(message.origin))
                messages.push_back(std::move(message));
        }
    });
    if (!read)
        return {};
    return messages;
}

int64_t ConversationStore::latestId()
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return 0;
    int64_t id = 0;
    readWhole("读用过的最大行号", [&]
    {
        // 不用 MAX(id)：最后几行被撤回后它会变小，之后借用它的反而排到前面
        SqliteStatement row(db, "SELECT seq FROM sqlite_sequence WHERE name='conversations';");
        if (row.next())
            id = row.integer(0);
    });
    return id;
}

std::optional<time_t> ConversationStore::lastTimestamp(uint64_t user_id, const std::string &origin)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db || origin.empty())
        return std::nullopt;
    std::optional<time_t> timestamp;
    readWhole("读上次说话的时间", [&]
    {
        SqliteStatement row(
            db, "SELECT timestamp FROM conversations WHERE user_id=? AND origin=? ORDER BY id DESC LIMIT 1;");
        if (row.bind(user_id, origin).next())
            timestamp = static_cast<time_t>(row.integer(0));
    });
    return timestamp;
}

std::optional<bool> ConversationStore::hasMessages(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return std::nullopt;
    std::optional<bool> found;
    readWhole("查有没有聊过", [&]
    { found = SqliteStatement(db, "SELECT 1 FROM conversations WHERE user_id=? LIMIT 1;").bind(user_id).next(); });
    return found;
}

bool ConversationStore::clearUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db)
        return false;
    return writeTogether(db, "清除一个人的对话",
                         [&] { SqliteStatement(db, "DELETE FROM conversations WHERE user_id=?;").bind(user_id).run(); });
}

bool ConversationStore::removeFrom(uint64_t user_id, int64_t firstId)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (!db || firstId <= 0)
        return false;
    return writeTogether(db, "撤回对话", [&]
    { SqliteStatement(db, "DELETE FROM conversations WHERE user_id=? AND id>=?;").bind(user_id, firstId).run(); });
}
