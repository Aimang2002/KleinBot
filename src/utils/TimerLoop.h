#ifndef TIMER_LOOP_H
#define TIMER_LOOP_H

#include "StepGuard.h"
#include "WallClock.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

/*
 * 定时线程的循环：每隔几秒按登记的顺序把各步跑一遍。步骤由组合根登记，这里不认识任何具体功能。
 *
 * - 每一步各包一层 StepGuard：出异常只跳过这一步，后面的照常。
 * - 步骤里只判断“到点没有”。要等模型的交给执行器；要等别的网络请求的，时限不超过几秒：
 *   一步等着，后面的步骤（包括故障报警）就都等着。
 *
 * add 要在 run 之前调完；runOnce 与 run 只由一条线程调用。
 */
class TimerLoop
{
public:
    // now：这一步开始时的时刻（unix 秒）
    using Step = std::function<void(std::int64_t now)>;

    static constexpr std::chrono::seconds kInterval{3};

    explicit TimerLoop(std::string owner, WallClock clock = {});

    // everySeconds：至少隔多久跑一次，第一轮总会跑；0 = 每一轮都跑
    void add(std::string name, Step step, std::int64_t everySeconds = 0);

    void runOnce();
    // 一直跑到 running 变成假
    void run(const std::atomic<bool> &running);

private:
    struct Entry
    {
        std::string name;
        Step step;
        std::int64_t everySeconds = 0;
        std::optional<std::int64_t> lastRun;
    };

    static bool isDue(const Entry &entry, std::int64_t now);

    StepGuard guard;
    const WallClock clock;
    std::vector<Entry> entries;
};

#endif // TIMER_LOOP_H
