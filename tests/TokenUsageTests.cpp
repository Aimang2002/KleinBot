#include <gtest/gtest.h>

#include "ModelApiCaller/AnthropicStandard/AnthropicStandard.h"
#include "ModelApiCaller/OpenAIStandard/OpenAIStandard.h"

#include <string>

// 两个适配器从返回里读用量：各家写法换算成 Port/LLMPort.h 约定的同一种含义
namespace
{
std::string openAiBody(const std::string &usage)
{
    return R"({"choices":[{"finish_reason":"stop","message":{"content":"好"}}],"usage":)" + usage + "}";
}

std::string anthropicBody(const std::string &usage)
{
    return R"({"content":[{"type":"text","text":"好"}],"stop_reason":"end_turn","usage":)" + usage + "}";
}

class TokenUsageTest : public ::testing::Test
{
protected:
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAi{network};
    AnthropicStandard anthropic{network};
};
} // namespace

TEST_F(TokenUsageTest, OpenAiCachedTokensArePartOfTheInput)
{
    const std::string body = openAiBody(
        R"({"prompt_tokens":2776,"completion_tokens":12,"total_tokens":2788,"prompt_tokens_details":{"cached_tokens":2432}})");

    const ChatResponse chat = openAi.chat_json_parse(body);
    EXPECT_EQ(chat.input_tokens, 2776);
    EXPECT_EQ(chat.cached_input_tokens, 2432);
    EXPECT_EQ(chat.output_tokens, 12);
    EXPECT_EQ(chat.total_tokens, 2788);

    const VisionResponse vision = openAi.vision_json_parse(body);
    EXPECT_EQ(vision.input_tokens, 2776);
    EXPECT_EQ(vision.cached_input_tokens, 2432);
    EXPECT_EQ(vision.output_tokens, 12);
    EXPECT_EQ(vision.total_tokens, 2788);
}

TEST_F(TokenUsageTest, DeepSeekHitTokensAreReadAsCached)
{
    const ChatResponse chat = openAi.chat_json_parse(openAiBody(
        R"({"prompt_tokens":100,"completion_tokens":5,"total_tokens":105,"prompt_cache_hit_tokens":64,"prompt_cache_miss_tokens":36})"));
    EXPECT_EQ(chat.input_tokens, 100);
    EXPECT_EQ(chat.cached_input_tokens, 64);
}

// DeepSeek 走 OpenAI 协议时两种写法同时出现、数值相同：只算一次
TEST_F(TokenUsageTest, HitTokensGivenInBothFormsAreCountedOnce)
{
    const ChatResponse hit = openAi.chat_json_parse(openAiBody(
        R"({"prompt_tokens":2315,"completion_tokens":2,"total_tokens":2317,)"
        R"("prompt_tokens_details":{"cached_tokens":2176},"completion_tokens_details":{"reasoning_tokens":0},)"
        R"("prompt_cache_hit_tokens":2176,"prompt_cache_miss_tokens":139})"));
    EXPECT_EQ(hit.input_tokens, 2315);
    EXPECT_EQ(hit.cached_input_tokens, 2176);
    EXPECT_EQ(hit.output_tokens, 2);

    const ChatResponse miss = openAi.chat_json_parse(openAiBody(
        R"({"prompt_tokens":2315,"prompt_tokens_details":{"cached_tokens":0},)"
        R"("prompt_cache_hit_tokens":0,"prompt_cache_miss_tokens":2315})"));
    EXPECT_EQ(miss.cached_input_tokens, 0);

    // 两处不一致时以 prompt_tokens_details 为准
    const ChatResponse differing = openAi.chat_json_parse(openAiBody(
        R"({"prompt_tokens":100,"prompt_tokens_details":{"cached_tokens":0},"prompt_cache_hit_tokens":64})"));
    EXPECT_EQ(differing.cached_input_tokens, 0);
}

TEST_F(TokenUsageTest, AnthropicInputIsTheSumOfItsThreeParts)
{
    const std::string body = anthropicBody(
        R"({"input_tokens":10,"cache_read_input_tokens":300,"cache_creation_input_tokens":40,"output_tokens":7})");

    const ChatResponse chat = anthropic.chat_json_parse(body);
    EXPECT_EQ(chat.input_tokens, 350);
    EXPECT_EQ(chat.cached_input_tokens, 300);
    EXPECT_EQ(chat.output_tokens, 7);
    EXPECT_EQ(chat.total_tokens, 357);

    const VisionResponse vision = anthropic.vision_json_parse(body);
    EXPECT_EQ(vision.input_tokens, 350);
    EXPECT_EQ(vision.cached_input_tokens, 300);
    EXPECT_EQ(vision.output_tokens, 7);
    EXPECT_EQ(vision.total_tokens, 357);
}

// 没命中时有的中转站整个 prompt_tokens_details 都不给
TEST_F(TokenUsageTest, MissingCacheFieldsMeanNothingWasCached)
{
    const ChatResponse openAiChat = openAi.chat_json_parse(
        openAiBody(R"({"prompt_tokens":2776,"completion_tokens":12,"total_tokens":2788})"));
    EXPECT_EQ(openAiChat.input_tokens, 2776);
    EXPECT_EQ(openAiChat.cached_input_tokens, 0);

    const ChatResponse anthropicChat =
        anthropic.chat_json_parse(anthropicBody(R"({"input_tokens":10,"output_tokens":7})"));
    EXPECT_EQ(anthropicChat.input_tokens, 10);
    EXPECT_EQ(anthropicChat.cached_input_tokens, 0);
    EXPECT_EQ(anthropicChat.total_tokens, 17);
}

// 用量只给统计用：字段坏了按 0，回复照收
TEST_F(TokenUsageTest, NullOrMistypedFieldsCountAsZeroAndKeepTheReply)
{
    for (const char *usage : {"null", R"("坏的")", "[]",
                              R"({"prompt_tokens":"多","prompt_tokens_details":null})",
                              R"({"prompt_tokens":null,"prompt_tokens_details":"坏的","prompt_cache_hit_tokens":[]})",
                              R"({"prompt_tokens_details":{"cached_tokens":null}})",
                              R"({"prompt_tokens_details":{"cached_tokens":"多"}})"})
    {
        const ChatResponse chat = openAi.chat_json_parse(openAiBody(usage));
        EXPECT_EQ(chat.content, "好") << usage;
        EXPECT_EQ(chat.input_tokens, 0) << usage;
        EXPECT_EQ(chat.cached_input_tokens, 0) << usage;
    }
    for (const char *usage : {"null", R"("坏的")", "[]",
                              R"({"input_tokens":null,"cache_read_input_tokens":null,"cache_creation_input_tokens":"多"})"})
    {
        const ChatResponse chat = anthropic.chat_json_parse(anthropicBody(usage));
        EXPECT_EQ(chat.content, "好") << usage;
        EXPECT_EQ(chat.input_tokens, 0) << usage;
        EXPECT_EQ(chat.cached_input_tokens, 0) << usage;
    }

    // 只坏了一项时，其余几项照算
    const ChatResponse partly = anthropic.chat_json_parse(
        anthropicBody(R"({"input_tokens":10,"cache_read_input_tokens":300,"cache_creation_input_tokens":null})"));
    EXPECT_EQ(partly.input_tokens, 310);
    EXPECT_EQ(partly.cached_input_tokens, 300);
}
