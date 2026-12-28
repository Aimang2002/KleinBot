#include <gtest/gtest.h>

#include "ModelApiCaller/AnthropicStandard/AnthropicStandard.h"
#include "ModelApiCaller/OpenAIStandard/OpenAIStandard.h"
#include "ModelApiCaller/ThinkingText.h"
#include "../Library/nlohmann/json.hpp"

#include <string>

// 生图响应解析（真机 2026-10-30：中转站默认只回 url，不回 b64_json）
TEST(OpenAIImageParseTest, ReadsB64OrFallsBackToUrl)
{
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard standard(network);

    const ImageResponse b64 = standard.draw_json_parse(
        R"({"created":1,"data":[{"b64_json":"aGVsbG8="}],"usage":{"input_tokens":3,"output_tokens":5,"total_tokens":8}})");
    EXPECT_EQ(b64.image_base64, "aGVsbG8=");
    EXPECT_TRUE(b64.image_url.empty());
    EXPECT_EQ(b64.total_tokens, 8);

    const ImageResponse prefixed = standard.draw_json_parse(
        R"({"data":[{"b64_json":"data:image/png;base64,aGVsbG8="}]})");
    EXPECT_EQ(prefixed.image_base64, "aGVsbG8=") << "剥掉 data URI 前缀";

    const ImageResponse urlOnly = standard.draw_json_parse(
        R"({"created":1,"data":[{"url":"https://cdn.example/x.png"}],"task_id":"t"})");
    EXPECT_TRUE(urlOnly.image_base64.empty());
    EXPECT_EQ(urlOnly.image_url, "https://cdn.example/x.png");

    const ImageResponse error = standard.draw_json_parse(
        R"({"error":{"message":"Model \"gpt-image-2\" is not available for this group","type":"invalid_request_error"}})");
    EXPECT_TRUE(error.image_base64.empty());
    EXPECT_TRUE(error.image_url.empty());
    EXPECT_NE(error.error_message.find("not available"), std::string::npos);

    EXPECT_TRUE(standard.draw_json_parse("").image_url.empty());
    EXPECT_TRUE(standard.draw_json_parse("not json").image_base64.empty());
}

// Issue #21：生图响应里某个字段是 null，不影响别的字段
TEST(OpenAIImageParseTest, NullFieldsDoNotDiscardTheRest)
{
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard standard(network);

    const ImageResponse image = standard.draw_json_parse(
        R"({"error":null,"data":[{"b64_json":null,"url":"https://example.test/x.png"}],"usage":{"input_tokens":null,"total_tokens":8}})");
    EXPECT_EQ(image.code, 0);
    EXPECT_TRUE(image.image_base64.empty());
    EXPECT_EQ(image.image_url, "https://example.test/x.png");
    EXPECT_EQ(image.input_tokens, 0);
    EXPECT_EQ(image.total_tokens, 8);

    EXPECT_TRUE(standard.draw_json_parse(R"({"data":[null]})").image_url.empty());
}

// 带工具调用时 content 为 null 是常见写法：工具调用不能跟着丢
TEST(OpenAIChatParseTest, NullContentKeepsToolCallsAndSkipsMalformedOnes)
{
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard standard(network);

    const ChatResponse response = standard.chat_json_parse(R"({
        "error": null,
        "choices": [{"finish_reason": "tool_calls", "message": {"role": "assistant", "content": null, "tool_calls": [
            {"id": "call_1", "function": {"name": "web_search", "arguments": "{\"query\":\"天气\"}"}},
            null,
            "坏的一项",
            {"id": null, "function": {"name": "get_time", "arguments": null}}
        ]}}],
        "usage": {"prompt_tokens": 5, "completion_tokens": null, "total_tokens": 9}
    })");

    EXPECT_EQ(response.code, 0);
    EXPECT_TRUE(response.error_message.empty());
    EXPECT_TRUE(response.content.empty());
    EXPECT_EQ(response.finish_reason, "tool_calls");
    ASSERT_EQ(response.tool_calls.size(), 2u);
    EXPECT_EQ(response.tool_calls[0].id, "call_1");
    EXPECT_EQ(response.tool_calls[0].name, "web_search");
    EXPECT_EQ(response.tool_calls[0].arguments, R"({"query":"天气"})");
    EXPECT_EQ(response.tool_calls[1].id, "");
    EXPECT_EQ(response.tool_calls[1].name, "get_time");
    EXPECT_EQ(response.tool_calls[1].arguments, "{}") << "空串解析不了，下游会抛";
    EXPECT_EQ(response.input_tokens, 5);
    EXPECT_EQ(response.output_tokens, 0);
    EXPECT_EQ(response.total_tokens, 9);

    // 正文照常：finish_reason 为 null 不影响
    const ChatResponse text = standard.chat_json_parse(
        R"({"choices":[{"finish_reason":null,"message":{"content":"你好","tool_calls":null}}],"usage":null})");
    EXPECT_EQ(text.content, "你好");
    EXPECT_TRUE(text.finish_reason.empty());
    EXPECT_TRUE(text.tool_calls.empty());
}

// 有的网关把 arguments 直接写成对象：工具拿到的仍是真实参数；数字这类读不成参数的按空参数，没写仍是空串
TEST(OpenAIChatParseTest, StructuredToolArgumentsKeepTheirContent)
{
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard standard(network);
    const ChatResponse response = standard.chat_json_parse(R"({"choices":[{"message":{"content":null,"tool_calls":[
        {"id":"1","function":{"name":"web_search","arguments":{"query":"天气","days":3}}},
        {"id":"2","function":{"name":"web_search","arguments":["天气"]}},
        {"id":"3","function":{"name":"web_search","arguments":5}},
        {"id":"4","function":{"name":"web_search"}}]}}]})");
    ASSERT_EQ(response.tool_calls.size(), 4u);
    EXPECT_EQ(nlohmann::json::parse(response.tool_calls[0].arguments),
              nlohmann::json({{"query", "天气"}, {"days", 3}}));
    EXPECT_EQ(response.tool_calls[1].arguments, R"(["天气"])");
    EXPECT_EQ(response.tool_calls[2].arguments, "{}");
    EXPECT_EQ(response.tool_calls[3].arguments, "");
}

// 视觉响应正常时也常带 "refusal": null
TEST(OpenAIVisionParseTest, NullRefusalKeepsTheDescription)
{
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard standard(network);
    const VisionResponse response = standard.vision_json_parse(
        R"({"error":null,"choices":[{"finish_reason":"stop","message":{"content":"一只猫","refusal":null}}]})");
    EXPECT_EQ(response.content, "一只猫");
    EXPECT_EQ(response.finish_reason, "stop");
    EXPECT_TRUE(response.refusal.empty());
    EXPECT_TRUE(response.error_message.empty());
}

// Issue #25：合法的 JSON 里没有回复，是失败；上游的文字不进正文，也不进给人看的错误说明
TEST(OpenAIChatParseTest, MissingChoicesIsAFailureThatRevealsNothingFromUpstream)
{
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard standard(network);
    for (const char *body : {R"({"message":"账户 acct-1 欠费"})", R"({"choices":null,"msg":"账户 acct-1 欠费"})",
                             R"({"choices":[],"msg":"账户 acct-1 欠费"})", R"({"choices":"账户 acct-1 欠费"})", "{}"})
    {
        const ChatResponse chat = standard.chat_json_parse(body);
        EXPECT_EQ(chat.code, 502) << body;
        EXPECT_TRUE(chat.content.empty()) << body;
        EXPECT_EQ(chat.error_message, "模型服务的返回里没有回复内容，请稍后重试。") << body;
    }

    // choices 在、只是正文为空（如被内容过滤）：不是这种失败，结束原因照常交出去
    const ChatResponse filtered = standard.chat_json_parse(
        R"({"choices":[{"finish_reason":"content_filter","message":{"content":""}}]})");
    EXPECT_EQ(filtered.code, 0);
    EXPECT_TRUE(filtered.error_message.empty());
    EXPECT_EQ(filtered.finish_reason, "content_filter");
}

// Issue #43：思考过程前面有空白也要去掉；没有思考过程的回复只去掉开头的换行，其余一字不动
TEST(ThinkingTextTest, RemovesOnlyTheLeadingThinkingAndLeadingNewlines)
{
    EXPECT_EQ(withoutThinking("<think>想一想</think>\n\n你好"), "你好");
    EXPECT_EQ(withoutThinking("\n<think>想一想</think>\n你好"), "你好");
    EXPECT_EQ(withoutThinking(" \r\n\t<think>想\n一想</think>你好"), "你好");
    EXPECT_EQ(withoutThinking("<think></think>"), "");

    for (const char *untouched : {"你好\n", " 你好", "\t\n你好", "<b>你好</b>", "说说 <think>标签</think>", ""})
        EXPECT_EQ(withoutThinking(untouched), untouched);
    EXPECT_EQ(withoutThinking("\n\n你好\n"), "你好\n");
    EXPECT_EQ(withoutThinking("\n\n"), "");

    EXPECT_EQ(withoutThinking("\n<think>想到一半"), "<think>想到一半") << "没有结尾标记：原样留着";
}

TEST(ThinkingTextTest, BothAdaptersRemoveThinkingFromChatReplies)
{
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network);
    AnthropicStandard anthropic(network);
    EXPECT_EQ(openAI.chat_json_parse(R"({"choices":[{"message":{"content":"\n<think>想一想</think>\n你好"}}]})").content,
              "你好");
    EXPECT_EQ(anthropic.chat_json_parse(R"({"content":[{"type":"text","text":"\n<think>想一想</think>\n你好"}]})").content,
              "你好");
}

// 整份不是 JSON 对象：是失败，不是空响应，也不把提示文字塞进正文
TEST(OpenAIMalformedBodyTest, NonObjectBodiesAreExplicitFailures)
{
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard standard(network);
    for (const char *body : {"<html>502</html>", R"({"choices":[{"mess)", "[]", "null", "\"文本\""})
    {
        const ChatResponse chat = standard.chat_json_parse(body);
        EXPECT_EQ(chat.code, 502) << body;
        EXPECT_FALSE(chat.error_message.empty()) << body;
        EXPECT_TRUE(chat.content.empty()) << body;

        const VisionResponse vision = standard.vision_json_parse(body);
        EXPECT_EQ(vision.code, 502) << body;
        EXPECT_FALSE(vision.error_message.empty()) << body;
        EXPECT_TRUE(vision.content.empty()) << body;

        const ImageResponse image = standard.draw_json_parse(body);
        EXPECT_EQ(image.code, 502) << body;
        EXPECT_FALSE(image.error_message.empty()) << body;
    }
}
