#ifndef REMINDER_COURIER_H
#define REMINDER_COURIER_H

#include "../Port/MessageSenderPort.h"
#include "../utils/KeyedTaskScheduler.h"
#include "ReminderService.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

/*
 * 把到期的提醒送出去：定时线程只管取出来交给执行器，用她的口吻写成一句话（要等模型）和投递都在执行器上。
 *
 * - 执行器有几个空位就取几条，取不下的留在提醒队列里，下一轮再取：不算送过一次，也不打乱先后。
 * - 同一个人的提醒按到期的先后一条条送，不同的人互不等待。
 * - 取出来就是“发送中”（见 ReminderService）。写不出来时直发原文；途中出异常走 reportFailure 重试；
 *   程序要退出时什么都不发，留在“发送中”，下次启动补发。
 */
class ReminderCourier
{
public:
    // 用她的口吻写给 userId 的一句话；写不出来或超时返回空串
    using Renderer = std::function<std::string(std::uint64_t userId, const std::string &prompt)>;

    ReminderCourier(ReminderService &reminders, KeyedTaskScheduler &workers, MessageSenderPort &sender,
                    Renderer render, const std::atomic<bool> &running);

    // 定时线程每轮调用，不等模型
    void dispatchDue(std::int64_t now);

private:
    // 在执行器上跑
    void deliver(const DueEvent &due);
    void renderAndSend(const DueEvent &due);

    ReminderService &reminders;
    KeyedTaskScheduler &workers;
    MessageSenderPort &sender;
    const Renderer render;
    const std::atomic<bool> &running;
};

#endif // REMINDER_COURIER_H
