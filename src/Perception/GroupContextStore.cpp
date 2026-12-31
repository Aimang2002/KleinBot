#include "GroupContextStore.h"
#include "../Log/Log.h"
#include "../Persistence/SchemaUpgrade.h"
#include "../Persistence/SqliteStatement.h"

#include <sqlite3.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <utility>

namespace
{
// 双上限（用户定规 2026-09-15）：每群最近 300 条 + 24 小时 TTL
constexpr std::size_t kMaxMessagesPerGroup = 300;
constexpr std::int64_t kTtlSeconds = 24 * 60 * 60;

// 只看磁盘上的时间，不管内存里有没有这一行；没删成抛 SqliteError
void deleteBefore(sqlite3 *db, std::int64_t horizon)
{
    executeSql(db, "DELETE FROM group_messages WHERE ts<" + std::to_string(horizon) + ";");
}

bool hasGroupMessages(sqlite3 *db)
{
    return sqlite3_table_column_metadata(db, nullptr, "group_messages", nullptr, nullptr, nullptr,
                                         nullptr, nullptr, nullptr) == SQLITE_OK;
}

void createTables(sqlite3 *db)
{
    // 旧版本以加盐哈希伪名列 speaker_id 存发言人（T7b 的伪名化）——哈希不可逆、
    // 旧行无法还原为 QQ，且该结构从未发布（用户定规 2026-09-15 改存原始 QQ），
    // 检测到即整表重建（群内容本身是 24h 短时缓冲，成本可忽略）
    if (hasColumn(db, "group_messages", "speaker_id"))
    {
        LOG_WARNING("group_messages 旧伪名化结构已废弃（改存原始 QQ），整表重建");
        executeSql(db, "DROP TABLE group_messages;");
    }
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS perception_meta ("
               " key TEXT PRIMARY KEY,"
               " value TEXT NOT NULL);"
               "CREATE TABLE IF NOT EXISTS group_messages ("
               " seq INTEGER PRIMARY KEY,"
               " group_id INTEGER NOT NULL,"
               " user_id INTEGER NOT NULL,"
               " nickname TEXT NOT NULL,"
               " text TEXT NOT NULL,"
               " ts INTEGER NOT NULL,"
               " mentions_bot INTEGER NOT NULL DEFAULT 0,"
               " is_self INTEGER NOT NULL DEFAULT 0,"
               " message_id TEXT NOT NULL DEFAULT '',"
               " reply_to_message_id TEXT NOT NULL DEFAULT '');"
               "CREATE INDEX IF NOT EXISTS idx_group_messages_group"
               " ON group_messages(group_id, seq);"
               "CREATE TABLE IF NOT EXISTS engagement_cold ("
               " group_id INTEGER PRIMARY KEY,"
               " hourly_ema REAL NOT NULL DEFAULT -1,"
               " armed_ts INTEGER NOT NULL DEFAULT 0,"
               " day_anchor INTEGER NOT NULL DEFAULT 0,"
               " cold_today INTEGER NOT NULL DEFAULT 0,"
               " cooldown_until INTEGER NOT NULL DEFAULT 0);");
}
}

GroupContextStore::GroupContextStore(const std::string &dbPath)
    : db(openStore(dbPath, "group_context", {createTables}, "群上下文仅存内存（重启即失）"))
{
    if (db == nullptr)
        return;

    // 冷启动重建镜像：按 seq 升序读回全部存活行，nextSeq 接续
    std::map<std::uint64_t, std::deque<GroupMessageRecord>> stored;
    std::int64_t latest = 0;
    writesMessages = readWhole("读回群内容", [&]
    {
        SqliteStatement rows(db, "SELECT seq, group_id, user_id, nickname, text, ts,"
                                 " mentions_bot, is_self, message_id, reply_to_message_id"
                                 " FROM group_messages ORDER BY seq;");
        while (rows.next())
        {
            GroupMessageRecord record;
            record.seq = rows.integer(0);
            record.groupId = static_cast<std::uint64_t>(rows.integer(1));
            record.userId = static_cast<std::uint64_t>(rows.integer(2));
            record.nickname = rows.text(3);
            record.text = rows.text(4);
            record.timestamp = rows.integer(5);
            record.mentionsBot = rows.integer(6) != 0;
            record.isSelf = rows.integer(7) != 0;
            record.messageId = rows.text(8);
            record.replyToMessageId = rows.text(9);
            latest = std::max(latest, record.seq);
            stored[record.groupId].push_back(std::move(record));
        }
    });
    if (!writesMessages)
    {
        LOG_ERROR("群内容没读回来，这次运行收到的只存内存（重启即失）");
        return;
    }
    mirrors = std::move(stored);
    nextSeq = latest + 1;
    LOG_INFO("群内容库镜像重建：群 " + std::to_string(mirrors.size()) + " 个");
}

std::int64_t GroupContextStore::append(const GroupMessageRecord &record)
{
    std::int64_t seq = 0;
    std::int64_t evictedSeq = 0; // 0 = 没有淘汰
    {
        std::lock_guard<std::mutex> lock(mutex);
        seq = nextSeq++;
        auto &mirror = mirrors[record.groupId];
        mirror.push_back(record);
        mirror.back().seq = seq;
        if (mirror.size() > kMaxMessagesPerGroup)
        {
            evictedSeq = mirror.front().seq;
            mirror.pop_front();
        }
    }

    // 落库与淘汰在锁外：SQLite IO 不阻塞观察路径
    if (!writesMessages)
        return seq;
    writeTogether(db, "群内容写入", [&]
    {
        SqliteStatement message(db, "INSERT INTO group_messages"
                                    " (seq, group_id, user_id, nickname, text, ts,"
                                    "  mentions_bot, is_self, message_id, reply_to_message_id)"
                                    " VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10);");
        message.bind(seq, record.groupId, record.userId, record.nickname, record.text, record.timestamp,
                     record.mentionsBot, record.isSelf, record.messageId, record.replyToMessageId);
        message.run();
    });
    if (evictedSeq != 0)
        writeTogether(db, "淘汰超出条数的群内容", [&]
        {
            SqliteStatement(db, "DELETE FROM group_messages WHERE group_id=?1 AND seq<?2;")
                .bind(record.groupId, evictedSeq)
                .run();
        });
    return seq;
}

bool GroupContextStore::backfillMessageId(const std::string &correlationId,
                                          const std::string &messageId)
{
    if (correlationId.empty() || messageId.empty())
        return false;

    std::int64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        // 自消息总在各群镜像尾部附近：从新到旧找，命中即止
        for (auto &[groupId, mirror] : mirrors)
        {
            for (auto it = mirror.rbegin(); it != mirror.rend(); ++it)
            {
                if (it->isSelf && it->correlationId == correlationId)
                {
                    it->messageId = messageId;
                    seq = it->seq;
                    break;
                }
            }
            if (seq != 0)
                break;
        }
    }
    if (seq == 0)
        return false;

    if (writesMessages)
        writeTogether(db, "回填群自消息的 message_id", [&]
        { SqliteStatement(db, "UPDATE group_messages SET message_id=?1 WHERE seq=?2;").bind(messageId, seq).run(); });
    return true;
}

namespace
{
// 镜像按 seq 严格递增（append 锁内分配），二分定位
template <typename Mirror>
auto findBySeq(Mirror &mirror, std::int64_t seq) -> decltype(mirror.begin())
{
    const auto it = std::lower_bound(mirror.begin(), mirror.end(), seq,
                                     [](const GroupMessageRecord &record, std::int64_t value) {
                                         return record.seq < value;
                                     });
    if (it != mirror.end() && it->seq == seq)
        return it;
    return mirror.end();
}
}

bool GroupContextStore::updateText(std::uint64_t groupId, std::int64_t seq,
                                   const std::string &text)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto group = mirrors.find(groupId);
        if (group == mirrors.end())
            return false;
        const auto it = findBySeq(group->second, seq);
        if (it == group->second.end())
            return false;
        it->text = text;
    }

    // 落库在锁外（与 append 同一做法）
    if (writesMessages)
        writeTogether(db, "改写群消息文本", [&]
        { SqliteStatement(db, "UPDATE group_messages SET text=?1 WHERE seq=?2;").bind(text, seq).run(); });
    return true;
}

std::optional<std::string> GroupContextStore::findText(std::uint64_t groupId,
                                                       std::int64_t seq) const
{
    std::lock_guard<std::mutex> lock(mutex);
    const auto group = mirrors.find(groupId);
    if (group == mirrors.end())
        return std::nullopt;
    const auto it = findBySeq(group->second, seq);
    if (it == group->second.end())
        return std::nullopt;
    return it->text;
}

void GroupContextStore::prune(std::int64_t now)
{
    // 条数上限已在 append 内逐群处理，这里只管时间
    const std::int64_t horizon = now - kTtlSeconds;
    if (db != nullptr)
        deleteBefore(db, horizon);

    std::lock_guard<std::mutex> lock(mutex);
    for (auto &[groupId, mirror] : mirrors)
        mirror.erase(std::remove_if(mirror.begin(), mirror.end(),
                                    [horizon](const GroupMessageRecord &record)
                                    { return record.timestamp < horizon; }),
                     mirror.end());
}

void pruneStoredGroupMessages(const std::string &dbPath, std::int64_t now)
{
    if (!std::filesystem::exists(dbPath))
        return;
    const SqliteConnection db = SqliteConnection::openExisting(dbPath);
    if (hasGroupMessages(db))
        deleteBefore(db, now - kTtlSeconds);
}

std::vector<GroupMessageRecord> GroupContextStore::snapshot(std::uint64_t groupId) const
{
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = mirrors.find(groupId);
    if (it == mirrors.end())
        return {};
    return {it->second.begin(), it->second.end()};
}

std::int64_t GroupContextStore::latestSeq() const
{
    std::lock_guard<std::mutex> lock(mutex);
    return nextSeq - 1;
}

std::optional<std::map<std::uint64_t, EngagementColdRow>> GroupContextStore::loadEngagementCold() const
{
    if (db == nullptr)
        return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex);
    std::map<std::uint64_t, EngagementColdRow> stored;
    const bool read = readWhole("读冷启动状态", [&]
    {
        SqliteStatement rows(db, "SELECT group_id, hourly_ema, armed_ts, day_anchor,"
                                 " cold_today, cooldown_until FROM engagement_cold;");
        while (rows.next())
        {
            EngagementColdRow row;
            row.hourlyEma = rows.real(1);
            row.armedTs = rows.integer(2);
            row.dayAnchor = rows.integer(3);
            row.coldToday = static_cast<int>(rows.integer(4));
            row.cooldownUntil = rows.integer(5);
            stored[static_cast<std::uint64_t>(rows.integer(0))] = row;
        }
    });
    if (!read)
        return std::nullopt;
    return stored;
}

void GroupContextStore::saveEngagementCold(std::uint64_t groupId,
                                           const EngagementColdRow &row)
{
    if (db == nullptr)
        return;
    std::lock_guard<std::mutex> lock(mutex);
    writeTogether(db, "冷启动状态落库", [&]
    {
        SqliteStatement cold(db, "INSERT INTO engagement_cold(group_id, hourly_ema, armed_ts,"
                                 " day_anchor, cold_today, cooldown_until)"
                                 " VALUES(?1, ?2, ?3, ?4, ?5, ?6)"
                                 " ON CONFLICT(group_id) DO UPDATE SET"
                                 " hourly_ema=?2, armed_ts=?3, day_anchor=?4,"
                                 " cold_today=?5, cooldown_until=?6;");
        cold.bind(groupId, row.hourlyEma, row.armedTs, row.dayAnchor, row.coldToday, row.cooldownUntil).run();
    });
}
