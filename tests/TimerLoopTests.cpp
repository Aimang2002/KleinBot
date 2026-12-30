// 定时线程的循环（utils/TimerLoop）与“今天做过没有”（utils/OncePerDay）。时刻都由测试给出
#include <gtest/gtest.h>

#include "utils/LocalDate.h"
#include "utils/OncePerDay.h"
#include "utils/TimerLoop.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <future>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
// 2026 年 6 月某一天的本地时刻
std::time_t june(int day, int hour, int minute = 0, int second = 0)
{
    std::tm local = {};
    local.tm_year = 2026 - 1900;
    local.tm_mon = 5;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = second;
    local.tm_isdst = -1;
    return std::mktime(&local);
}

constexpr int kHour = 8;
}

TEST(OncePerDayTest, RunsOnceWhenTheHourComes)
{
    OncePerDay daily(kHour, june(10, 6));
    EXPECT_FALSE(daily.takeDue(june(10, 7, 59, 59)));
    EXPECT_TRUE(daily.takeDue(june(10, 8)));
    EXPECT_FALSE(daily.takeDue(june(10, 8, 0, 3)));
    EXPECT_FALSE(daily.takeDue(june(10, 23, 59, 59)));
}

// 错过整点那几秒照样做：线程被别的事耽误了几分钟，或电脑休眠到下午才醒
TEST(OncePerDayTest, RunsLateWhenTheCheckWasDelayed)
{
    OncePerDay daily(kHour, june(10, 6));
    EXPECT_FALSE(daily.takeDue(june(10, 7, 59, 58)));
    EXPECT_TRUE(daily.takeDue(june(10, 8, 7)));
    EXPECT_FALSE(daily.takeDue(june(10, 8, 8)));
    EXPECT_FALSE(daily.takeDue(june(11, 7)));
    EXPECT_TRUE(daily.takeDue(june(11, 14)));
}

TEST(OncePerDayTest, RunsAgainTheNextDayButNotAtMidnight)
{
    OncePerDay daily(kHour, june(10, 6));
    EXPECT_TRUE(daily.takeDue(june(10, 8)));
    EXPECT_FALSE(daily.takeDue(june(11, 0)));
    EXPECT_FALSE(daily.takeDue(june(11, 7, 59)));
    EXPECT_TRUE(daily.takeDue(june(11, 8)));
}

TEST(OncePerDayTest, StartingAfterTheHourCountsTodayAsDone)
{
    OncePerDay onTheHour(kHour, june(10, 8));
    EXPECT_FALSE(onTheHour.takeDue(june(10, 8, 0, 1)));
    OncePerDay later(kHour, june(10, 15));
    EXPECT_FALSE(later.takeDue(june(10, 15, 1)));
    EXPECT_TRUE(later.takeDue(june(11, 8)));
}

TEST(OncePerDayTest, SettingTheClockBackDoesNotRepeatIt)
{
    OncePerDay daily(kHour, june(10, 6));
    EXPECT_TRUE(daily.takeDue(june(10, 8, 5)));
    // 拨回当天整点之前，再走到整点
    EXPECT_FALSE(daily.takeDue(june(10, 7, 50)));
    EXPECT_FALSE(daily.takeDue(june(10, 8)));
    // 拨回前一天：那天也不再做，之后照常
    EXPECT_FALSE(daily.takeDue(june(9, 9)));
    EXPECT_FALSE(daily.takeDue(june(9, 9, 1)));
    EXPECT_TRUE(daily.takeDue(june(10, 8)));
}

// 启动时系统时钟快了好几天，后来校准回来：不会一直停到那个错的日期
TEST(OncePerDayTest, RecoversAfterTheClockWasFarAhead)
{
    OncePerDay daily(kHour, june(28, 9));
    EXPECT_FALSE(daily.takeDue(june(10, 9)));
    EXPECT_TRUE(daily.takeDue(june(11, 8)));
}

TEST(TimerLoopTest, RunsStepsInOrderAndSkipsOnlyTheOneThatThrows)
{
    TimerLoop timer("测试线程", [] { return std::int64_t{1000}; });
    std::vector<std::string> ran;
    timer.add("第一步", [&](std::int64_t now) { ran.push_back("一@" + std::to_string(now)); });
    timer.add("会抛的", [](std::int64_t) { throw std::runtime_error("坏了"); });
    timer.add("第三步", [&](std::int64_t) { ran.push_back("三"); });
    timer.runOnce();
    EXPECT_EQ(ran, (std::vector<std::string>{"一@1000", "三"}));
}

TEST(TimerLoopTest, SlowStepsRunFirstRoundThenByInterval)
{
    std::int64_t now = 1000;
    TimerLoop timer("测试线程", [&now] { return now; });
    int runs = 0;
    timer.add("五分钟一次", [&](std::int64_t) { ++runs; }, 300);
    timer.runOnce();
    EXPECT_EQ(runs, 1);
    now = 1299;
    timer.runOnce();
    EXPECT_EQ(runs, 1);
    now = 1300;
    timer.runOnce();
    EXPECT_EQ(runs, 2);
    // 时钟拨回一小时：接着按间隔跑，不停上一小时
    now = 1300 - 3600;
    timer.runOnce();
    EXPECT_EQ(runs, 3);
    timer.runOnce();
    EXPECT_EQ(runs, 3);
}

TEST(TimerLoopTest, StopsSoonAfterTheSignal)
{
    TimerLoop timer("测试线程");
    std::promise<void> started;
    timer.add("报到", [&, reported = false](std::int64_t) mutable
              {
                  if (!reported)
                      started.set_value();
                  reported = true;
              });
    std::atomic<bool> running{true};
    auto thread = std::async(std::launch::async, [&] { timer.run(running); });
    started.get_future().wait();
    running = false;
    EXPECT_EQ(thread.wait_for(std::chrono::seconds(2)), std::future_status::ready);
}
