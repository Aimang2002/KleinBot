#include <gtest/gtest.h>

#include "utils/TextSplit.h"

#include <cstdint>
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

TEST(TextSplitTest, EachMessageHasHalfChanceToBeTheLast)
{
    // 低 8 位走遍所有取值：1 条 1/2、2 条 1/4、3 条 1/8，余下的都是上限 4 条
    std::vector<int> times(kMaxReplyMessages + 1, 0);
    for (std::uint32_t bits = 0; bits < 256; ++bits)
        ++times[replyMessageCount(bits)];
    EXPECT_EQ(times, (std::vector<int>{0, 128, 64, 32, 32}));
    EXPECT_EQ(replyMessageCount(0xFFFFFFFFU), kMaxReplyMessages);
    EXPECT_EQ(replyMessageCount(0xFFFFFFFFU, 1), 1U);
}

TEST(TextSplitTest, LongReplyNeverExceedsRequestedCountAndLosesNothing)
{
    std::string text;
    for (int i = 1; i <= 40; ++i)
        text += "第" + std::to_string(i) + "句话\n";
    for (std::size_t count = 1; count <= kMaxReplyMessages; ++count)
    {
        const auto parts = splitTextMessages(text, count, 5000);
        EXPECT_EQ(parts.size(), count);
        EXPECT_EQ(join(parts, "\n") + "\n", text);
    }
}

TEST(TextSplitTest, SingleLineStaysOneMessage)
{
    EXPECT_EQ(splitTextMessages("就一句。", 4, 5000), std::vector<std::string>{"就一句。"});
}

TEST(TextSplitTest, ZeroCountStillSendsEverything)
{
    EXPECT_EQ(join(splitTextMessages("甲\n乙", 0, 5000)), "甲\n乙");
}

TEST(TextSplitTest, PrefersBlankLinesOverEvenLengths)
{
    EXPECT_EQ(join(splitTextMessages("短\n\n第二段第一行\n第二段第二行\n第二段第三行", 2, 5000)),
              "短|第二段第一行\n第二段第二行\n第二段第三行");
}

TEST(TextSplitTest, FallsBackToEvenLengthsWithoutBlankLines)
{
    EXPECT_EQ(join(splitTextMessages("一一\n二二\n三三\n四四", 2, 5000)), "一一\n二二|三三\n四四");
}

TEST(TextSplitTest, ListStaysWithItsLeadIn)
{
    const std::string list = "按事件来拆：\n\n- 甲说了一句\n  补充一句\n\n- 乙回了一句\n- 丙接了一句";
    const std::string kept = "按事件来拆：\n- 甲说了一句\n  补充一句\n- 乙回了一句\n- 丙接了一句";
    EXPECT_EQ(join(splitTextMessages("认识。\n" + list + "\n所以是我错了。", 4, 5000)),
              "认识。|" + kept + "|所以是我错了。");
    for (const std::string marker : {"1. ", "2、", "3) ", "（4）", "* ", "• ", "五、", "⑥", "7️⃣ ", "**8. ", "-", "— "})
        EXPECT_EQ(splitTextMessages("有这些\n" + marker + "甲\n" + marker + "乙", 4, 5000).size(), 1U)
            << marker;
}

TEST(TextSplitTest, ListItemsKeepTheirUnindentedNotes)
{
    const std::string kept = "1. 先备份\n把数据库拷一份\n2. 再升级\n跑安装脚本\n3. 重启\n看日志";
    EXPECT_EQ(join(splitTextMessages("1. 先备份\n把数据库拷一份\n\n2. 再升级\n跑安装脚本\n\n3. 重启\n看日志\n\n就这样", 4, 5000)),
              kept + "|就这样");
}

TEST(TextSplitTest, ListItemsKeepTheirCodeBlocks)
{
    const std::string list = "分三步：\n1. 装依赖\n   ```sh\n   apt x\n   ```\n   装完看版本\n2. 跑起来\n   ```sh\n   run\n   ```";
    EXPECT_EQ(join(splitTextMessages(list + "\n好了", 4, 5000)), list + "|好了");
}

TEST(TextSplitTest, SubListsStayWithTheirItems)
{
    // 引导语与子清单都没缩进；项与项之间有没有空行、引导语前有没有空行都一样
    const std::string kept = "1. 水果\n包括：\n- 苹果\n- 梨\n2. 蔬菜\n包括：\n- 白菜\n- 萝卜";
    for (const std::string gap : {"\n", "\n\n"})
        for (const std::string lead : {"\n", "\n\n"})
        {
            const std::string text = "1. 水果" + lead + "包括：\n- 苹果\n- 梨" + gap + "2. 蔬菜" +
                                     lead + "包括：\n- 白菜\n- 萝卜\n\n就这些";
            for (std::size_t count = 2; count <= 4; ++count)
                EXPECT_EQ(join(splitTextMessages(text, count, 5000)), kept + "|就这些");
        }
}

TEST(TextSplitTest, CodeRightAfterLastItemStaysWithIt)
{
    EXPECT_EQ(join(splitTextMessages("1. 装\n2. 跑\n```\nrun\n```\n好了", 4, 5000)),
              "1. 装\n2. 跑\n```\nrun\n```|好了");
}

TEST(TextSplitTest, SeparateListsMaySplitBetweenThem)
{
    EXPECT_EQ(join(splitTextMessages("要买：\n- 甲\n- 乙\n不买：\n- 丙\n- 丁", 4, 5000)),
              "要买：\n- 甲\n- 乙|不买：\n- 丙\n- 丁");
}

TEST(TextSplitTest, BoldLeadInStaysWithNextLine)
{
    EXPECT_EQ(join(splitTextMessages("前面\n**步骤：**\n去做", 4, 5000)), "前面|**步骤：**\n去做");
}

TEST(TextSplitTest, FullWidthSpacesAreBlank)
{
    EXPECT_EQ(join(splitTextMessages("甲\n　\n　乙　", 3, 5000)), "甲|乙");
}

TEST(TextSplitTest, NumbersInProseAreNotListItems)
{
    EXPECT_EQ(splitTextMessages("涨了不少\n3.5 倍吧\n-5 度\n2026 年的事", 4, 5000).size(), 4U);
}

TEST(TextSplitTest, HeadingAndTableStayTogether)
{
    EXPECT_EQ(join(splitTextMessages("开头\n## 对比\n| 甲 | 乙 |\n| 1 | 2 |\n结尾", 4, 5000)),
              "开头|## 对比\n| 甲 | 乙 |\n| 1 | 2 ||结尾");
}

TEST(TextSplitTest, CodeBlockStaysWhole)
{
    const std::string code = "```cpp\nint a;\n\n    int b;\n```";
    EXPECT_EQ(join(splitTextMessages("看这个：\n" + code + "\n懂了吧", 4, 5000)),
              "看这个：\n" + code + "|懂了吧");
}

TEST(TextSplitTest, UnclosedFenceKeepsAccumulatedContent)
{
    EXPECT_EQ(join(splitTextMessages("```\n只有一半\n第二行", 4, 5000)), "```\n只有一半\n第二行");
}

TEST(TextSplitTest, OversizedMessageHardSplitByUtf8Chars)
{
    // 多字节字符不被截断
    EXPECT_EQ(join(splitTextMessages("一二三四五六七", 1, 3)), "一二三|四五六|七");
}

TEST(TextSplitTest, CrlfAndSurroundingSpacesAreClean)
{
    EXPECT_EQ(join(splitTextMessages("  甲乙\r\n\r\n丙 \n", 2, 5000)), "甲乙|丙");
}

TEST(TextSplitTest, EmptyAndWhitespaceOnlyYieldNothing)
{
    EXPECT_TRUE(splitTextMessages("", 2, 5000).empty());
    EXPECT_TRUE(splitTextMessages("\n \n\t\n", 2, 5000).empty());
}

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
