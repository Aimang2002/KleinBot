#include "ReminderService.h"
#include "../Log/Log.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace
{
constexpr const char *kNoRepeat = "none";

DueEvent eventFrom(const ReminderRecord &record)
{
    DueEvent event;
    event.id = record.id;
    event.user_id = record.user_id;
    event.content = record.content;
    // 有一次还没送到时，说的是那一次原定的时间，不是重试或下一次的时间
    event.scheduled_at = record.occurrence_at != 0 ? record.occurrence_at : record.trigger_at;
    event.repeat_rule = record.repeat_rule;
    event.attempts = record.attempts;
    return event;
}

// 每次尝试各不相同：上一次尝试迟到的回执不会算到这一次头上
std::string correlationIdFor(const DueEvent &event)
{
    return "reminder-" + std::to_string(event.id) + "-" + std::to_string(event.scheduled_at) + "-" +
           std::to_string(event.attempts);
}
}

ReminderService::ReminderService(ReminderStore &store) : store(store)
{
    const int64_t now = nowSeconds();
    int64_t recovered = 0;
    int64_t dropped = 0;
    std::optional<std::vector<ReminderRecord>> pending = store.loadPending();
    std::optional<std::vector<ReminderRecord>> unsettled = store.loadSending();
    if (!pending || !unsettled)
        LOG_ERROR("之前设的提醒没全读出来，没读出来的这次运行不会响；库里的不动，库好了重启再补");
    std::vector<ReminderRecord> records;
    if (pending)
        records = std::move(*pending);
    // 退出时还停在“发送中”的没有等到送达结果，和漏触发的一样补发
    if (unsettled)
        records.insert(records.end(), unsettled->begin(), unsettled->end());
    for (const ReminderRecord &record : records)
    {
        DueEvent event = eventFrom(record);
        const bool repeats = record.repeat_rule != kNoRepeat;
        // 重复提醒上一次没送到，停机期间又错过了新的一次：只补新的这一次
        if (repeats && record.state == reminder_state::kSending && record.trigger_at <= now)
        {
            event.scheduled_at = record.trigger_at;
            event.attempts = 0;
        }
        if (event.scheduled_at > now)
        {
            enqueue(event.scheduled_at, event);
            continue;
        }
        // 漏触发：重启期间错过的事件
        if (now - event.scheduled_at <= kLateWindowSeconds)
        {
            // 立即补发并标注迟到。重复提醒在 popDue 触发时自然滚动到下一次，这里不滚动，
            // 避免"构造滚动 + 触发滚动"造成同一次提醒重复入队
            event.late = true;
            enqueue(event.scheduled_at, event);
            ++recovered;
        }
        else if (repeats)
        {
            // 超过补发窗口：不补发错过的这一轮，直接滚动到下一次
            event.scheduled_at = nextOccurrenceAfter(event.scheduled_at, record.repeat_rule, now);
            event.attempts = 0;
            store.updateTrigger(record.id, event.scheduled_at);
            enqueue(event.scheduled_at, event);
        }
        else
        {
            store.deleteById(record.id);
            ++dropped;
            LOG_WARNING("丢弃超过补发窗口的漏触发提醒：id=" +
                        std::to_string(record.id) + "，原定时间 " +
                        formatLocal(event.scheduled_at));
        }
    }
    if (recovered > 0 || dropped > 0)
        LOG_INFO("提醒队列重建完成：补发 " + std::to_string(recovered) + " 条，丢弃 " +
                 std::to_string(dropped) + " 条");
}

void ReminderService::enqueue(int64_t fireAt, const DueEvent &event)
{
    queue[fireAt].push_back(event);
}

void ReminderService::removeFromQueue(int64_t id)
{
    for (auto bucket = queue.begin(); bucket != queue.end();)
    {
        auto &events = bucket->second;
        events.erase(std::remove_if(events.begin(), events.end(),
                                    [id](const DueEvent &event) { return event.id == id; }),
                     events.end());
        bucket = events.empty() ? queue.erase(bucket) : std::next(bucket);
    }
}

int64_t ReminderService::add(uint64_t user_id, const std::string &content,
                             int64_t trigger_at, const std::string &repeat_rule, const std::string &origin)
{
    if (content.empty() ||
        (repeat_rule != kNoRepeat && repeat_rule != "daily" && repeat_rule != "weekly"))
        return 0;
    const int64_t id = store.insert(user_id, content, trigger_at, repeat_rule, origin);
    if (id == 0)
        return 0;
    DueEvent event;
    event.id = id;
    event.user_id = user_id;
    event.content = content;
    event.scheduled_at = trigger_at;
    event.repeat_rule = repeat_rule;
    event.late = false;
    std::lock_guard<std::mutex> lock(queueMutex);
    enqueue(trigger_at, event);
    return id;
}

std::optional<std::vector<ReminderRecord>> ReminderService::list(uint64_t user_id)
{
    return store.listForUser(user_id);
}

ReminderService::CancelResult ReminderService::cancel(uint64_t user_id, int64_t id)
{
    if (id <= 0)
        return CancelResult::NotFound;
    // 校验归属、出队、删行都在锁内，和触发、回执互不穿插
    std::lock_guard<std::mutex> lock(queueMutex);
    const auto visible = store.listForUser(user_id);
    if (!visible)
        return CancelResult::Failed;
    const bool owned = std::any_of(visible->begin(), visible->end(),
                                   [id](const ReminderRecord &record) { return record.id == id; });
    if (!owned)
        return CancelResult::NotFound;
    // 先删库再出队：没删成就什么都不动，不能说已经取消了
    if (!store.deleteById(id))
        return CancelResult::Failed;
    removeFromQueue(id);
    // 重复提醒正在送的那一次收不回来，但之后没送到也不再重试
    sending.erase(id);
    return CancelResult::Cancelled;
}

std::vector<DueEvent> ReminderService::popDue(int64_t now, std::size_t limit)
{
    std::vector<DueEvent> due;
    std::lock_guard<std::mutex> lock(queueMutex);
    while (due.size() < limit && !queue.empty() && queue.begin()->first <= now)
    {
        const auto bucket = queue.begin();
        DueEvent event = std::move(bucket->second.front());
        bucket->second.erase(bucket->second.begin());
        if (bucket->second.empty())
            queue.erase(bucket);

        ++event.attempts;
        event.correlation_id = correlationIdFor(event);
        const bool repeats = event.repeat_rule != kNoRepeat;
        const int64_t nextTrigger =
            repeats ? nextOccurrenceAfter(event.scheduled_at, event.repeat_rule, now)
                    : event.scheduled_at;
        // 只标“发送中”、不删：送达结果回来之前进程退出，下次启动还能补发
        store.markSending(event.id, event.scheduled_at, event.attempts, nextTrigger);
        sending[event.id] = event;
        due.push_back(event);
        if (repeats)
        {
            DueEvent next = event;
            next.scheduled_at = nextTrigger;
            next.late = false;
            next.attempts = 0;
            next.correlation_id.clear();
            enqueue(nextTrigger, next);
        }
    }
    return due;
}

void ReminderService::reportFailure(const DueEvent &event)
{
    settle(event.correlation_id, "failed");
}

void ReminderService::onReceipt(DeliveryReceipt receipt)
{
    settle(receipt.correlation_id, receipt.status);
}

void ReminderService::settle(const std::string &correlationId, const std::string &status)
{
    std::lock_guard<std::mutex> lock(queueMutex);
    const auto found = std::find_if(sending.begin(), sending.end(), [&correlationId](const auto &entry)
                                    { return entry.second.correlation_id == correlationId; });
    if (found == sending.end())
        return; // 别人的投递，或者这条提醒已经取消、已经有了结果
    const DueEvent event = found->second;
    sending.erase(found);
    const bool repeats = event.repeat_rule != kNoRepeat;
    const std::string label = "id=" + std::to_string(event.id) + "，第 " +
                              std::to_string(event.attempts) + " 次";

    if (status == "failed" && event.attempts < kMaxAttempts)
    {
        const int64_t retryAt = nowSeconds() + kRetryDelaySeconds;
        LOG_WARNING("提醒没有送达，稍后重试：" + label);
        store.scheduleRetry(event.id, retryAt);
        // 重复提醒的下一次已经在队里；重试送出时会重新排，这里先拿掉，免得排两份
        removeFromQueue(event.id);
        enqueue(retryAt, event);
        return;
    }
    if (status == "failed")
    {
        LOG_ERROR("提醒多次没有送达，不再自动发送：" + label);
        if (!repeats)
        {
            store.markFailed(event.id);
            return;
        }
        // 重复提醒只放弃这一次，之后的照常
    }
    else if (status != "sent")
    {
        // 超时、断连时可能已经送到：重复提醒比偶尔漏一次更烦人，所以不重发
        LOG_WARNING("提醒的送达结果不确定，按已送达处理：" + label);
    }

    if (repeats)
        store.finishOccurrence(event.id);
    else
        store.deleteById(event.id);
}
