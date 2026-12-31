#ifndef CONVERSATION_STORE_H
#define CONVERSATION_STORE_H

#include "../Port/RecallReach.h"
#include "../Port/TimestampedMessage.h"
#include "SqliteConnection.h"
#include <sqlite3.h>
#include <string>
#include <vector>
#include <cstdint>
#include <mutex>
#include <optional>

// SQLite 存储适配器：对话历史的落盘/读回/检索/删除。
// 线程安全由调用方（UserSessionService 的 mutex_message）保证，本类不加锁。
// 没打开、写不进、读不出都记 ERROR，不抛异常。返回 std::optional 的查询，空 = 不知道（库没打开或没读成），
// 和“没有”是两回事；别的查询没读成时当作没有，调用方不会因此做错事
class ConversationStore
{
public:
    explicit ConversationStore(const std::string &dbPath);

    ConversationStore(const ConversationStore &) = delete;
    ConversationStore &operator=(const ConversationStore &) = delete;

    bool isOpen() const { return db != nullptr; }

    // 追加一条消息（write-through 的写入点），返回行号；0 = 没落库。origin：在哪个会话里说的，不透明，空 = 不知道
    int64_t append(uint64_t user_id, const std::string &role,
                   const std::string &content, time_t timestamp, const std::string &origin = {});

    // 读回某用户全部历史，按 id 升序（= 插入顺序），供召回/检索使用
    std::vector<TimestampedMessage> loadAll(uint64_t user_id);

    // 读回某用户 id >= startId 的历史，按 id 升序（冷启动加载入口）
    std::optional<std::vector<TimestampedMessage>> loadFrom(uint64_t user_id, int64_t startId);

    // 读取某用户上下文起点（#重置对话 轻重置的持久化边界），无记录返回 0
    std::optional<int64_t> contextStartId(uint64_t user_id);

    // 设置/归零上下文起点；起点只影响 loadFrom，不删除任何历史行
    void setContextStartId(uint64_t user_id, int64_t startId);

    // 读取某用户持久化的人格（#设置人格 写入），无记录返回空串
    std::optional<std::string> loadPersona(uint64_t user_id);

    // 写入/覆盖人格；clearUser 与 #重置上下文 不触碰人格行
    void savePersona(uint64_t user_id, const std::string &prompt);

    // 删除人格记录（#人格还原 回退到 soul.md 默认人格）
    void clearPersona(uint64_t user_id);

    // 单关键词兼容接口，内部使用多查询检索，结果按 id 升序；没读成返回空列表
    std::vector<TimestampedMessage> search(uint64_t user_id, const std::string &keyword);

    // 下面两个查询都收 reach（ADR-049）：按每一行自己的来源判断，够不着的当它不存在，不占条数。
    // 多查询混合检索：拆分中文短语、去重并按文本相关性排序。
    std::optional<std::vector<TimestampedMessage>> searchMany(uint64_t user_id,
                                                              const std::vector<std::string> &queries,
                                                              std::size_t limit,
                                                              int64_t excludeMessageId = 0,
                                                              const RecallReach &reach = {});

    std::vector<TimestampedMessage> loadByIdRange(uint64_t user_id, int64_t start_id,
                                                  int64_t end_id, int padding = 1,
                                                  const RecallReach &reach = {});

    // 用过的最大行号，删掉的也算，所以只增不减；空库或没读成为 0
    int64_t latestId();

    // 某用户在某个会话里最近一行的时间；没有这样的行、没读成、或 origin 为空时返回空
    std::optional<time_t> lastTimestamp(uint64_t user_id, const std::string &origin);

    // 库里有没有这个人的话，不看上下文起点、不分在哪个会话里说的
    std::optional<bool> hasMessages(uint64_t user_id);

    // 删除某用户全部对话（配合 resetChat）
    bool clearUser(uint64_t user_id); // 没删成返回 false

    // 删除某用户 id >= firstId 的行（配合 removePreviousContext）；没删成返回 false，一行都不会少
    bool removeFrom(uint64_t user_id, int64_t firstId);

private:
    SqliteConnection db;
    mutable std::mutex dbMutex;
};

#endif // CONVERSATION_STORE_H
