#include <gtest/gtest.h>

#include "utils/TextSplit.h"

#include <string>
#include <vector>

namespace
{
std::string join(const std::vector<std::string> &parts, const std::string &sep = "|")
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i)
    {
        if (i > 0)
            out += sep;
        out += parts[i];
    }
    return out;
}
} // namespace

TEST(TextSplitTest, WholeKeepsNewlinesAsSingleMessage)
{
    const std::string text = "第一段。\n第二段。\n\n```cpp\nint a;\n```";
    auto parts = splitTextWhole(text, 5000);
    ASSERT_EQ(parts.size(), 1U);
    EXPECT_EQ(parts[0], text);
}

TEST(TextSplitTest, WholeHardSplitsOnlyWhenOverLimit)
{
    const std::string longText = "甲乙丙\n丁戊己";
    auto parts = splitTextWhole(longText, 4);
    ASSERT_EQ(parts.size(), 2U);
    EXPECT_EQ(parts[0], "甲乙丙\n");
    EXPECT_EQ(parts[1], "丁戊己");
    EXPECT_EQ(join(parts, ""), longText);
}

TEST(TextSplitTest, WholeEmptyYieldsNothing)
{
    EXPECT_TRUE(splitTextWhole("", 5000).empty());
}

TEST(TextSplitTest, PrefixesNeverCutACharacter)
{
    const std::string text = "a中😀b"; // 1 + 3 + 4 + 1 字节
    const std::size_t byBytes[] = {0, 1, 1, 1, 4, 4, 4, 4, 8, 9, 9};
    for (std::size_t limit = 0; limit <= 10; ++limit)
        EXPECT_EQ(utils::utf8PrefixByBytes(text, limit), byBytes[limit]) << limit;
    const std::size_t byChars[] = {0, 1, 4, 8, 9, 9};
    for (std::size_t limit = 0; limit <= 5; ++limit)
        EXPECT_EQ(utils::utf8PrefixByChars(text, limit), byChars[limit]) << limit;
}

TEST(TextSplitTest, TruncateMarksOnlyWhatWasCut)
{
    EXPECT_EQ(utils::truncateUtf8("中文", 6), "中文");
    EXPECT_EQ(utils::truncateUtf8("中文", 5), "中…");
}

TEST(TextSplitTest, WholeLinesStopAtALineEnd)
{
    EXPECT_EQ(utils::truncateToWholeLines("第一行\n第二行", 100), "第一行\n第二行");
    EXPECT_EQ(utils::truncateToWholeLines("第一行\n第二行", 15), "第一行");
    EXPECT_EQ(utils::truncateToWholeLines("第一行\n第二行", 9), "第一行") << "正好停在行尾";
    EXPECT_EQ(utils::truncateToWholeLines("头\n很长很长很长的一行", 20), "头\n很长很长很")
        << "整行截会丢掉一大半时按字切";
}
