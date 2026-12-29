#ifndef TOKEN_USAGE_H
#define TOKEN_USAGE_H

/*
 * 从模型返回的 usage 里读用量，两个适配器共用。读出来的含义统一成 Port/LLMPort.h 约定的那一种：
 * input_tokens 是输入总量，cached_input_tokens 是其中命中提示词缓存的部分。
 * 用量只给统计用：字段缺失、是 null 或类型不对都按 0，不影响这次回复。
 */
#include "../utils/JsonRead.h"
#include "../../Library/nlohmann/json.hpp"

namespace token_usage
{
// OpenAI 写法的命中量。DeepSeek 走这套协议时另给一个自己的字段，两个同时出现、数值相同：只取一个，不能相加
inline int openAICachedTokens(const nlohmann::json &usage)
{
    // 有的中转站在没命中时整个 prompt_tokens_details 都不给
    const nlohmann::json *details = json_read::member(usage, "prompt_tokens_details");
    if (details != nullptr && json_read::member(*details, "cached_tokens") != nullptr)
        return json_read::valueOr(*details, "cached_tokens", 0);
    return json_read::valueOr(usage, "prompt_cache_hit_tokens", 0);
}

// OpenAI 写法的 usage。prompt_tokens 已经含命中的部分
template <typename Response>
void readOpenAI(const nlohmann::json &document, Response &response)
{
    const nlohmann::json *usage = json_read::member(document, "usage");
    if (usage == nullptr)
        return;
    response.input_tokens = json_read::valueOr(*usage, "prompt_tokens", 0);
    response.output_tokens = json_read::valueOr(*usage, "completion_tokens", 0);
    response.total_tokens = json_read::valueOr(*usage, "total_tokens", 0);
    response.cached_input_tokens = openAICachedTokens(*usage);
}

// Anthropic 写法的 usage。它的 input_tokens 不含读缓存与写缓存的部分，三项加起来才是输入总量
template <typename Response>
void readAnthropic(const nlohmann::json &document, Response &response)
{
    const nlohmann::json *usage = json_read::member(document, "usage");
    if (usage == nullptr)
        return;
    const int uncachedInput = json_read::valueOr(*usage, "input_tokens", 0);
    const int cacheRead = json_read::valueOr(*usage, "cache_read_input_tokens", 0);
    const int cacheWritten = json_read::valueOr(*usage, "cache_creation_input_tokens", 0);
    response.input_tokens = uncachedInput + cacheRead + cacheWritten;
    response.cached_input_tokens = cacheRead;
    response.output_tokens = json_read::valueOr(*usage, "output_tokens", 0);
    // Anthropic 不返回 total，自己加
    response.total_tokens = response.input_tokens + response.output_tokens;
}
} // namespace token_usage

#endif // TOKEN_USAGE_H
