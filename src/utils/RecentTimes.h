#ifndef RECENT_TIMES_H
#define RECENT_TIMES_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>

/*
 * 最近一段时间里发生过几次。数的时候才按当时的时刻算：只在记新的一次时清旧的，
 * 没有新的一次，数字就会一直停在高处（#19）。自己不加锁，由持有它的一方保护。
 */
class RecentTimes
{
public:
    explicit RecentTimes(std::int64_t keepSeconds) : keepSeconds(keepSeconds) {}

    void add(std::int64_t at)
    {
        // 顺手清掉过期的，只为省内存
        while (!times.empty() && !withinWindow(times.front(), at))
            times.pop_front();
        times.push_back(at);
    }

    std::size_t countAt(std::int64_t now) const
    {
        return static_cast<std::size_t>(std::count_if(
            times.begin(), times.end(), [this, now](std::int64_t at) { return withinWindow(at, now); }));
    }

private:
    bool withinWindow(std::int64_t at, std::int64_t now) const { return now - at < keepSeconds; }

    std::int64_t keepSeconds;
    std::deque<std::int64_t> times;
};

#endif // RECENT_TIMES_H
