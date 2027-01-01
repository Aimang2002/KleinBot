#include <gtest/gtest.h>

#include "utils/RecentTimes.h"

TEST(RecentTimesTest, CountsOnlyWhatIsStillInTheWindow)
{
    RecentTimes times(600);
    times.add(1000);
    times.add(1300);
    EXPECT_EQ(times.countAt(1300), 2U);
    EXPECT_EQ(times.countAt(1599), 2U);
    EXPECT_EQ(times.countAt(1600), 1U) << "满 600 秒就不算";
}

TEST(RecentTimesTest, DropsToZeroWithoutAnyNewTime)
{
    RecentTimes times(600);
    for (int index = 0; index < 20; ++index)
        times.add(1000 + index);
    EXPECT_EQ(times.countAt(1020), 20U);
    EXPECT_EQ(times.countAt(2000), 0U) << "没有新的一次，数字也要自己降下来";
}

TEST(RecentTimesTest, OutOfOrderTimesAreCountedByTheirOwnMoment)
{
    // 图片下载完才入库，时刻可能比前一条早
    RecentTimes times(600);
    times.add(1500);
    times.add(1000);
    EXPECT_EQ(times.countAt(1500), 2U);
    EXPECT_EQ(times.countAt(1700), 1U);
}
