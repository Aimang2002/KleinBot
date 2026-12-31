#include "InboundHandler.h"
#include "Message.h"
#include "../Application/EventRouter.h"
#include "../Log/Log.h"
#include "../utils/StepGuard.h"

#include <utility>

namespace
{
// StepGuard 不能几条线程共用；每批建一份又等于不限频，库坏了时群里每句话都会记一条
StepGuard &guardOfThisThread()
{
    thread_local StepGuard guard("消息执行器");
    return guard;
}
} // namespace

InboundHandler::InboundHandler(Message &message, const EventRouter &eventRouter, Observers observers,
                               const Live<ChatOptions> &chat)
    : message(message), eventRouter(eventRouter), observers(std::move(observers)), chat(chat)
{
}

void InboundHandler::handle(const Burst &burst) const
{
    // 长度上限在任务开头从活值取一次（ADR-023），重载后下一批消息即用新值
    const std::size_t maxMessageTokens = chat.get()->maxMessageTokens;
    StepGuard &guard = guardOfThisThread();
    for (std::size_t index = 0; index < burst.messages.size(); ++index)
        guard.run("处理一条消息", [&] {
            handleOne(burst.messages[index], maxMessageTokens, burstFollowUpNote(burst.messages, index), guard);
        });
}

void InboundHandler::handleOne(const InboundMessage &data, std::size_t maxMessageTokens,
                               const std::string &burstNote, StepGuard &guard) const
{
    // notice/request 事件：不过消息过滤，按 key 路由给已注册 handler（v2.4.1 T6 起有订阅者）
    if (data.post_type != "message")
    {
        eventRouter.dispatch(data);
        return;
    }

    // UTF-8 下 1 汉字 ≈ 3 字节；OpenAI 分词器以汉字数计 token，这里按 3 倍粗略放宽上限
    if (data.payload_size_bytes > (maxMessageTokens * 3))
    {
        if (data.message_type == "group" && !message.messageFilter(data))
        {
            LOG_INFO("群消息且非AT消息触发的错误警告，该消息将会不会被处理和发送...");
            return;
        }
        message.sendError(data, "系统提示：消息长度超过最大限度，请减少单次发送的字符数量...");
        return;
    }

    // 群内容入库（T7b）：白名单群的 @ 与非 @ 消息都是群内容（超长的刷屏
    // 分支已在上文 return，不计入库）；服务内部有开关/白名单/群聊三重门控。
    // 例外：会被当作 #命令 处理的消息不是群聊内容，不入库也不喂话题会话
    // （否则 "@她 #坏" 会被会话当成点名而多回一句，2026-10-28）
    // 过滤只做一次：群聊开关是活值，同一条消息的入库判断与回应判断用同一个结果
    const bool accepted = message.messageFilter(data);
    const bool command = accepted && message.isCommand(data);
    if (!command)
        guard.run("群内容入库", [&] { observers.groupContent(data); });

    if (!accepted)
    {
        // 非 @ 群消息等过滤失败路径：观察通道只看不说（T7，白名单外/关闭时内部 no-op）
        guard.run("观察通道计数", [&] { observers.unanswered(data); });
        return;
    }

    // 归她回应的消息同样进观察通道，话题热度两种都算
    guard.run("观察归她回应的消息", [&] { observers.interaction(data); });
    message.handleMessage(data, burstNote);
}
