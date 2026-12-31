#ifndef REMINDER_STORE_H
#define REMINDER_STORE_H

#include "SqliteConnection.h"

#include <sqlite3.h>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// 提醒的送达状态（reminders.state）
namespace reminder_state
{
inline constexpr const char *kWaiting = "waiting"; // 等着触发，或等着重试
inline constexpr const char *kSending = "sending"; // 已经取出去送，还没有送达结果
inline constexpr const char *kFailed = "failed";   // 多次没送到，不再自动发
}

// 提醒的持久化记录：trigger_at 为本地时区换算的 unix 秒
struct ReminderRecord
{
    int64_t id = 0;
    uint64_t user_id = 0;
    std::string content;
    int64_t trigger_at = 0;
    std::string repeat_rule; // none | daily | weekly
    int64_t created_at = 0;
    std::string state = reminder_state::kWaiting;
    // 还没送到的那一次原定的时间，0 = 没有这样的一次。不能用 trigger_at 代替：
    // 重试时它是重试的时间，重复提醒发送中时它已经是下一次
    int64_t occurrence_at = 0;
    int attempts = 0; // 那一次已经送过几回
    std::string origin; // 在哪个会话里设的（Port/Conversation.h），不透明；空 = 不知道
};

// SQLite 存储适配器：提醒的写入/查询/删除/滚动触发时间。
// 类内 mutex 串行化访问；没打开、写不进、读不出都记 ERROR，不抛异常。
// 查询返回空 = 不知道（库没打开或没读成），和“没有提醒”是两回事
class ReminderStore
{
public:
    explicit ReminderStore(const std::string &dbPath);

    ReminderStore(const ReminderStore &) = delete;
    ReminderStore &operator=(const ReminderStore &) = delete;

    bool isOpen() const { return db != nullptr; }

    // 写入一条提醒，返回自增 id（失败返回 0）
    int64_t insert(uint64_t user_id, const std::string &content,
                   int64_t trigger_at, const std::string &repeat_rule, const std::string &origin = {});

    // 某用户还会触发的提醒，加上标成失败的，按 trigger_at 升序
    std::optional<std::vector<ReminderRecord>> listForUser(uint64_t user_id);

    // 某用户还会触发的提醒条数
    std::optional<std::size_t> countForUser(uint64_t user_id);

    // 全部待触发提醒（启动重建内存队列用），按 trigger_at 升序
    std::optional<std::vector<ReminderRecord>> loadPending();

    // 全部停在“发送中”的提醒（启动补发用），按 trigger_at 升序
    std::optional<std::vector<ReminderRecord>> loadSending();

    bool deleteById(int64_t id);

    // 重复提醒滚动到下一次触发时间，没送到的那一次不再管
    bool updateTrigger(int64_t id, int64_t trigger_at);

    // 取出去送：nextTrigger 是重复提醒的下一次，一次性提醒传原定时间
    bool markSending(int64_t id, int64_t occurrence_at, int attempts, int64_t nextTrigger);
    // 没送到，retryAt 再送
    bool scheduleRetry(int64_t id, int64_t retryAt);
    // 不再自动发，留在库里
    bool markFailed(int64_t id);
    // 重复提醒的这一次结束了，等下一次
    bool finishOccurrence(int64_t id);

private:
    std::optional<std::vector<ReminderRecord>> loadByState(const char *state);
    // 改一行，返回是否真的改到了；purpose 写进错误日志
    bool updateRow(const std::string &purpose, const char *sql, const std::vector<int64_t> &values);

    // 查询的开头；没有 origin 列时那一项取空串
    std::string selectColumns() const;

    SqliteConnection db;
    // 补不上 origin 列时为假：提醒照常工作，只是不记在哪设的
    bool hasOriginColumn = false;
    mutable std::mutex dbMutex;
};

#endif // REMINDER_STORE_H
