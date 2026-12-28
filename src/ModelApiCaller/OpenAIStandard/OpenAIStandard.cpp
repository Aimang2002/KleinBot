#include "OpenAIStandard.h"
#include "../ChatPayloadBuilder.h"
#include "../ResponseBody.h"
#include "../Log/Log.h"
#include "../../utils/CurlRequestControl.h"
#include "../../utils/JsonRead.h"
#include "../../Library/nlohmann/json.hpp"
#include <chrono>
#include <thread>
#include <vector>
#include <unistd.h>
#include <string>

namespace
{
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
    std::pair<std::string, long> p = this->http_post(networkOptions->proxy, model.endpoint,
                                                     model.api_key, payload, request.timeout_ms);
    if (CurlRequestControl::cancellationRequested(running))
    {
        deserialize_result.cancelled = true;
        return deserialize_result;
    }
    if (p.second == 400 && multimodalRequest &&
        ChatPayloadBuilder::explicitlyRejectsMultimodal(p.second, p.first))
    {
        deserialize_result = this->chat_json_parse(p.first);
        deserialize_result.code = p.second;
        deserialize_result.multimodal_unsupported = true;
        return deserialize_result;
    }
    if (p.second == 400)
    {
        // 可能是有不支持的参数，改为不带参数的请求方式
        LOG_WARNING("400错误，改为不带参数的请求且重新请求");
        payload_json.erase("temperature");
        payload_json.erase("frequency_penalty");
        payload_json.erase("presence_penalty");
        payload = payload_json.dump();
        p = this->http_post(networkOptions->proxy, model.endpoint, model.api_key, payload,
                            request.timeout_ms);
        if (CurlRequestControl::cancellationRequested(running))
        {
            deserialize_result.cancelled = true;
            return deserialize_result;
        }
    }

    LOG_DEBUG("返回的原始消息：" + p.first);
    deserialize_result = this->chat_json_parse(p.first);
    response_body::applyHttpStatus(deserialize_result, p.second);
    deserialize_result.multimodal_unsupported = multimodalRequest &&
        ChatPayloadBuilder::explicitlyRejectsMultimodal(p.second, p.first);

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
    std::pair<std::string, long> p =
        this->http_post(network.get()->proxy, model.endpoint, model.api_key, payload);
    if (CurlRequestControl::cancellationRequested(running))
    {
        VisionResponse response;
        response.cancelled = true;
        return response;
    }
    LOG_DEBUG("返回的原始消息：" + p.first);
    VisionResponse deserialize_result = this->vision_json_parse(p.first);
    response_body::applyHttpStatus(deserialize_result, p.second);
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
    std::pair<std::string, long> p =
        this->http_post(network.get()->proxy, model.endpoint, model.api_key, payload);
    if (CurlRequestControl::cancellationRequested(running))
    {
        ImageResponse response;
        response.cancelled = true;
        return response;
    }
    ImageResponse deserialize_result = this->draw_json_parse(p.first);
    response_body::applyHttpStatus(deserialize_result, p.second);
    return deserialize_result;
}

std::pair<std::string, long> OpenAIStandard::http_post(const std::string &proxy, const std::string &url,
                                                       const std::string &api_key, const std::string &payload,
                                                       long timeoutMs)
{
    if (url.empty() || api_key.empty())
    {
        LOG_ERROR("endpoint 或 api_key 为空，无法发送请求");
        return {nlohmann::json{{"error", {{"message", "模型服务配置不完整，请联系管理员。"}}}}.dump(), 500};
    }
    std::string endpoint = this->filterNonNormalChars(url);
    std::string key = this->filterNonNormalChars(api_key);

    // 初始化curl
    CURL *curl;
    CURLcode res;
    curl = curl_easy_init();
    std::string response;

    if (curl)
    {
        struct curl_slist *headers = NULL;

        std::string header_auth = "Authorization: Bearer " + key;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        headers = curl_slist_append(headers, header_auth.c_str());
        curl_easy_setopt(curl, CURLOPT_URL, endpoint.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, payload.length());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback_chat);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
        const long timeout = timeoutMs > 0 ? timeoutMs : CurlRequestControl::kDefaultTimeoutMs;
        CurlRequestControl::configure(curl, running, timeout, timeout);

        // 可选 HTTP 代理：network.proxy 非空时生效（调用方在请求开头取的那一份）
        if (!proxy.empty())
        {
            curl_easy_setopt(curl, CURLOPT_PROXY, proxy.c_str());
        }

        // 执行HTTP请求
        unsigned short attempts = 5;
        long http_code = 0;
        while (attempts--)
        {
            res = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
            if (CurlRequestControl::wasCancelled(res, running))
            {
                LOG_INFO("模型请求已因程序停止而取消");
                break;
            }
            if (res != CURLE_OK)
            {
                LOG_WARNING("模型请求失败：" + std::string(curl_easy_strerror(res)));
                if (res == CURLE_OPERATION_TIMEDOUT)
                    break;
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }
            break;
        }

        if (res != CURLE_OK && !CurlRequestControl::wasCancelled(res, running))
        {
            http_code = CurlRequestControl::failureStatusCode(res);
            response = nlohmann::json{
                {"error", {{"message", CurlRequestControl::failureMessage(res)}}}
            }.dump();
        }

        // 清理资源提前：防止多路径未清理
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        return {response, http_code};
    }

    LOG_ERROR("无法创建http请求...");
    return {nlohmann::json{{"error", {{"message", "无法初始化模型网络请求。"}}}}.dump(), 503};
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

// 回调函数
size_t OpenAIStandard::write_callback_chat(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    std::string *data = static_cast<std::string *>(userdata);
    size_t newLength = size * nmemb;
    try
    {
        data->append(ptr, newLength);
    }
    catch (std::bad_alloc &e)
    {
        // 内存不足异常
        LOG_ERROR("奇怪的异常，内存不足！");
        return 0;
    }
    return newLength;
}

// API和端点修正
std::string OpenAIStandard::filterNonNormalChars(std::string str)
{
    std::string result;
    for (char c : str)
    {
        if (std::isprint(c) && !std::isspace(c))
        {
            result += c;
        }
    }
    return result;
}
