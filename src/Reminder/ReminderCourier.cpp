#include "ReminderCourier.h"

#include "../Log/Log.h"
#include "../utils/StepGuard.h"

#include <optional>
#include <utility>

namespace
{
std::string promptFor(const DueEvent &due)
{
    std::string prompt = "现在是" + formatLocal(nowSeconds()) + "。你之前收到用户的委托：" + due.content +
                         "。请把这个提醒转达给用户，简短自然。";
    if (due.late)
        prompt += "该提醒已错过原定触发时间（" + formatLocal(due.scheduled_at) +
                  "），请向用户说明这一点并致歉。";
    return prompt;
}
}

ReminderCourier::ReminderCourier(ReminderService &reminders, KeyedTaskScheduler &workers,
                                 MessageSenderPort &sender, Renderer render,
                                 const std::atomic<bool> &running)
    : reminders(reminders), workers(workers), sender(sender), render(std::move(render)), running(running)
{
}

void ReminderCourier::dispatchDue(std::int64_t now)
{
    for (const DueEvent &due : reminders.popDue(now, workers.freeSlots()))
    {
        LOG_INFO("提醒到期：id=" + std::to_string(due.id) + "，user_id=" + std::to_string(due.user_id));
        const TaskSubmitResult result = workers.submit(due.user_id, [this, due] { deliver(due); });
        // 空位数过了还是满：别处同时也在提交。Stopping 则留在“发送中”，下次启动补发
        if (result == TaskSubmitResult::Full)
            reminders.reportFailure(due);
    }
}

void ReminderCourier::deliver(const DueEvent &due)
{
    // 途中出了异常就不会有回执，这里替它说明没送到，稍后重试
    StepGuard guard("提醒执行器");
    if (!guard.run("送达提醒 id=" + std::to_string(due.id), [&] { renderAndSend(due); }))
        reminders.reportFailure(due);
}

void ReminderCourier::renderAndSend(const DueEvent &due)
{
    std::string text = render(due.user_id, promptFor(due));
    // 退出时请求被取消，返回的也是空串，不能当成“写不出来”去发原文：下次启动还会补发一遍
    if (!running.load())
        return;
    if (text.empty())
    {
        LOG_WARNING("提醒渲染失败，兜底直发原文：id=" + std::to_string(due.id));
        text = "提醒（原定 " + formatLocal(due.scheduled_at) + "）：" + due.content;
    }
    sender.deliver(OutboundDelivery{DirectMessageTarget{std::to_string(due.user_id)}, TextMessage{text},
                                    std::nullopt, due.correlation_id});
}
