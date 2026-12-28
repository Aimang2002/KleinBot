#include "OpenAIStandard.h"
#include "../ChatPayloadBuilder.h"
#include "../ModelHttp.h"
#include "../ResponseBody.h"
#include "../Log/Log.h"
#include "../../utils/CurlRequestControl.h"
#include "../../utils/JsonRead.h"
#include "../../Library/nlohmann/json.hpp"
#include <string>
#include <vector>

namespace
{
std::vector<std::string> authHeaders(const std::string &apiKey)
{
    return {"Authorization: Bearer " + apiKey};
}

// 工具参数按约定是一段 JSON 文本，有的网关直接给对象或数组：写成文本，真实参数不丢。
// null 或别的类型按空参数，不给空串——空串不是合法 JSON，下游解析时会抛；没写这个键仍是空串
std::string argumentsText(const nlohmann::json &function)
{
    if (!function.contains("arguments"))
        return {};
    const nlohmann::json &arguments = function["arguments"];
    return arguments.is_structured() ? arguments.dump() : json_read::valueOr(function, "arguments", "{}");
}
}

ChatResponse OpenAIStandard::request_chat(const ChatModel &model, const std::string &model_name, const ChatRequest &request)
{
    if (CurlRequestControl::cancellationRequested(running))
    {
        ChatResponse response;
        response.cancelled = true;
        return response;
    }
    LOG_DEBUG("使用模型:" + model_name);
    // 一次请求取一次代理快照：400 降级重发也用这一份
    const Live<DockOptions>::Snapshot networkOptions = network.get();

    ChatResponse deserialize_result; // 反序列化response

    nlohmann::json payload_json = ChatPayloadBuilder::openAI(model_name, request);
    const bool multimodalRequest = ChatPayloadBuilder::imageCount(request) > 0;
    std::string payload = payload_json.dump();
    LOG_DEBUG("发送模型请求：消息数 " + std::to_string(request.history.size()) +
              "，图片数 " + std::to_string(ChatPayloadBuilder::imageCount(request)));

    // 发送请求
    model_http::Reply reply = model_http::postJson(model, authHeaders, payload, networkOptions->proxy,
                                                   running, request.timeout_ms);
    if (CurlRequestControl::cancellationRequested(running))
    {
        deserialize_result.cancelled = true;
        return deserialize_result;
    }
    if (reply.status == 400 && multimodalRequest &&
        ChatPayloadBuilder::explicitlyRejectsMultimodal(reply.status, reply.body))
    {
        deserialize_result = this->chat_json_parse(reply.body);
        deserialize_result.code = reply.status;
        deserialize_result.multimodal_unsupported = true;
        return deserialize_result;
    }
    if (reply.status == 400)
    {
        // 可能是有不支持的参数，改为不带参数的请求方式
        LOG_WARNING("400错误，改为不带参数的请求且重新请求");
        payload_json.erase("temperature");
        payload_json.erase("frequency_penalty");
        payload_json.erase("presence_penalty");
        payload = payload_json.dump();
        reply = model_http::postJson(model, authHeaders, payload, networkOptions->proxy,
                                     running, request.timeout_ms);
        if (CurlRequestControl::cancellationRequested(running))
        {
            deserialize_result.cancelled = true;
            return deserialize_result;
        }
    }

    LOG_DEBUG("返回的原始消息：" + reply.body);
    deserialize_result = this->chat_json_parse(reply.body);
    response_body::applyHttpStatus(deserialize_result, reply.status);
    deserialize_result.multimodal_unsupported = multimodalRequest &&
        ChatPayloadBuilder::explicitlyRejectsMultimodal(reply.status, reply.body);

    return deserialize_result;
}

VisionResponse OpenAIStandard::request_vision(const ChatModel &model, const std::string &model_name, const std::string &prompt, const std::string &base64)
{
    if (CurlRequestControl::cancellationRequested(running))
    {
        VisionResponse response;
        response.cancelled = true;
        return response;
    }
    nlohmann::json content = nlohmann::json::array();
    content.push_back({{"type", "text"}, {"text", prompt}});
    content.push_back({{"type", "image_url"}, {"image_url", {{"url", "data:image/jpeg;base64," + base64}}}});

    nlohmann::json messages = nlohmann::json::array();
    messages.push_back({{"role", "user"}, {"content", content}});

    nlohmann::json payload_json;
    payload_json["model"] = model_name;
    payload_json["messages"] = messages;
    std::string payload = payload_json.dump();

    // 发送请求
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

ImageResponse OpenAIStandard::request_image(const ChatModel &model, const std::string &model_name, const std::string &prompt)
{
    if (CurlRequestControl::cancellationRequested(running))
    {
        ImageResponse response;
        response.cancelled = true;
        return response;
    }
    // 构建请求体
    nlohmann::json payload_json;
    payload_json["model"] = model_name;
    payload_json["prompt"] = prompt;
    payload_json["n"] = 1;
    payload_json["quality"] = "high";
    payload_json["size"] = "1024x1024";
    // 真机 2026-10-30：中转站默认只回 url，不回 b64_json，生图一直"接口未返回具体原因"。
    // 明确要 base64；不理会的网关由 draw_json_parse 记下 url，工具侧再下载兜底
    payload_json["response_format"] = "b64_json";
    std::string payload = payload_json.dump();

    // 发送请求
    const model_http::Reply reply =
        model_http::postJson(model, authHeaders, payload, network.get()->proxy, running);
    if (CurlRequestControl::cancellationRequested(running))
    {
        ImageResponse response;
        response.cancelled = true;
        return response;
    }
    ImageResponse deserialize_result = this->draw_json_parse(reply.body);
    response_body::applyHttpStatus(deserialize_result, reply.status);
    return deserialize_result;
}

ChatResponse OpenAIStandard::chat_json_parse(const std::string &response)
{
    if (response.empty())
    {
        return {};
    }
    try
    {
        const nlohmann::json json_data = response_body::parseObject(response);
        ChatResponse responseFormat;

        // 获取错误信息（有的网关成功时也带 "error": null，不算错误）
        if (const nlohmann::json *error = json_read::member(json_data, "error"))
        {
            responseFormat.error_message = json_read::valueOr(*error, "message", "");
            return responseFormat;
        }

        const nlohmann::json *choices = json_read::member(json_data, "choices");
        if (choices != nullptr && choices->is_array() && !choices->empty())
        {
            for (const auto &choice : *choices)
            {
                const nlohmann::json *msg = json_read::member(choice, "message");
                if (msg != nullptr && msg->is_object())
                {
                    responseFormat.content = json_read::valueOr(*msg, "content", "");
                    // 过滤 <think> 内容
                    std::string &s = responseFormat.content;
                    if (s.find("<think>") == 0)
                    {
                        auto end = s.find("</think>");
                        if (end != std::string::npos)
                        {
                            s = s.erase(0, end + 8);
                        }
                    }
                    // 去除前导换行
                    while (!s.empty() && s.front() == '\n')
                    {
                        s.erase(0, 1);
                    }

                    // 解析模型的工具调用请求
                    const nlohmann::json *toolCalls = json_read::member(*msg, "tool_calls");
                    if (toolCalls != nullptr && toolCalls->is_array())
                    {
                        for (const auto &tc : *toolCalls)
                        {
                            if (!tc.is_object())
                                continue;
                            ResponseToolCall call;
                            call.id = json_read::valueOr(tc, "id", "");
                            if (const nlohmann::json *function = json_read::member(tc, "function"))
                            {
                                call.name = json_read::valueOr(*function, "name", "");
                                call.arguments = argumentsText(*function);
                            }
                            responseFormat.tool_calls.push_back(call);
                        }
                    }
                }
                responseFormat.finish_reason = json_read::valueOr(choice, "finish_reason", "");
            }
        }
        else
        {
            return response_body::missingReply<ChatResponse>(json_data);
        }

        if (const nlohmann::json *usage = json_read::member(json_data, "usage"))
        {
            responseFormat.input_tokens = json_read::valueOr(*usage, "prompt_tokens", 0);
            responseFormat.output_tokens = json_read::valueOr(*usage, "completion_tokens", 0);
            responseFormat.total_tokens = json_read::valueOr(*usage, "total_tokens", 0);
        }

        return responseFormat;
    }
    catch (const std::exception &e)
    {
        LOG_ERROR("JSON解析错误，错误内容：" + std::string(e.what()));
        return response_body::malformed<ChatResponse>();
    }
}

ImageResponse OpenAIStandard::draw_json_parse(const std::string &response)
{
    if (response.empty())
    {
        return {};
    }

    try
    {
        ImageResponse responseFormat;
        const nlohmann::json doc = response_body::parseObject(response);

        // 获取错误信息
        if (const nlohmann::json *error = json_read::member(doc, "error"))
        {
            responseFormat.error_message = json_read::valueOr(*error, "message", "");
            return responseFormat;
        }

        const nlohmann::json *data = json_read::member(doc, "data");
        if (data != nullptr && data->is_array() && !data->empty())
        {
            responseFormat.image_base64 = json_read::valueOr(data->front(), "b64_json", "");
            responseFormat.image_url = json_read::valueOr(data->front(), "url", "");
            std::string prefix = responseFormat.image_base64.substr(0, 22);
            if (prefix.find("data:image/png;base64,") != std::string::npos)
            {
                responseFormat.image_base64 = responseFormat.image_base64.substr(22);
            }
        }

        if (const nlohmann::json *usage = json_read::member(doc, "usage"))
        {
            responseFormat.input_tokens = json_read::valueOr(*usage, "input_tokens", 0);
            responseFormat.output_tokens = json_read::valueOr(*usage, "output_tokens", 0);
            responseFormat.total_tokens = json_read::valueOr(*usage, "total_tokens", 0);
        }
        return responseFormat;
    }
    catch (const std::exception &e)
    {
        LOG_ERROR("Json解析失败。error：" + std::string(e.what()));
        std::cerr << e.what() << '\n';
        return response_body::malformed<ImageResponse>();
    }
}

VisionResponse OpenAIStandard::vision_json_parse(const std::string &response)
{
    VisionResponse responseFormat;
    try
    {
        const nlohmann::json doc = response_body::parseObject(response);

        // 获取错误信息
        if (const nlohmann::json *error = json_read::member(doc, "error"))
        {
            responseFormat.error_message = json_read::valueOr(*error, "message", "");
            return responseFormat;
        }

        // 获取 choices 中的内容
        const nlohmann::json *choices = json_read::member(doc, "choices");
        if (choices != nullptr && choices->is_array() && !choices->empty())
        {
            const nlohmann::json &choice = choices->front();
            responseFormat.finish_reason = json_read::valueOr(choice, "finish_reason", "");
            if (const nlohmann::json *message = json_read::member(choice, "message"))
            {
                responseFormat.content = json_read::valueOr(*message, "content", "");
                responseFormat.refusal = json_read::valueOr(*message, "refusal", "");
            }
        }

        // 获取 usage 中的内容
        if (const nlohmann::json *usage = json_read::member(doc, "usage"))
        {
            responseFormat.output_tokens = json_read::valueOr(*usage, "completion_tokens", 0);
            responseFormat.input_tokens = json_read::valueOr(*usage, "prompt_tokens", 0);
            responseFormat.total_tokens = json_read::valueOr(*usage, "total_tokens", 0);
        }
    }
    catch (const std::exception &e)
    {
        LOG_ERROR("返回的内容不是有效的Json对象。详细：" + std::string(e.what()));
        return response_body::malformed<VisionResponse>();
    }
    return responseFormat;
}
