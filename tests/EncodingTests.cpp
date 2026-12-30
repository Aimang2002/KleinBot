// 外部字节转成合法 UTF-8（#23）。非 UTF-8 的输入一律写成字节，不靠编辑器的编码
#include <gtest/gtest.h>

#include "utils/Encoding.h"

#include <string>

namespace
{
const std::string kBad = "\xEF\xBF\xBD"; // U+FFFD
}

TEST(EncodingTest, ValidTextPassesThroughByteForByte)
{
    const std::string text = std::string("abc 中文 é 😀 \0 尾", 24) + "\xF4\x8F\xBF\xBF";
    EXPECT_TRUE(utils::isValidUtf8(text));
    EXPECT_EQ(utils::toValidUtf8(text), text);
    EXPECT_EQ(utils::toValidUtf8(""), "");
}

TEST(EncodingTest, BrokenBytesBecomeReplacementCharacters)
{
    // 半个汉字、孤立续字节、超长编码、代理区、超出范围
    EXPECT_EQ(utils::toValidUtf8("好\xE4\xBD"), "好" + kBad);
    EXPECT_EQ(utils::toValidUtf8("a\x80z"), "a" + kBad + "z");
    EXPECT_EQ(utils::toValidUtf8("\xC0\xAF"), kBad + kBad);
    EXPECT_EQ(utils::toValidUtf8("\xED\xA0\x80"), kBad + kBad + kBad);
    EXPECT_EQ(utils::toValidUtf8("\xF4\x90\x80\x80"), kBad + kBad + kBad + kBad);
    EXPECT_EQ(utils::toValidUtf8("\xE4\xBD好"), kBad + "好") << "坏字节后面的好字不能一起丢";
    for (const char *broken : {"\xE4\xBD", "\x80", "\xC0\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80"})
        EXPECT_FALSE(utils::isValidUtf8(broken));
}

TEST(EncodingTest, ConvertsChineseCharsetsUnderTheirCommonNames)
{
    const std::string gbk = "\xD6\xD0\xCE\xC4"; // 中文
    for (const char *name : {"gbk", "GB2312", "gb18030", "x-gbk"})
        EXPECT_EQ(utils::charsetToUtf8(gbk, name), "中文") << name;
    EXPECT_EQ(utils::charsetToUtf8("\x81\x30\x81\x30", "gb18030"), "\xC2\x80") << "四字节的字";
    EXPECT_EQ(utils::charsetToUtf8("\xA4\xA4\xA4\xE5", "big5"), "中文");
}

TEST(EncodingTest, ConvertsOtherCommonCharsets)
{
    EXPECT_EQ(utils::charsetToUtf8("\x93\xFA\x96\x7B", "Shift_JIS"), "日本");
    EXPECT_EQ(utils::charsetToUtf8("\xC6\xFC\xCB\xDC", "euc-jp"), "日本");
    EXPECT_EQ(utils::charsetToUtf8("\xC7\xD1", "euc-kr"), "한");
    EXPECT_EQ(utils::charsetToUtf8("caf\xE9", "iso-8859-1"), "café");
}

// 这个 Big5 字转出来是两个码点（字母加声调）：不论输出缓冲在哪里装满，声调都不能丢
TEST(EncodingTest, CharacterThatBecomesTwoCodePointsIsNeverCut)
{
    for (std::size_t before = 4080; before <= 4100; ++before)
    {
        const std::string padding(before, 'a');
        EXPECT_EQ(utils::charsetToUtf8(padding + "\x88\x62", "big5"), padding + "\xC3\x8A\xCC\x84") << before;
    }
}

TEST(EncodingTest, BrokenBytesInsideACharsetDoNotLoseTheRest)
{
    const std::string text = utils::charsetToUtf8("\xD6\xD0\xFF\xCE\xC4", "gbk").value_or("没转");
    EXPECT_TRUE(utils::isValidUtf8(text));
    EXPECT_EQ(text, "中" + kBad + "文");
    EXPECT_EQ(utils::charsetToUtf8("\xD6\xD0\xCE", "gbk"), "中" + kBad) << "末尾半个字";
}

// 一次转换装不下时分几次接着转，不丢不重
TEST(EncodingTest, ConvertsLongText)
{
    std::string gbk, expected;
    for (int index = 0; index < 20000; ++index)
    {
        gbk += "\xD6\xD0";
        expected += "中";
    }
    EXPECT_EQ(utils::charsetToUtf8(gbk, "gbk"), expected);
}

TEST(EncodingTest, UnknownCharsetIsReportedInsteadOfGuessed)
{
    EXPECT_FALSE(utils::charsetToUtf8("abc", "no-such-charset").has_value());
    EXPECT_FALSE(utils::charsetToUtf8("abc", "").has_value());
}
