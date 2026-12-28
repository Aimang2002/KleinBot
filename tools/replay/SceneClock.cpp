#include "SceneClock.h"

#include <atomic>
#include <ctime>

namespace
{
constexpr std::int64_t kUseRealTime = 0;
// 后台线程（日志、记忆服务）也会读时间，所以用原子变量
std::atomic<std::int64_t> sceneNow{kUseRealTime};
} // namespace

// 这两个名字由链接器的 --wrap=time 规定：__wrap_time 顶替 time，__real_time 是原来的 time
extern "C" std::time_t __real_time(std::time_t *result);

extern "C" std::time_t __wrap_time(std::time_t *result)
{
    const std::int64_t fixed = sceneNow.load();
    if (fixed == kUseRealTime)
        return __real_time(result);
    const std::time_t now = static_cast<std::time_t>(fixed);
    if (result != nullptr)
        *result = now;
    return now;
}

namespace replay
{
SceneClock::SceneClock(std::int64_t now)
{
    set(now);
}

SceneClock::~SceneClock()
{
    sceneNow.store(kUseRealTime);
}

void SceneClock::set(std::int64_t now)
{
    sceneNow.store(now);
}
} // namespace replay
