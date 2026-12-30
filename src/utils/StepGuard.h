#ifndef STEP_GUARD_H
#define STEP_GUARD_H

/*
 * 受保护地跑一步：长驻线程的每个独立步骤都经过它，抛出的任何异常都不穿出去，
 * 后面的步骤照常跑（否则异常穿出线程函数就是 std::terminate，整个进程退出）。
 *
 *     StepGuard guard("定时线程");
 *     guard.run("群列表刷新", [&] { groupList->poll(now); });
 *
 * - 日志限频（按步骤名）：第一次失败记一条 ERROR；之后 kQuietPeriod 之内的失败只计数，
 *   过了再失败时记一条并带上期间另有几次。
 * - 恢复：失败过的步骤跑成功、且距最近一次失败已满 kQuietPeriod，记一条 WARNING 并清掉计数。
 *   不在第一次成功时就算恢复：不少步骤内部有节流或失败冷却，失败后的下一轮什么都没做就正常返回，
 *   那不是恢复；当成恢复会误报，也会让下一次失败又算“第一次”，限频就失效了。
 * - 只在到点时才做事的步骤，到点判断写在 run 外面，让每次 run 都是真的跑了一次。
 * - 步骤名里可以带对象编号（哪个群、哪条提醒），各自计数；同时记着的失败步骤至多
 *   kMaxTrackedSteps 个，满了丢掉最久没再失败的。
 *
 * 不是线程安全的：每条线程自己持有一份（通常是线程函数里的局部变量）。
 */
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>

class StepGuard
{
public:
    using TimePoint = std::chrono::steady_clock::time_point;
    using Clock = std::function<TimePoint()>;
    enum class Severity
    {
        Error,  // 步骤失败
        Warning // 步骤恢复
    };
    using Reporter = std::function<void(Severity severity, const std::string &message)>;

    static constexpr std::chrono::minutes kQuietPeriod{5};
    static constexpr std::size_t kMaxTrackedSteps = 256;

    // owner：谁的步骤，写在日志开头。clock 空 = 稳定时钟；reporter 空 = LOG_ERROR / LOG_WARNING
    explicit StepGuard(std::string owner, Clock clock = {}, Reporter reporter = {});

    StepGuard(const StepGuard &) = delete;
    StepGuard &operator=(const StepGuard &) = delete;

    // 正常跑完返回真；抛了任何异常返回假
    template <typename Step>
    bool run(std::string_view name, Step &&step) noexcept
    {
        try
        {
            std::forward<Step>(step)();
        }
        catch (const std::exception &exception)
        {
            noteFailure(name, &exception);
            return false;
        }
        catch (...)
        {
            noteFailure(name, nullptr);
            return false;
        }
        if (!failures.empty())
            noteSuccess(name);
        return true;
    }

private:
    struct Failure
    {
        std::size_t total = 0;      // 恢复之前一共失败几次
        std::size_t unreported = 0; // 上一条 ERROR 之后没有逐条记的次数
        TimePoint lastReported;
        TimePoint lastFailed;
    };

    // error 空 = 抛出的不是 std::exception
    void noteFailure(std::string_view name, const std::exception *error) noexcept;
    void noteSuccess(std::string_view name) noexcept;
    Failure &track(std::string_view name);

    const std::string owner;
    const Clock clock;
    const Reporter reporter;
    std::map<std::string, Failure, std::less<>> failures; // 失败过、还没恢复的步骤
};

#endif // STEP_GUARD_H
