#include <gtest/gtest.h>

#include "utils/JsonRead.h"

#include <cstdint>
#include <limits>
#include <string>

// 宽容读取（utils/JsonRead）：读不出就给默认值、绝不抛；读得出时与 nlohmann 的 value() 逐个相同

namespace
{
const nlohmann::json kScalars = nlohmann::json::parse(R"({
    "text": "你好", "empty": "", "int": 7, "negative": -3, "float": 2.9, "big": 18446744073709551615,
    "true": true, "null": null, "array": [1], "object": {"a": 1}
})");

// 同一个键、同一个默认值：value() 不抛时两边必须相同，抛了就必须是默认值
template <typename T>
void expectSameAsValue(const char *key, T fallback)
{
    T expected = fallback;
    try
    {
        expected = kScalars.value(key, fallback);
    }
    catch (const nlohmann::json::type_error &)
    {
    }
    EXPECT_EQ(json_read::valueOr(kScalars, key, fallback), expected) << key;
}
}

TEST(JsonReadTest, MissingNullAndWrongTypeFallBackToTheDefault)
{
    for (const char *key : {"missing", "null", "array", "object"})
    {
        EXPECT_EQ(json_read::valueOr(kScalars, key, "默认"), "默认") << key;
        EXPECT_EQ(json_read::valueOr(kScalars, key, std::string("默认")), "默认") << key;
        EXPECT_EQ(json_read::valueOr(kScalars, key, -1), -1) << key;
        EXPECT_EQ(json_read::valueOr(kScalars, key, std::int64_t{-2}), -2) << key;
        EXPECT_EQ(json_read::valueOr(kScalars, key, std::uint64_t{3}), 3u) << key;
        EXPECT_DOUBLE_EQ(json_read::valueOr(kScalars, key, 0.5), 0.5) << key;
        EXPECT_TRUE(json_read::valueOr(kScalars, key, true)) << key;
    }
    EXPECT_EQ(json_read::valueOr(kScalars, "int", "默认"), "默认") << "数字不当字符串";
    EXPECT_EQ(json_read::valueOr(kScalars, "text", 5), 5) << "字符串不当数字";
    EXPECT_FALSE(json_read::valueOr(kScalars, "int", false)) << "数字不当布尔";
    EXPECT_EQ(json_read::valueOr(kScalars, "empty", "默认"), "") << "空字符串是给了值，不换成默认";
}

TEST(JsonReadTest, ReadableValuesConvertExactlyLikeNlohmannValue)
{
    for (const auto &item : kScalars.items())
    {
        const char *key = item.key().c_str();
        expectSameAsValue(key, std::string("默认"));
        expectSameAsValue(key, 11);
        expectSameAsValue(key, 11L);
        expectSameAsValue(key, 11LL);
        expectSameAsValue(key, 11ULL);
        expectSameAsValue(key, std::int64_t{11});
        expectSameAsValue(key, std::uint64_t{11});
        expectSameAsValue(key, 0.25);
        expectSameAsValue(key, true);
        expectSameAsValue(key, false);
    }
    EXPECT_EQ(json_read::valueOr(kScalars, "float", 0), 2) << "浮点取整是截断";
    EXPECT_DOUBLE_EQ(json_read::valueOr(kScalars, "int", 0.0), 7.0);
    EXPECT_EQ(json_read::valueOr(kScalars, "big", std::uint64_t{0}), std::numeric_limits<std::uint64_t>::max());
}

TEST(JsonReadTest, NonObjectParentsAndSubscriptedNodesAreSafe)
{
    for (const char *text : {"null", "[]", "[1,2]", "\"文本\"", "3", "true"})
    {
        const nlohmann::json node = nlohmann::json::parse(text);
        EXPECT_EQ(json_read::member(node, "k"), nullptr) << text;
        EXPECT_EQ(json_read::valueOr(node, "k", "默认"), "默认") << text;
        EXPECT_EQ(json_read::valueOr(node, "k", 4), 4) << text;
    }

    // 先下标再取值：元素可能是对象、null 或别的
    const nlohmann::json doc =
        nlohmann::json::parse(R"({"data":[{"url":"https://example.test/a.png","size":3},null,"文本"],"error":null})");
    EXPECT_EQ(json_read::valueOr(doc["data"][0], "url", ""), "https://example.test/a.png");
    EXPECT_EQ(json_read::valueOr(doc["data"][0], "size", 0), 3);
    EXPECT_EQ(json_read::valueOr(doc["data"][1], "url", ""), "");
    EXPECT_EQ(json_read::valueOr(doc["data"][2], "size", 9), 9);
    EXPECT_EQ(json_read::valueOr(doc["error"], "message", "无"), "无");
}

TEST(JsonReadTest, MemberPointsIntoTheNodeAndTreatsNullAsAbsent)
{
    const nlohmann::json *object = json_read::member(kScalars, "object");
    ASSERT_NE(object, nullptr);
    EXPECT_EQ(object, &kScalars.at("object")) << "指向原来的节点，不是拷贝";
    EXPECT_EQ(json_read::member(kScalars, "null"), nullptr);
    EXPECT_EQ(json_read::member(kScalars, "missing"), nullptr);
}

TEST(JsonReadTest, ObjectTextTakesTheOutermostBraces)
{
    EXPECT_EQ(json_read::objectText("```json\n{\"a\":{\"b\":1}}\n```"), R"({"a":{"b":1}})");
    EXPECT_EQ(json_read::objectText("{\"a\":1} 说明 {\"b\":2}"), "{\"a\":1} 说明 {\"b\":2}") << "不挑哪一个对象";
    for (const char *text : {"", "没有对象", "{ 没写完", "} 反了 {"})
        EXPECT_EQ(json_read::objectText(text), "") << text;
}
