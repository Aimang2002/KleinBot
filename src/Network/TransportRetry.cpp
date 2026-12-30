#include "TransportRetry.h"

#include "../Log/Log.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace
{
void writeToLog(RetryLog::Level level, const std::string &text)
{
    switch (level)
    {
    case RetryLog::Level::Info:
        LOG_INFO(text);
        break;
    case RetryLog::Level::Recovered:
        // 日志文件只收 WARNING 及以上；故障记在文件里，恢复也要能在文件里看到
        LOG_WARNING(text);
        break;
    case RetryLog::Level::Failure:
        LOG_ERROR(text);
        break;
    }
}

std::string describe(RetryLog::Clock::duration duration)
{
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    return seconds < 60 ? std::to_string(seconds) + " 秒" : std::to_string(seconds / 60) + " 分钟";
}
}

void waitBeforeRetry(const std::atomic<bool> &running, std::chrono::milliseconds duration)
{
    constexpr RetryLog::Clock::duration kStopCheckInterval = std::chrono::milliseconds(100);
    const auto deadline = RetryLog::Clock::now() + duration;
    while (running.load())
    {
        const auto remaining = deadline - RetryLog::Clock::now();
        if (remaining <= RetryLog::Clock::duration::zero())
        {
            return;
        }
        std::this_thread::sleep_for(std::min(remaining, kStopCheckInterval));
    }
}

RetryLog::RetryLog(Write write) : write(write ? std::move(write) : Write(writeToLog))
{
}

void RetryLog::failed(const std::string &reason, Clock::time_point now)
{
    if (succeededAt && now - *succeededAt >= kStableAfter)
    {
        lastWritten.clear();
    }
    succeededAt.reset();
    if (!failingSince)
    {
        failingSince = now;
        failures = 0;
        failureWritten = false;
    }
    ++failures;

    const auto last = lastWritten.find(reason);
    if (last != lastWritten.end() && now - last->second < kRepeatInterval)
    {
        return;
    }
    lastWritten[reason] = now;
    failureWritten = true;
    std::string text = reason;
    if (failures > 1)
    {
        text += "（已持续 " + describe(now - *failingSince) + "，连续失败 " +
                std::to_string(failures) + " 次）";
    }
    write(Level::Failure, text + "。同一原因 " + describe(kRepeatInterval) + "内不再重复记录");
}

void RetryLog::succeeded(const std::string &what, Clock::time_point now)
{
    succeededAt = now;
    if (!failingSince)
    {
        write(Level::Info, what);
        return;
    }
    if (failureWritten)
    {
        write(Level::Recovered, what + "，已恢复（中断 " + describe(now - *failingSince) +
                                    "，失败 " + std::to_string(failures) + " 次）");
    }
    failingSince.reset();
}
