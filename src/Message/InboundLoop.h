#ifndef INBOUND_LOOP_H
#define INBOUND_LOOP_H

#include "../Application/InboundCoalescer.h"
#include "../utils/KeyedTaskScheduler.h"
#include "../utils/StepGuard.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

class InboundHandler;
class InboundMessageQueue;
class Message;

/*
 * 主循环的一圈：取一条入站消息、过连发合并（R2.2）、把放行的各批交给执行器。
 *
 * 每一步各包一层 StepGuard：出异常只跳过这一步，不穿出主循环（穿出去整个进程就退出了）。
 * 只由主线程调用。
 */
class InboundLoop
{
public:
    // 交给执行器排队；lane 相同的按顺序一个个来
    using Submit = std::function<TaskSubmitResult(std::uint64_t lane, std::function<void()> task)>;

    // handler 会被交出去的任务引用，须活到执行器停下
    InboundLoop(InboundMessageQueue &queue, Message &message, const InboundHandler &handler, Submit submit,
                InboundCoalescer::Clock clock = {});

    // 跑一圈。返回假 = 没有新消息，或有一步出了异常：调用方睡一会儿再来，免得一直出错时空转
    bool runOnce();

    // 退出时尚在连发桶里的消息不再提交，返回丢掉几条
    std::size_t discardPending();

private:
    bool submitAll(std::vector<Burst> bursts);
    // 一批一个任务
    void submitOne(Burst burst);
    void replyBusy(const Burst &burst);

    InboundMessageQueue &queue;
    Message &message;
    const InboundHandler &handler;
    const Submit submit;
    InboundCoalescer coalescer;
    StepGuard guard{"主循环"};
};

#endif // INBOUND_LOOP_H
