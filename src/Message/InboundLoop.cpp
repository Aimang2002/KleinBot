#include "InboundLoop.h"
#include "InboundHandler.h"
#include "Message.h"
#include "../Log/Log.h"
#include "../MessageQueue/InboundMessageQueue.h"

#include <atomic>
#include <memory>
#include <optional>
#include <utility>

InboundLoop::InboundLoop(InboundMessageQueue &queue, Message &message, const InboundHandler &handler,
                         Submit submit, InboundCoalescer::Clock clock)
    : queue(queue), message(message), handler(handler), submit(std::move(submit)), coalescer(std::move(clock))
{
}

bool InboundLoop::runOnce()
{
    std::optional<InboundMessage> received;
    std::vector<Burst> released;
    bool ok = guard.run("取入站消息", [&] { received = queue.tryPop(); });
    if (received)
    {
        ok = guard.run("收进连发桶",
                       [&] { released = coalescer.offer(std::move(*received), coalescer.nowMs()); }) && ok;
        ok = submitAll(std::move(released)) && ok;
        released.clear();
    }
    ok = guard.run("放行连发桶", [&] { released = coalescer.flushDue(coalescer.nowMs()); }) && ok;
    ok = submitAll(std::move(released)) && ok;
    return received.has_value() && ok;
}

bool InboundLoop::submitAll(std::vector<Burst> bursts)
{
    bool ok = true;
    for (Burst &burst : bursts)
        ok = guard.run("提交一批消息", [&] { submitOne(std::move(burst)); }) && ok;
    return ok;
}

void InboundLoop::submitOne(Burst burst)
{
    struct Task
    {
        Burst burst;
        std::atomic<bool> taken{false};
    };
    const auto task = std::make_shared<Task>();
    task->burst = std::move(burst);

    TaskSubmitResult result = TaskSubmitResult::Accepted;
    try
    {
        result = submit(task->burst.user_id, [&handler = handler, task] {
            if (!task->taken.exchange(true))
                handler.handle(task->burst);
        });
    }
    catch (...)
    {
        // 执行器抛异常时这一批可能已经排进去了（先排队、后起新线程）：先占到的算数，不会又处理又回繁忙
        if (!task->taken.exchange(true))
            replyBusy(task->burst);
        throw;
    }
    if (result == TaskSubmitResult::Full)
    {
        LOG_WARNING("消息执行队列已满，拒绝新的入站消息");
        replyBusy(task->burst);
    }
}

void InboundLoop::replyBusy(const Burst &burst)
{
    for (const InboundMessage &rejected : burst.messages)
        guard.run("回系统繁忙", [&] {
            if (message.messageFilter(rejected))
                message.sendError(rejected, "系统繁忙，请稍后重试。");
        });
}

std::size_t InboundLoop::discardPending()
{
    std::size_t dropped = 0;
    for (const Burst &burst : coalescer.flushAll())
        dropped += burst.messages.size();
    return dropped;
}
