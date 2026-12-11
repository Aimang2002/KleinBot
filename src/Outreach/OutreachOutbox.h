#ifndef OUTREACH_OUTBOX_H
#define OUTREACH_OUTBOX_H

#include "../Port/DeliveryReceipt.h"
#include "../Port/MessageSenderPort.h"
#include "OutreachSourceRegistry.h"
#include "OutreachTypes.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// 主动消息出口（Outreach Outbox）：所有“主动给收件人（部署语义上是管理员）发消息”
// 的功能都投到这里，由出口统一决定发不发、何时发、怎么合并、记下发了什么。
//
// 边界：出口不认识任何具体功能，也不认识 ChatService，也不认识任何平台。
//   - 来源在启动期把 OutreachSource 注册进 OutreachSourceRegistry，具体 id 只出现在注册处；
//   - Persona 口吻的文字由构造时注入的 Renderer 生成，出口只认这个函数；
//   - 收件人由构造时注入的 RecipientFn 决定（便于热重载），返回的是端口里的
//     平台无关地址 OutboundTarget；nullopt = 当前没有收件人。哪个平台的什么 ID
//     算“管理员”，由组合根翻译，出口不知道也不需要知道；
//   - 实际发送只经 MessageSenderPort（target 原样透传）。
//
// 线程模型：
//   - post() 可从任意线程调用，只入队（队列有上限，满了丢最旧并告警）；
//   - flush(now) 由外部周期调用（一个线程），渲染与发送都发生在这个调用线程；
//   - onReceipt() 由传输线程调用，只碰记录表，不渲染、不做 IO；
//   - recent() 只读记录副本。
//
// 本条地基有意不做的（以后再做）：管理员回复路由、免打扰时段、持久化。
// 扩展点：
//   - 回复路由：OutreachRecord.origins 保留了合并消息里每个来源/主题，
//     以后用 messageIdRaw 反查“这条主动消息是谁问的”；不改变现有记录字段；
//   - 免打扰：在 flush 里对批次加一道时间判断即可，post 与来源声明不必动；
//   - 持久化：记录已是自包含的值类型，correlation_id 带启动标识所以跨进程不撞号，
//     换一个存储实现即可，接口不变；
//   - 给多个收件人发主动消息：本出口的收件人只由 RecipientFn 决定，扩到多个收件人
//     需要新的收件人抽象，不塞进 OutreachNotice。
class OutreachOutbox final : public DeliveryReceiptSink
{
public:
    // 收件人：返回这次要发给的平台无关地址；nullopt = 当前没有收件人，整批丢弃。
    // 为什么是函数而不是值：收件人随部署配置变化，出口每次 flush 现取一次。
    using RecipientFn = std::function<std::optional<OutboundTarget>()>;
    // Persona 渲染函数：入参是渲染请求，返回最终文字；返回空表示生成失败。
    using Renderer = std::function<std::string(const OutreachRenderRequest &request)>;

    static constexpr std::size_t kMaxQueuedNotices = 64;
    static constexpr std::size_t kMaxRecords = 50;
    static constexpr std::size_t kMaxRateLimitedPerHour = 6;
    static constexpr std::int64_t kRateWindowSeconds = 3600;
    // 去重表的条目上限：主题多起来时按最旧的淘汰，表不会无界增长
    static constexpr std::size_t kMaxCooldownEntries = 256;

    // startedAtSeconds：本次进程的启动时刻（秒），用于 correlation_id 的启动标识；
    // 0 = 用构造时的系统时钟。测试传固定值即可得到稳定 id。
    OutreachOutbox(const OutreachSourceRegistry &registry, MessageSenderPort &sender,
                   RecipientFn recipient, Renderer renderer = {},
                   std::int64_t startedAtSeconds = 0);

    OutreachOutbox(const OutreachOutbox &) = delete;
    OutreachOutbox &operator=(const OutreachOutbox &) = delete;

    // 投递一条主动消息：只做来源校验并入队，不渲染、不发送、不阻塞。
    // 未注册来源被拒绝并记 WARNING；返回是否入队。队列满时丢最旧的一条并记 WARNING。
    bool post(OutreachNotice notice);

    // 处理当前队列：去重 → 全局限额 → 合并 → 渲染 Persona → 经 MessageSenderPort 发出。
    // now 由调用方给出（秒），本轮所有判断与记录都用它；不得与 post 并行执行多个 flush。
    // 超出全局每小时上限的消息不丢弃：按原投递顺序留在队列最前面，下一个名额出现时再发。
    // 合并批次出现在它最早那条消息的位置上，因此单条消息与合并批次之间的先后也按投递顺序。
    void flush(std::int64_t now);

    // 最近的记录副本，按发出顺序（旧 → 新），最多 n 条且不超过 kMaxRecords。
    std::vector<OutreachRecord> recent(std::size_t n) const;

    // 当前去重表的条目数（过期条目在每次 flush 时清掉）；用于资源上限自检与测试。
    std::size_t cooldownEntryCount() const;

    // 回执：按 correlation_id 找回本出口发出的记录，更新状态与消息 ID。
    // 不是自己的 correlation_id 静默忽略；线程安全、不渲染、不做 IO。
    void onReceipt(DeliveryReceipt receipt) override;

private:
    struct QueuedNotice
    {
        OutreachNotice notice;
        OutreachSource source;
        std::string topicKey; // topic 为空时已回退为 sourceId
        // 入队序号：延后重排时按它恢复原投递顺序（合并批次与单条消息混在一起也一样）
        std::uint64_t sequence = 0;
    };

    struct CooldownEntry
    {
        std::int64_t lastSentAt = 0;
        std::int64_t cooldownSeconds = 0;
    };

    // 调用前必须持有 stateMutex_。清理一小时前的计数，再尝试占一个全局名额。
    bool reserveRateSlotLocked(std::int64_t now);
    // 调用前必须持有 stateMutex_：释放最近一次占用的名额（渲染失败时用）。
    void releaseRateSlotLocked();
    // 调用前必须持有 stateMutex_：清掉已过冷却期的去重条目。
    void pruneCooldownsLocked(std::int64_t now);

    void markTopicSent(const QueuedNotice &notice, std::int64_t now);
    // 把这一轮没发出去的消息按入队序号放回队列最前面（保持原顺序），并守住队列上限。
    void requeueFront(std::vector<QueuedNotice> deferred);

    // 生成记录、分配 correlation_id、经端口发出。origins 非空，target 由调用方取好。
    void deliverText(const std::string &text, OutreachVoice voice,
                     const std::vector<OutreachRecordOrigin> &origins,
                     const OutboundTarget &target, std::int64_t now);

    std::string correlationIdFor(std::uint64_t sequence) const;

    const OutreachSourceRegistry &registry_;
    MessageSenderPort &sender_;
    const RecipientFn recipient_;
    const Renderer renderer_;
    const std::int64_t startedAtSeconds_;

    mutable std::mutex queueMutex_;
    std::deque<QueuedNotice> queue_;
    std::uint64_t queueSequence_ = 0; // 入队序号，只需在 queueMutex_ 内递增

    mutable std::mutex stateMutex_;
    // (sourceId, topic) → 上次实际发出的时刻与冷却时长。两个来源用同一个 topic
    // 互不影响：去重按来源各自算。
    std::map<std::pair<std::string, std::string>, CooldownEntry> lastSentAt_;
    std::deque<std::int64_t> rateSentAt_; // 计入全局上限的发送时刻
    bool rateLimitWarned_ = false;        // 一轮名额耗尽只告警一次，名额恢复后重置

    mutable std::mutex recordsMutex_;
    std::uint64_t nextSequence_ = 0;
    std::deque<OutreachRecord> records_;

    std::atomic<bool> warnedNoRecipient_{false};
};

#endif // OUTREACH_OUTBOX_H
