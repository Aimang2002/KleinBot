#include "OutreachOutbox.h"

#include "../Log/Log.h"
#include "../Log/LogText.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <exception>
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

// 正在处理的异常的原因，写日志用
std::string currentReason()
{
    try
    {
        throw;
    }
    catch (const std::exception &error)
    {
        return log_text::reasonOf(error);
    }
    catch (...)
    {
        return "未知异常";
    }
}

// 把计入每小时上限的几条从 message 里拿出来，两边都保持原来的先后
template <typename Notice>
std::vector<Notice> takeRateLimited(std::vector<Notice> &message)
{
    const auto firstLimited = std::stable_partition(message.begin(), message.end(), [](const Notice &part)
                                                    { return !part.source.rateLimited; });
    std::vector<Notice> limited(std::make_move_iterator(firstLimited), std::make_move_iterator(message.end()));
    message.erase(firstLimited, message.end());
    return limited;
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
    // 放在“队列是否为空”之前：即使这一轮没有要发的消息，过期的冷却记录也会被清掉
    pruneCooldowns(now);

    std::deque<QueuedNotice> pending = takeQueue();
    if (pending.empty())
        return;

    const std::optional<OutboundTarget> recipient = currentRecipient();
    if (!recipient.has_value())
        return;

    Unsent unsent;
    for (OutgoingMessage &message : groupIntoMessages(dropRepeats(std::move(pending), now)))
    {
        // 合成一条的只占一个名额。Persona 也先占名额再渲染：渲染要调模型，不能白花一次调用
        const bool rateLimited = std::any_of(message.begin(), message.end(), [](const QueuedNotice &part)
                                             { return part.source.rateLimited; });
        const bool hasRateSlot = rateLimited && reserveRateSlot(now);
        if (rateLimited && !hasRateSlot)
        {
            // 只有计入上限的要等；和它们合在一起的其余几条先发，紧急的不该被普通的拖住
            OutgoingMessage waiting = takeRateLimited(message);
            unsent.noRateSlot += waiting.size();
            std::move(waiting.begin(), waiting.end(), std::back_inserter(unsent.notices));
            if (message.empty())
                continue;
        }
        if (send(message, *recipient, now, hasRateSlot) != SendOutcome::RendererFull)
            continue;
        unsent.rendererFull += message.size();
        std::move(message.begin(), message.end(), std::back_inserter(unsent.notices));
    }
    logUnsent(unsent);
    requeueFront(std::move(unsent.notices));
}

std::deque<OutreachOutbox::QueuedNotice> OutreachOutbox::takeQueue()
{
    std::deque<QueuedNotice> pending;
    std::lock_guard<std::mutex> lock(queueMutex_);
    pending.swap(queue_);
    return pending;
}

std::optional<OutboundTarget> OutreachOutbox::currentRecipient()
{
    const std::optional<OutboundTarget> recipient = recipient_ ? recipient_() : std::nullopt;
    if (!recipient.has_value() && !warnedNoRecipient_.exchange(true))
        LOG_INFO("当前没有收件人，主动消息丢弃（本次运行只提示一次）");
    return recipient;
}

std::vector<OutreachOutbox::QueuedNotice> OutreachOutbox::dropRepeats(std::deque<QueuedNotice> pending,
                                                                      std::int64_t now) const
{
    std::vector<QueuedNotice> kept;
    std::set<TopicKey> keptTopics;
    std::lock_guard<std::mutex> lock(stateMutex_);
    for (QueuedNotice &queued : pending)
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
            if (!keptTopics.insert(key).second)
            {
                LOG_DEBUG("主动消息去重：同一轮重复的来源 " + key.first + " topic=" + key.second);
                continue;
            }
        }
        kept.push_back(std::move(queued));
    }
    return kept;
}

std::vector<OutreachOutbox::OutgoingMessage> OutreachOutbox::groupIntoMessages(
    std::vector<QueuedNotice> notices)
{
    std::vector<OutgoingMessage> messages;
    std::optional<std::size_t> merged; // 合并的那一条在 messages 里的位置
    for (QueuedNotice &queued : notices)
    {
        const bool mergeable = queued.source.voice == OutreachVoice::System && queued.source.mergeable;
        if (mergeable && merged.has_value())
        {
            messages[*merged].push_back(std::move(queued));
            continue;
        }
        if (mergeable)
            merged = messages.size();
        messages.emplace_back().push_back(std::move(queued));
    }
    return messages;
}

OutreachOutbox::SendOutcome OutreachOutbox::send(const OutgoingMessage &message,
                                                 const OutboundTarget &target, std::int64_t now,
                                                 bool hasRateSlot)
{
    // Persona 不合并，只有一条
    if (message.front().source.voice == OutreachVoice::Persona)
        return startPersona(message.front(), target, now);

    const SendOutcome outcome = sendSystem(message, target, now);
    if (outcome == SendOutcome::Failed && hasRateSlot)
        releaseRateSlot(now);
    return outcome;
}

OutreachOutbox::SendOutcome OutreachOutbox::sendSystem(const OutgoingMessage &message,
                                                       const OutboundTarget &target, std::int64_t now)
{
    std::string text;
    std::vector<OutreachRecordOrigin> origins;
    origins.reserve(message.size());
    for (const QueuedNotice &part : message)
    {
        if (!text.empty())
            text.push_back('\n');
        text += part.notice.text;
        origins.push_back(OutreachRecordOrigin{part.notice.sourceId, part.topicKey});
    }
    if (!deliverText(text, OutreachVoice::System, origins, target, now))
        return SendOutcome::Failed;
    for (const QueuedNotice &part : message)
        markTopicSent(part, now);
    return SendOutcome::HandedOver;
}

void OutreachOutbox::logUnsent(const Unsent &unsent)
{
    if (unsent.noRateSlot > 0)
    {
        bool alreadyWarned = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            alreadyWarned = std::exchange(rateLimitWarned_, true);
        }
        if (!alreadyWarned)
            LOG_WARNING("主动消息已达到全局每小时上限（" + std::to_string(kMaxRateLimitedPerHour) +
                        " 条），本次 " + std::to_string(unsent.noRateSlot) +
                        " 条留到名额空出后再发");
        else
            LOG_DEBUG("主动消息仍有 " + std::to_string(unsent.noRateSlot) + " 条在等全局名额");
    }
    if (unsent.rendererFull > 0)
        LOG_DEBUG("渲染执行器已满，" + std::to_string(unsent.rendererFull) +
                  " 条主动消息下一轮再试");
}

OutreachOutbox::SendOutcome OutreachOutbox::startPersona(const QueuedNotice &notice,
                                                         const OutboundTarget &target, std::int64_t now)
{
    // 交出去之前就开始算冷却：渲染要等模型，这期间同一主题再投进来不能又发一条
    markTopicSent(notice, now);
    SendOutcome outcome = SendOutcome::RendererFull;
    try
    {
        if (renderExecutor_([this, notice, target, now] { renderAndDeliver(notice, target, now); }))
            return SendOutcome::HandedOver;
    }
    catch (...)
    {
        outcome = SendOutcome::Failed;
        LOG_WARNING("主动消息没发成：渲染执行器抛出异常，source=" + notice.notice.sourceId + "，topic=" +
                    notice.topicKey + "，原因：" + currentReason());
    }
    undoReservation(notice, now);
    return outcome;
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
    if (!deliverText(text, OutreachVoice::Persona,
                     {OutreachRecordOrigin{notice.notice.sourceId, notice.topicKey}}, target, now))
        undoReservation(notice, now);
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

bool OutreachOutbox::reserveRateSlot(std::int64_t now)
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    while (!rateSentAt_.empty() && now - rateSentAt_.front() >= kRateWindowSeconds)
        rateSentAt_.pop_front();
    if (rateSentAt_.size() >= kMaxRateLimitedPerHour)
        return false;
    rateSentAt_.push_back(now);
    // 名额重新出现：下一轮再满时重新告警一次
    rateLimitWarned_ = false;
    return true;
}

void OutreachOutbox::releaseRateSlot(std::int64_t now)
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    const auto slot = std::find(rateSentAt_.begin(), rateSentAt_.end(), now);
    if (slot != rateSentAt_.end())
        rateSentAt_.erase(slot);
}

void OutreachOutbox::undoReservation(const QueuedNotice &notice, std::int64_t now)
{
    if (notice.source.rateLimited)
        releaseRateSlot(now);
    std::lock_guard<std::mutex> lock(stateMutex_);
    const auto cooldown = lastSentAt_.find(TopicKey{notice.notice.sourceId, notice.topicKey});
    if (cooldown != lastSentAt_.end() && cooldown->second.lastSentAt == now)
        lastSentAt_.erase(cooldown);
}

void OutreachOutbox::pruneCooldowns(std::int64_t now)
{
    std::lock_guard<std::mutex> lock(stateMutex_);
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

    // 按入队序号排序：deferred 里是发送顺序（合并批次挨在一起），不是投递顺序；
    // 放回队列时恢复成投递顺序。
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

void OutreachOutbox::markFailed(const std::string &correlationId)
{
    std::lock_guard<std::mutex> lock(recordsMutex_);
    for (OutreachRecord &record : records_)
        if (record.correlationId == correlationId)
            record.status = OutreachDeliveryStatus::Failed;
}

bool OutreachOutbox::deliverText(const std::string &text, OutreachVoice voice,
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
    try
    {
        sender_.deliver(std::move(delivery));
        return true;
    }
    catch (...)
    {
        LOG_WARNING("主动消息没发成：发送通道抛出异常（" + correlationId + "，来源 " + from + "），原因：" +
                    currentReason());
    }
    markFailed(correlationId);
    return false;
}
