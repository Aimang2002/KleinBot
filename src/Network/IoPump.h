#ifndef IO_PUMP_H
#define IO_PUMP_H

#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/system/system_error.hpp>

#include <atomic>
#include <chrono>

// 传输线程自己推进 io_context 的几个小工具：发起异步操作，然后边等边看停止信号。
// 用异步而不用同步，是因为同步的连接与握手既没有时限，也听不到停止信号。

// 推进 ioContext，直到 completed 变为 true、收到停止信号或过了 deadline；返回 completed
inline bool pumpUntil(
    boost::asio::io_context &ioContext,
    const bool &completed,
    const std::atomic<bool> &running,
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max())
{
    constexpr std::chrono::milliseconds kStopCheckInterval{50};
    while (!completed && running.load() && std::chrono::steady_clock::now() < deadline)
    {
        ioContext.run_one_for(kStopCheckInterval);
        ioContext.restart();
    }
    return completed;
}

// 放弃 socket（或监听器）上还没完成的操作，并把它们的回调跑完；之后 ioContext 可以接着用。
// 必须先 close 再 run：close 才会取消挂起的操作，反过来会一直等下去
template <typename Socket>
void closeAndDrain(boost::asio::io_context &ioContext, Socket &socket)
{
    boost::system::error_code ignoredError;
    socket.close(ignoredError);
    ioContext.restart();
    ioContext.run();
    ioContext.restart();
}

// 发起一个异步操作并等它做完：start 收到回调，拿它去发起操作。
// 出错时抛对应的错误，收到停止信号时抛 operation_aborted。
// 抛出之后不能再推进 ioContext：没执行的回调还引用着这里的局部变量（销毁它是安全的）
template <typename Start>
void runToCompletion(
    boost::asio::io_context &ioContext, const std::atomic<bool> &running, Start start)
{
    boost::system::error_code error;
    bool completed = false;
    start([&](boost::system::error_code result) {
        error = result;
        completed = true;
    });
    if (!pumpUntil(ioContext, completed, running))
    {
        error = boost::asio::error::operation_aborted;
    }
    if (error)
    {
        throw boost::system::system_error(error);
    }
}

#endif // IO_PUMP_H
