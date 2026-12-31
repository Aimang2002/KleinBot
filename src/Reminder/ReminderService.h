#ifndef REMINDER_SERVICE_H
#define REMINDER_SERVICE_H

#include "../Persistence/ReminderStore.h"
#include "../Port/DeliveryReceipt.h"
#include "ReminderTime.h"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// 到期事件，由 popDue 原子批量取出
struct DueEvent
{
    int64_t id = 0;
    uint64_t user_id = 0;
    std::string content;
    int64_t scheduled_at = 0; // 原定触发时间
    std::string repeat_rule;  // none | daily | weekly
    bool late = false;        // 重启恢复的漏触发事件
    int attempts = 0;         // 这一次已经送过几回，含正在送的这一回
    std::string correlation_id; // 投递时带上，回执凭它找回这一条
};

// 提醒调度门面：SQLite 持久化 + 内存到期队列。
// 单一 mutex 同时保护队列与排队/取消/触发/回执的一致性；
// 构造时重建内存队列，超过补发窗口的漏触发事件直接删除；没读成的提醒这次运行不会响（记 ERROR，
// 库里不动，下次启动再补）。
//
// 到期的提醒取出时只标“发送中”，有了送达结果才算完：
//   送达、或不确定（可能已经送到） → 一次性的删掉，重复的等下一次
//   明确失败 → 隔 kRetryDelaySeconds 再送，一共送 kMaxAttempts 次；用完后一次性的标成失败留在库里，
//             重复的只放弃这一次
class ReminderService final : public DeliveryReceiptSink
{
public:
    explicit ReminderService(ReminderStore &store);

    ReminderService(const ReminderService &) = delete;
    ReminderService &operator=(const ReminderService &) = delete;

    // 注册提醒：持久化 + 入队，返回编号（失败返回 0）。
    // 不做时间校验（由 Action 层负责），但拒绝空内容与未知重复规则。
    // origin：在哪个会话里设的，不透明，空 = 不知道
    int64_t add(uint64_t user_id, const std::string &content,
                int64_t trigger_at, const std::string &repeat_rule, const std::string &origin = {});

    // 用户看得到的提醒：还会触发的，和多次没送到、标成失败的。
    // 一次性提醒“发送中”时不列出，也不能取消：它已经响了，收不回来
    // 没读成返回空，和“一条都没有”不同
    std::optional<std::vector<ReminderRecord>> list(uint64_t user_id);

    // 没读成返回空
    std::optional<std::size_t> pendingCount(uint64_t user_id) { return store.countForUser(user_id); }

    enum class CancelResult
    {
        Cancelled,
        NotFound, // 没有这条，或不是这个人的
        Failed    // 库没读成或没删成：提醒还在，到点照样会响
    };
    // 取消提醒，校验归属防止跨用户删除
    CancelResult cancel(uint64_t user_id, int64_t id);

    // 取出到期事件并标成“发送中”，至多 limit 条，按到期先后；取不下的留在队列里，状态不变。
    // daily/weekly 同时滚动到下一次并重新入队。
    // 调用方投递时带上 correlation_id；没能交出去的用 reportFailure 说明
    std::vector<DueEvent> popDue(int64_t now, std::size_t limit = std::numeric_limits<std::size_t>::max());

    // 没能交给发送通道（渲染或投递途中出了异常）：与回执明确失败同样处理
    void reportFailure(const DueEvent &event);

    // 回执（传输线程调用）：不是提醒的投递直接忽略
    void onReceipt(DeliveryReceipt receipt) override;

    static constexpr std::size_t kMaxPendingPerUser = 20;
    static constexpr int64_t kLateWindowSeconds = 86400; // 超过 24h 的漏触发丢弃
    static constexpr int64_t kRetryDelaySeconds = 60;    // 没送到，隔多久再送
    static constexpr int kMaxAttempts = 3;               // 一共送几次（含第一次）

private:
    // 这两个调用前必须持有 queueMutex（构造期间除外）
    void enqueue(int64_t fireAt, const DueEvent &event);
    void removeFromQueue(int64_t id);

    // status 取值同 DeliveryReceipt::status
    void settle(const std::string &correlationId, const std::string &status);

    ReminderStore &store;
    std::mutex queueMutex;
    // key = 触发时间戳，同秒多事件用 vector 承载（旧实现单值 map 会互相覆盖）
    std::map<int64_t, std::vector<DueEvent>> queue;
    // 提醒编号 → 正在送、还没有结果的那一次
    std::map<int64_t, DueEvent> sending;
};

#endif // REMINDER_SERVICE_H
