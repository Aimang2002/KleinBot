#include "StepGuard.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"

#include <algorithm>

namespace
{
void reportToLog(StepGuard::Severity severity, const std::string &message)
{
    if (severity == StepGuard::Severity::Error)
        LOG_ERROR(message);
    else
        LOG_WARNING(message);
}
} // namespace

StepGuard::StepGuard(std::string owner, Clock clock, Reporter reporter)
    : owner(std::move(owner)),
      clock(clock ? std::move(clock) : Clock(&std::chrono::steady_clock::now)),
      reporter(reporter ? std::move(reporter) : Reporter(&reportToLog))
{
}

// 记账与记日志自己也可能抛（内存不足、日志线程没起来）：吞掉，保护不能反过来弄垮线程
void StepGuard::noteFailure(std::string_view name, const std::exception *error) noexcept
{
    try
    {
        const TimePoint now = clock();
        Failure &failure = track(name);
        const bool first = ++failure.total == 1;
        failure.lastFailed = now;
        if (!first && now - failure.lastReported < kQuietPeriod)
        {
            ++failure.unreported;
            return;
        }
        const std::string since =
            failure.unreported == 0 ? "" : "（期间另有 " + std::to_string(failure.unreported) + " 次）";
        failure.lastReported = now;
        failure.unreported = 0;
        const std::string reason = error != nullptr ? log_text::reasonOf(*error) : "未知类型的异常";
        reporter(Severity::Error, owner + "：" + std::string(name) + " 出异常，这一步跳过" + since + "：" + reason);
    }
    catch (...)
    {
    }
}

void StepGuard::noteSuccess(std::string_view name) noexcept
{
    try
    {
        const auto found = failures.find(name);
        if (found == failures.end() || clock() - found->second.lastFailed < kQuietPeriod)
            return;
        const std::size_t total = found->second.total;
        failures.erase(found);
        reporter(Severity::Warning,
                 owner + "：" + std::string(name) + " 已恢复，期间失败 " + std::to_string(total) + " 次");
    }
    catch (...)
    {
    }
}

StepGuard::Failure &StepGuard::track(std::string_view name)
{
    const auto found = failures.find(name);
    if (found != failures.end())
        return found->second;
    if (failures.size() >= kMaxTrackedSteps)
        failures.erase(std::min_element(failures.begin(), failures.end(), [](const auto &left, const auto &right) {
            return left.second.lastFailed < right.second.lastFailed;
        }));
    return failures[std::string(name)];
}
