#include "AnthropicStandard.h"
#include "../ChatPayloadBuilder.h"
#include "../ImageMimeType.h"
#include "../ModelHttp.h"
#include "../ResponseBody.h"
#include "../ThinkingText.h"
#include "../Log/Log.h"
#include "../../utils/CurlRequestControl.h"
#include "../../utils/JsonRead.h"
#include "../../Library/nlohmann/json.hpp"
#include <string>
#include <utility>
#include <vector>

static constexpr const char *ANTHROPIC_VERSION = "2023-06-01";
static constexpr int DEFAULT_MAX_TOKENS = 4096;

namespace
{
// Anthropic 鉴权：x-api-key + anthropic-version，不是 Bearer
std::vector<std::string> authHeaders(const std::string &apiKey)
{
    return {"x-api-key: " + apiKey, std::string("anthropic-version: ") + ANTHROPIC_VERSION};
}

// stop_reason 里调用方会判断的几种换成统一的写法（约定见 Port/LLMPort.h），
// 其余（end_turn、stop_sequence……）原样给出
std::string unifiedFinishReason(const std::string &stopReason)
{
    if (stopReason == "tool_use")
        return "tool_calls";
    if (stopReason == "max_tokens" || stopReason == "model_context_window_exceeded")
        return "length";
    if (stopReason == "refusal")
        return "content_filter";
    return stopReason;
}
}

ChatResponse AnthropicStandard::request_chat(const ChatModel &model, const std::string &model_name, const ChatRequest &request)
{
    ChatResponse deserialize_result;
    if (CurlRequestControl::cancellationRequested(running))
    {
        deserialize_result.cancelled = true;
        return deserialize_result;
    }

    nlohmann::json payload_json = ChatPayloadBuilder::anthropic(
        model_name, request, DEFAULT_MAX_TOKENS);
    const bool multimodalRequest = ChatPayloadBuilder::imageCount(request) > 0;
    std::string payload = payload_json.dump();
    LOG_DEBUG("发送模型请求：消息数 " + std::to_string(request.history.size()) +
              "，图片数 " + std::to_string(ChatPayloadBuilder::imageCount(request)));

    const model_http::Reply reply = model_http::postJson(model, authHeaders, payload, network.get()->proxy,
                                                         running, request.timeout_ms);
    if (CurlRequestControl::cancellationRequested(running))
    {
        deserialize_result.cancelled = true;
        return deserialize_result;
    }
    LOG_DEBUG("返回的原始消息：" + reply.body);

    deserialize_result = this->chat_json_parse(reply.body);
    response_body::applyHttpStatus(deserialize_result, reply.status);
    deserialize_result.multimodal_unsupported = multimodalRequest &&
        ChatPayloadBuilder::explicitlyRejectsMultimodal(reply.status, reply.body);
    return deserialize_result;
}

VisionResponse AnthropicStandard::request_vision(const ChatModel &model, const std::string &model_name, const std::string &prompt, const std::string &base64)
{
    if (CurlRequestControl::cancellationRequested(running))
    {
        VisionResponse response;
        response.cancelled = true;
        return response;
    }
    nlohmann::json image_source;
    image_source["type"] = "base64";
    image_source["media_type"] = image_mime::fromBase64(base64);
    image_source["data"] = base64;

    nlohmann::json content = nlohmann::json::array();
    content.push_back({{"type", "image"}, {"source", image_source}});
    content.push_back({{"type", "text"}, {"text", prompt}});

    nlohmann::json messages = nlohmann::json::array();
    messages.push_back({{"role", "user"}, {"content", content}});

    nlohmann::json payload_json;
    payload_json["model"] = model_name;
    payload_json["max_tokens"] = DEFAULT_MAX_TOKENS;
    payload_json["messages"] = messages;
    std::string payload = payload_json.dump();

    const model_http::Reply reply =
        model_http::postJson(model, authHeaders, payload, network.get()->proxy, running);
    if (CurlRequestControl::cancellationRequested(running))
    {
        VisionResponse response;
        response.cancelled = true;
        return response;
    }
    LOG_DEBUG("返回的原始消息：" + reply.body);

    VisionResponse deserialize_result = this->vision_json_parse(reply.body);
    response_body::applyHttpStatus(deserialize_result, reply.status);
    return deserialize_result;
}

ImageResponse AnthropicStandard::request_image(const ChatModel &model, const std::string &model_name, const std::string &prompt)
{
    if (CurlRequestControl::cancellationRequested(running))
    {
        ImageResponse response;
        response.cancelled = true;
        return response;
    }
    // Anthropic 原生 API 不支持图像生成
    ImageResponse response;
    response.code = -1;
    response.error_message = "Anthropic API 不支持图像生成，请改用 OpenAI 标准的图像接口";
    LOG_WARNING("调用 AnthropicStandard::request_image 但 Anthropic 不支持图像生成");
    return response;
}

ChatResponse AnthropicStandard::chat_json_parse(const std::string &response)
{
    if (response.empty())
    {
        return {};
    }
    try
    {
        const nlohmann::json json_data = response_body::parseObject(response);
        ChatResponse responseFormat;

        // Anthropic 错误：{"type":"error","error":{"type":"...","message":"..."}}
        const nlohmann::json *error = json_read::member(json_data, "error");
        if (error != nullptr && error->is_object())
        {
            responseFormat.error_message = json_read::valueOr(*error, "message", "");
            return responseFormat;
        }

        // content 是 block 数组：[{type:"text", text:"..."}, {type:"tool_use", ...}]
        const nlohmann::json *content = json_read::member(json_data, "content");
        if (content != nullptr && content->is_array())
        {
            std::string text;
            for (const auto &block : *content)
            {
                if (!block.is_object())
                    continue;
                const std::string type = json_read::valueOr(block, "type", "");
                if (type == "text")
                {
                    text += json_read::valueOr(block, "text", "");
                }
                else if (type == "tool_use")
                {
                    ResponseToolCall call;
                    call.id = json_read::valueOr(block, "id", "");
                    call.name = json_read::valueOr(block, "name", "");
                    const nlohmann::json *input = json_read::member(block, "input");
                    call.arguments = input != nullptr ? input->dump() : "{}";
                    responseFormat.tool_calls.push_back(std::move(call));
                }
            }
            responseFormat.content = withoutThinking(std::move(text));
        }
        else
        {
            return response_body::missingReply<ChatResponse>(json_data);
        }

        responseFormat.finish_reason = unifiedFinishReason(json_read::valueOr(json_data, "stop_reason", ""));

        if (const nlohmann::json *usage = json_read::member(json_data, "usage"))
        {
            responseFormat.input_tokens = json_read::valueOr(*usage, "input_tokens", 0);
            responseFormat.output_tokens = json_read::valueOr(*usage, "output_tokens", 0);
            // Anthropic 不返回 total，自己加
            responseFormat.total_tokens = responseFormat.input_tokens + responseFormat.output_tokens;
        }

        return responseFormat;
    }
    catch (const std::exception &e)
    {
        LOG_ERROR("JSON解析错误，错误内容：" + std::string(e.what()));
        return response_body::malformed<ChatResponse>();
    }
}

VisionResponse AnthropicStandard::vision_json_parse(const std::string &response)
{
    VisionResponse responseFormat;
    if (response.empty())
    {
        return responseFormat;
    }
    try
    {
        const nlohmann::json json_data = response_body::parseObject(response);

        const nlohmann::json *error = json_read::member(json_data, "error");
        if (error != nullptr && error->is_object())
        {
            responseFormat.error_message = json_read::valueOr(*error, "message", "");
            return responseFormat;
        }

        const nlohmann::json *content = json_read::member(json_data, "content");
        if (content != nullptr && content->is_array())
        {
            std::string text;
            for (const auto &block : *content)
            {
                if (block.is_object() && json_read::valueOr(block, "type", "") == "text")
                {
                    text += json_read::valueOr(block, "text", "");
                }
            }
            responseFormat.content = text;
        }

        responseFormat.finish_reason = json_read::valueOr(json_data, "stop_reason", "");

        if (const nlohmann::json *usage = json_read::member(json_data, "usage"))
        {
            responseFormat.input_tokens = json_read::valueOr(*usage, "input_tokens", 0);
            responseFormat.output_tokens = json_read::valueOr(*usage, "output_tokens", 0);
            responseFormat.total_tokens = responseFormat.input_tokens + responseFormat.output_tokens;
        }
    }
    catch (const std::exception &e)
    {
        LOG_ERROR("返回的内容不是有效的Json对象。详细：" + std::string(e.what()));
        return response_body::malformed<VisionResponse>();
    }
    return responseFormat;
}
