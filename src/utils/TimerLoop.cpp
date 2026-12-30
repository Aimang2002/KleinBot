#include "TimerLoop.h"

#include <thread>
#include <utility>

namespace
{
// 分小段睡，停止信号来了很快能醒
void sleepWhileRunning(const std::atomic<bool> &running, std::chrono::milliseconds duration)
{
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (running.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}
}

TimerLoop::TimerLoop(std::string owner, WallClock clock)
    : guard(std::move(owner)), clock(orSystemClock(std::move(clock)))
{
}

void TimerLoop::add(std::string name, Step step, std::int64_t everySeconds)
{
    entries.push_back(Entry{std::move(name), std::move(step), everySeconds, std::nullopt});
}

bool TimerLoop::isDue(const Entry &entry, std::int64_t now)
{
    if (!entry.lastRun.has_value())
        return true;
    // 系统时钟被拨回时不等它追上来，否则拨回多久就停多久
    return now < *entry.lastRun || now - *entry.lastRun >= entry.everySeconds;
}

void TimerLoop::runOnce()
{
    for (Entry &entry : entries)
    {
        const std::int64_t now = clock();
        // 到点判断在 guard 外面：没到点的空转不能被当成“恢复了”
        if (!isDue(entry, now))
            continue;
        entry.lastRun = now;
        guard.run(entry.name, [&] { entry.step(now); });
    }
}

void TimerLoop::run(const std::atomic<bool> &running)
{
    while (running.load())
    {
        runOnce();
        sleepWhileRunning(running, kInterval);
    }
}
