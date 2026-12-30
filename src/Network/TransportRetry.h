#ifndef TRANSPORT_RETRY_H
#define TRANSPORT_RETRY_H

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>

// 三种传输共用的“失败了等一会儿再试”

// 等 duration，收到停止信号立即返回
void waitBeforeRetry(const std::atomic<bool> &running, std::chrono::milliseconds duration);

// 反复重试时的日志：同一原因第一次记清楚，之后每 kRepeatInterval 记一次；恢复时记一条。
// 连上又断的反复不重新记，稳定了 kStableAfter 之后再断才从头记；它要比判活时限（90 秒）长，
// 否则每次都撑到判活才断的对端会一直刷日志。只在一个线程里用
class RetryLog
{
public:
    using Clock = std::chrono::steady_clock;
    enum class Level
    {
        Info,
        Recovered,
        Failure
    };
    using Write = std::function<void(Level, const std::string &)>;

    static constexpr std::chrono::minutes kRepeatInterval{10};
    static constexpr std::chrono::minutes kStableAfter{5};

    // write 留空就写进程序日志；测试用它收下文字
    explicit RetryLog(Write write = {});

    void failed(const std::string &reason, Clock::time_point now = Clock::now());
    void succeeded(const std::string &what, Clock::time_point now = Clock::now());

private:
    const Write write;
    std::map<std::string, Clock::time_point> lastWritten; // 每种原因上次是何时记的
    std::optional<Clock::time_point> failingSince;        // 没有值 = 现在是好的
    std::optional<Clock::time_point> succeededAt;
    int failures = 0;
    bool failureWritten = false; // 这次故障记过日志，恢复时才需要交代
};

#endif // TRANSPORT_RETRY_H
