#ifndef WALL_CLOCK_H
#define WALL_CLOCK_H

#include <cstdint>
#include <ctime>
#include <functional>
#include <utility>

// 现在的时刻（unix 秒）。要按指定时刻算的地方（测试、离线导出）传自己的；空 = 系统时钟
using WallClock = std::function<std::int64_t()>;

inline WallClock orSystemClock(WallClock clock)
{
    if (clock)
        return clock;
    return [] { return static_cast<std::int64_t>(std::time(nullptr)); };
}

#endif // WALL_CLOCK_H
