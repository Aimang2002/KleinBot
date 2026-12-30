#include <gtest/gtest.h>

#include "utils/StoredText.h"

#include <string>
#include <vector>

// 模型写的文字能不能长期保存（#47）
TEST(StoredTextTest, LongNumbersAreFoundThroughSeparatorsAndFullWidthDigits)
{
    for (const char *text : {"12345", "群 100000001 里", "138-0013-8000", "138 0013 8000", "138.0013.8000", "123 4567",
                             "123_456_789", "１２３４５６", "１３８－００１３－８０００", "138　0013　8000", "138—0013—8000",
                             "2026-12-30 找 138 0013 8000", "138-2012-12-12", "2026 1234 5678", "2026-12-301234"})
        EXPECT_TRUE(utils::hasLongNumber(text)) << text;
}

TEST(StoredTextTest, DatesTimesAndShortNumbersAreNotLongNumbers)
{
    for (const char *text :
         {"", "没有数字", "1234", "2026 年春天", "2026-12-30", "2026.12.30", "2026/12/30", "2026-12", "12-30 21:31",
          "21:31 12-30", "12-30 21 点", "2026-12-30 21:31:05", "2026年12月30日", "2026 年 12 月 30 日 21 点",
          "２０２６－１２－３０", "20:00-22:30", "12.30-1.3", "2025-2026 赛季", "2026-12-30 来了 8 个人", "2026-12-30 8 个人",
          "3 个人说了 12 句", "1234 - 5678", "2026-12-30。", "5.4.1 版本", "1.21.100 版本", "200-300 块", "1234.56"})
        EXPECT_FALSE(utils::hasLongNumber(text)) << text;
}

TEST(StoredTextTest, QuotingNeedsEightCharactersInARow)
{
    const std::vector<std::string> material{"别的一句", "我们部门被边缘化了，天天没活干"};
    EXPECT_TRUE(utils::quotesMaterial("他说我们部门被边缘化", material));
    EXPECT_FALSE(utils::quotesMaterial("他说部门被边缘化了", {"我们部门被边缘化"})) << "只有七个字相同";
    EXPECT_FALSE(utils::quotesMaterial("短", material));
    EXPECT_FALSE(utils::quotesMaterial("他说我们部门被边缘化", {}));
    EXPECT_FALSE(utils::quotesMaterial("a        b", {"c        d"})) << "一串空格不算原文";
}

TEST(StoredTextTest, ReasonNamesTheProblemWithoutTheText)
{
    EXPECT_EQ(utils::whyNotStorable("他在抱怨工作", {"我们部门被边缘化了"}), "");
    EXPECT_EQ(utils::whyNotStorable("我们部门被边缘化了", {"我们部门被边缘化了"}), "quotes_material");
    EXPECT_EQ(utils::whyNotStorable("他报了 138-0013-8000", {}), "long_number");
}
