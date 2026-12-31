#ifndef INBOUND_HANDLER_H
#define INBOUND_HANDLER_H

#include "../Application/InboundCoalescer.h"
#include "../Port/InboundMessage.h"
#include "../UserSession/ChatOptions.h"
#include "../utils/Live.h"

#include <cstddef>
#include <functional>
#include <string>

class EventRouter;
class Message;
class StepGuard;

/*
 * 一批入站消息在执行器里怎么处理：事件交给路由；消息先过长度与过滤，给只看不说的几处看一眼，
 * 该回应的交给 Message。
 *
 * 一条消息、一处观察各是一步，出异常只跳过那一步：观察出错不耽误回应，一条出错不耽误同一批后面的。
 * 执行器的几条线程同时用同一个对象，它自己不存任何会变的东西。
 */
class InboundHandler
{
public:
    // 只看不说的几处，由组合根接线
    struct Observers
    {
        std::function<void(const InboundMessage &)> groupContent; // 群内容入库，也喂给话题会话
        std::function<void(const InboundMessage &)> unanswered;   // 不归她回应的消息
        std::function<void(const InboundMessage &)> interaction;  // 归她回应的消息
    };

    InboundHandler(Message &message, const EventRouter &eventRouter, Observers observers,
                   const Live<ChatOptions> &chat);

    // 逐条处理、逐条回应，不抛异常
    void handle(const Burst &burst) const;

private:
    void handleOne(const InboundMessage &data, std::size_t maxMessageTokens, const std::string &burstNote,
                   StepGuard &guard) const;

    Message &message;
    const EventRouter &eventRouter;
    const Observers observers;
    const Live<ChatOptions> &chat;
};

#endif // INBOUND_HANDLER_H
