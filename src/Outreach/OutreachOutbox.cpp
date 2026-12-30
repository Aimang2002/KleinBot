#include "OutreachOutbox.h"

#include "../Log/Log.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
using TopicKey = std::pair<std::string, std::string>;

OutreachDeliveryStatus mapReceiptStatus(const std::string &status)
{
    if (status == "sent")
        return OutreachDeliveryStatus::Sent;
    if (status == "failed")
        return OutreachDeliveryStatus::Failed;
    return OutreachDeliveryStatus::Unknown;
}

bool runInPlace(const std::function<void()> &task)
{
    task();
    return true;
}

bool isTerminal(OutreachDeliveryStatus status)
{
    return status == OutreachDeliveryStatus::Sent || status == OutreachDeliveryStatus::Failed;
}
} // namespace

OutreachOutbox::OutreachOutbox(const OutreachSourceRegistry &registry, MessageSenderPort &sender,
                               RecipientFn recipient, Renderer renderer,
                               std::int64_t startedAtSeconds, RenderExecutor renderExecutor)
    : registry_(registry), sender_(sender), recipient_(std::move(recipient)),
      renderer_(std::move(renderer)),
      startedAtSeconds_(startedAtSeconds != 0 ? startedAtSeconds
                                             : static_cast<std::int64_t>(std::time(nullptr))),
      renderExecutor_(renderExecutor ? std::move(renderExecutor) : RenderExecutor(runInPlace))
{
}

bool OutreachOutbox::post(OutreachNotice notice)
{
    const std::optional<OutreachSource> source = registry_.find(notice.sourceId);
    if (!source.has_value())
    {
        LOG_WARNING("主动消息被拒绝：未注册的来源 id=" + notice.sourceId);
        return false;
    }
    if (notice.text.empty())
    {
        LOG_WARNING("主动消息被拒绝：正文为空，来源 id=" + notice.sourceId);
        return false;
    }

    QueuedNotice queued;
    queued.topicKey = notice.topic.empty() ? notice.sourceId : notice.topic;
    queued.notice = std::move(notice);
    queued.source = *source;

    bool droppedOldest = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (queue_.size() >= kMaxQueuedNotices)
        {
            queue_.pop_front();
            droppedOldest = true;
        }
        queued.sequence = ++queueSequence_;
        queue_.push_back(std::move(queued));
    }
    // 日志在锁外：Log 自己有队列锁，不在持队列锁时嵌套
    if (droppedOldest)
        LOG_WARNING("主动消息队列已满（" + std::to_string(kMaxQueuedNotices) +
                    " 条），丢弃最旧的一条");
    return true;
}

void OutreachOutbox::flush(std::int64_t now)
{
    // 去重表先清过期条目（表有上限，主题多时不会无界增长）。
    // 放在“队列是否为空”之前：即使这一轮没有要发的消息，过期的冷却记录也会被清掉。
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        pruneCooldownsLocked(now);
    }

    std::deque<QueuedNotice> pending;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        pending.swap(queue_);
    }
    if (pending.empty())
        return;

    // 收件人由组合根翻译成平台无关地址；没有收件人时整批丢弃（语义同“未配置管理员”）
    const std::optional<OutboundTarget> recipient = recipient_ ? recipient_() : std::nullopt;
    if (!recipient.has_value())
    {
        if (!warnedNoRecipient_.exchange(true))
            LOG_INFO("当前没有收件人，主动消息丢弃（本次运行只提示一次）");
        return;
    }

    // 去重与分拣：冷却期内的重复 (来源, 主题) 在这里丢弃。保留的按入队顺序排好，
    // 后面按这个顺序发送与延后，合并批次出现在它最早那条消息的位置上。
    std::vector<QueuedNotice> ordered;
    std::vector<std::size_t> mergeableIndexes;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        std::set<TopicKey> keptThisRound;
        for (auto &queued : pending)
        {
            if (queued.source.cooldownSeconds > 0)
            {
                const TopicKey key{queued.notice.sourceId, queued.topicKey};
                const auto last = lastSentAt_.find(key);
                if (last != lastSentAt_.end() &&
                    now - last->second.lastSentAt < queued.source.cooldownSeconds)
                {
                    LOG_DEBUG("主动消息去重：来源 " + key.first + " 的 topic=" + key.second +
                              " 仍在冷却期内");
                    continue;
                }
                if (!keptThisRound.insert(key).second)
                {
                    LOG_DEBUG("主动消息去重：同一轮重复的来源 " + key.first + " topic=" +
                              key.second);
                    continue;
                }
            }
            ordered.push_back(std::move(queued));
        }
    }

    for (std::size_t index = 0; index < ordered.size(); ++index)
    {
        if (ordered[index].source.voice == OutreachVoice::System && ordered[index].source.mergeable)
            mergeableIndexes.push_back(index);
    }

    // 这一轮因为全局名额用满而没发出去的消息：收集起来，最后按入队序号放回队列最前面
    std::vector<QueuedNotice> deferred;
    // 执行器这一轮收不下的 Persona 消息，同样放回队列
    std::vector<QueuedNotice> unrendered;
    bool mergedHandled = false;

    // 合并批次：所有可合并的 System 消息合成一条，逐条换行，落在最早那条的位置上。
    // 批次里只要有一个来源计入全局上限，就整体占一个名额；都不计入则不占。
    const auto trySendMerged = [&]()
    {
        if (mergedHandled)
            return;
        mergedHandled = true;
        if (mergeableIndexes.empty())
            return;

        bool chargeRateLimit = false;
        for (const std::size_t index : mergeableIndexes)
            chargeRateLimit = chargeRateLimit || ordered[index].source.rateLimited;

        bool allowed = true;
        if (chargeRateLimit)
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            allowed = reserveRateSlotLocked(now);
        }
        if (!allowed)
        {
            for (const std::size_t index : mergeableIndexes)
                deferred.push_back(std::move(ordered[index]));
            return;
        }

        std::string text;
        std::vector<OutreachRecordOrigin> origins;
        origins.reserve(mergeableIndexes.size());
        for (const std::size_t index : mergeableIndexes)
        {
            if (!text.empty())
                text.push_back('\n');
            text += ordered[index].notice.text;
            origins.push_back(OutreachRecordOrigin{ordered[index].notice.sourceId,
                                                   ordered[index].topicKey});
        }
        deliverText(text, OutreachVoice::System, origins, *recipient, now);
        for (const std::size_t index : mergeableIndexes)
            markTopicSent(ordered[index], now);
    };

    // 按入队顺序走：遇到第一条可合并消息就发出整个合并批次（或整批延后），
    // 其余消息各自发送。Persona 先确认名额再渲染（渲染要调模型，不能白花一次调用）。
    for (std::size_t index = 0; index < ordered.size(); ++index)
    {
        QueuedNotice &queued = ordered[index];
        if (queued.source.voice == OutreachVoice::System && queued.source.mergeable)
        {
            // 整个合并批次由 trySendMerged 统一处理（只做一次）
            trySendMerged();
            continue;
        }

        if (queued.source.rateLimited)
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            if (!reserveRateSlotLocked(now))
            {
                deferred.push_back(std::move(queued));
                continue;
            }
        }

        if (queued.source.voice == OutreachVoice::Persona)
        {
            if (!startPersona(queued, *recipient, now))
                unrendered.push_back(std::move(queued));
            continue;
        }

        deliverText(queued.notice.text, OutreachVoice::System,
                    {OutreachRecordOrigin{queued.notice.sourceId, queued.topicKey}},
                    *recipient, now);
        markTopicSent(queued, now);
    }

    if (!deferred.empty())
    {
        bool warn = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            if (!rateLimitWarned_)
            {
                rateLimitWarned_ = true;
                warn = true;
            }
        }
        if (warn)
            LOG_WARNING("主动消息已达到全局每小时上限（" + std::to_string(kMaxRateLimitedPerHour) +
                        " 条），本次 " + std::to_string(deferred.size()) +
                        " 条留到名额空出后再发");
        else
            LOG_DEBUG("主动消息仍有 " + std::to_string(deferred.size()) + " 条在等全局名额");
    }
    if (!unrendered.empty())
        LOG_DEBUG("渲染执行器已满，" + std::to_string(unrendered.size()) + " 条主动消息下一轮再试");
    deferred.insert(deferred.end(), std::make_move_iterator(unrendered.begin()),
                    std::make_move_iterator(unrendered.end()));
    requeueFront(std::move(deferred));
}

bool OutreachOutbox::startPersona(const QueuedNotice &notice, const OutboundTarget &target,
                                  std::int64_t now)
{
    // 交出去之前就开始算冷却：渲染要等模型，这期间同一主题再投进来不能又发一条
    markTopicSent(notice, now);
    if (renderExecutor_([this, notice, target, now] { renderAndDeliver(notice, target, now); }))
        return true;
    undoReservation(notice, now);
    return false;
}

void OutreachOutbox::renderAndDeliver(const QueuedNotice &notice, const OutboundTarget &target,
                                      std::int64_t now)
{
    const std::string text = renderText(notice.notice, notice.topicKey);
    if (text.empty())
    {
        undoReservation(notice, now);
        LOG_WARNING("主动消息渲染失败且无兜底，跳过：source=" + notice.notice.sourceId +
                    "，topic=" + notice.topicKey);
        return;
    }
    deliverText(text, OutreachVoice::Persona,
                {OutreachRecordOrigin{notice.notice.sourceId, notice.topicKey}}, target, now);
}

std::string OutreachOutbox::renderText(const OutreachNotice &notice, const std::string &topicKey) const
{
    std::string text;
    if (renderer_)
    {
        try
        {
            text = renderer_(OutreachRenderRequest{notice.sourceId, topicKey, notice.text});
        }
        catch (...)
        {
            LOG_WARNING("主动消息渲染抛出异常，按失败处理：source=" + notice.sourceId +
                        "，topic=" + topicKey);
        }
    }
    return text.empty() ? notice.fallbackText : text;
}

std::vector<OutreachRecord> OutreachOutbox::recent(std::size_t n) const
{
    std::lock_guard<std::mutex> lock(recordsMutex_);
    const std::size_t take = std::min(n, records_.size());
    std::vector<OutreachRecord> result;
    result.reserve(take);
    const auto first = records_.end() - static_cast<std::ptrdiff_t>(take);
    for (auto it = first; it != records_.end(); ++it)
        result.push_back(*it);
    return result;
}

std::size_t OutreachOutbox::cooldownEntryCount() const
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    return lastSentAt_.size();
}

void OutreachOutbox::onReceipt(DeliveryReceipt receipt)
{
    if (receipt.correlation_id.empty())
        return;

    const OutreachDeliveryStatus incoming = mapReceiptStatus(receipt.status);
    std::lock_guard<std::mutex> lock(recordsMutex_);
    for (auto &record : records_)
    {
        if (record.correlationId != receipt.correlation_id)
            continue;

        // 记录已定案（sent/failed）后，迟到的 unknown 不能把它降级；
        // 未知 correlation_id 静默忽略；不认识的状态字符串按 unknown 处理。
        if (!(isTerminal(record.status) && incoming == OutreachDeliveryStatus::Unknown))
            record.status = incoming;
        if (!receipt.message_id_raw.empty())
            record.messageIdRaw = receipt.message_id_raw;
        return;
    }
}

bool OutreachOutbox::reserveRateSlotLocked(std::int64_t now)
{
    while (!rateSentAt_.empty() && now - rateSentAt_.front() >= kRateWindowSeconds)
        rateSentAt_.pop_front();
    if (rateSentAt_.size() >= kMaxRateLimitedPerHour)
        return false;
    rateSentAt_.push_back(now);
    // 名额重新出现：下一轮再满时重新告警一次
    rateLimitWarned_ = false;
    return true;
}

void OutreachOutbox::undoReservation(const QueuedNotice &notice, std::int64_t now)
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (notice.source.rateLimited)
    {
        const auto slot = std::find(rateSentAt_.begin(), rateSentAt_.end(), now);
        if (slot != rateSentAt_.end())
            rateSentAt_.erase(slot);
    }
    const auto cooldown = lastSentAt_.find(TopicKey{notice.notice.sourceId, notice.topicKey});
    if (cooldown != lastSentAt_.end() && cooldown->second.lastSentAt == now)
        lastSentAt_.erase(cooldown);
}

void OutreachOutbox::pruneCooldownsLocked(std::int64_t now)
{
    for (auto it = lastSentAt_.begin(); it != lastSentAt_.end();)
    {
        if (now - it->second.lastSentAt >= it->second.cooldownSeconds)
            it = lastSentAt_.erase(it);
        else
            ++it;
    }
}

void OutreachOutbox::markTopicSent(const QueuedNotice &notice, std::int64_t now)
{
    if (notice.source.cooldownSeconds <= 0)
        return;

    const TopicKey key{notice.notice.sourceId, notice.topicKey};
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (lastSentAt_.find(key) == lastSentAt_.end() && lastSentAt_.size() >= kMaxCooldownEntries)
    {
        // 表满：淘汰最旧的一条，表大小因此有上限
        auto oldest = lastSentAt_.begin();
        for (auto it = lastSentAt_.begin(); it != lastSentAt_.end(); ++it)
        {
            if (it->second.lastSentAt < oldest->second.lastSentAt)
                oldest = it;
        }
        lastSentAt_.erase(oldest);
    }
    lastSentAt_[key] = CooldownEntry{now, notice.source.cooldownSeconds};
}

void OutreachOutbox::requeueFront(std::vector<QueuedNotice> deferred)
{
    if (deferred.empty())
        return;

    // 按入队序号排序：合并批次与单条消息在 deferred 里的收集顺序是发送顺序，
    // 不是投递顺序；放回队列时恢复成投递顺序。
    std::stable_sort(deferred.begin(), deferred.end(),
                     [](const QueuedNotice &left, const QueuedNotice &right)
                     { return left.sequence < right.sequence; });

    std::size_t dropped = 0;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        // 倒着 push_front 才能保持排序后的顺序
        for (auto it = deferred.rbegin(); it != deferred.rend(); ++it)
            queue_.push_front(std::move(*it));
        while (queue_.size() > kMaxQueuedNotices)
        {
            queue_.pop_front();
            ++dropped;
        }
    }
    if (dropped > 0)
        LOG_WARNING("主动消息队列已满（" + std::to_string(kMaxQueuedNotices) +
                    " 条），丢弃 " + std::to_string(dropped) + " 条最旧的");
}

std::string OutreachOutbox::correlationIdFor(std::uint64_t sequence) const
{
    return "outreach-" + std::to_string(startedAtSeconds_) + "-" + std::to_string(sequence);
}

void OutreachOutbox::deliverText(const std::string &text, OutreachVoice voice,
                                 const std::vector<OutreachRecordOrigin> &origins,
                                 const OutboundTarget &target, std::int64_t now)
{
    std::string correlationId;
    {
        std::lock_guard<std::mutex> lock(recordsMutex_);
        OutreachRecord record;
        record.sequence = ++nextSequence_;
        record.correlationId = correlationIdFor(record.sequence);
        record.voice = voice;
        record.text = text;
        record.sentAt = now;
        record.status = OutreachDeliveryStatus::Pending;
        record.origins = origins;
        correlationId = record.correlationId;
        records_.push_back(std::move(record));
        while (records_.size() > kMaxRecords)
            records_.pop_front();
    }

    // 发了什么要能事后核对（例如判断一条提醒是不是误报）：日志文件只记 WARNING 及以上，
    // 所以用 WARNING。这里只是交给了发送通道，送没送到看回执（record.status）。
    // 正文只在所有出处都声明 logText 时才写；按行分开写，合并消息不会因为
    // 单行长度上限被截掉后半段
    std::string from;
    bool logText = !origins.empty();
    for (const OutreachRecordOrigin &origin : origins)
    {
        from += (from.empty() ? "" : "、") + origin.sourceId + "/" + origin.topic;
        const std::optional<OutreachSource> source = registry_.find(origin.sourceId);
        logText = logText && source.has_value() && source->logText;
    }
    LOG_WARNING("主动消息已交给发送通道（" + correlationId + "，来源 " + from + "）" +
                (logText ? "，正文如下" : "，正文不记录"));
    if (logText)
    {
        std::size_t begin = 0;
        while (begin <= text.size())
        {
            const std::size_t end = text.find('\n', begin);
            const std::string line =
                text.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
            if (!line.empty())
                LOG_WARNING("主动消息正文（" + correlationId + "）：" + line);
            if (end == std::string::npos)
                break;
            begin = end + 1;
        }
    }

    OutboundDelivery delivery;
    delivery.target = target;
    delivery.message = TextMessage{text};
    delivery.correlation_id = correlationId;
    sender_.deliver(std::move(delivery));
}
