
#ifndef OPENAI_STANDARD_H
#define OPENAI_STANDARD_H

#include "../../Port/ChatResponse.h"
#include "../../Port/ImageResponse.h"
#include "../../Port/VisionResponse.h"
#include "../../Port/LLMPort.h"
#include "../../Port/ChatRequest.h"
#include "../../utils/Live.h"
#include "../DockOptions.h"
#include <atomic>
#include <cstddef>
#include <curl/curl.h>
#include <string>
#include <utility>

// OpenAIStandard类
class OpenAIStandard : public LLMPort
{
public:
    // network：组合根的活值（ADR-023），每次请求开头取一次代理，network.proxy 改了下一次请求即用新代理
    explicit OpenAIStandard(const Live<DockOptions> &network, const std::atomic<bool> *running = nullptr)
        : network(network), running(running) {}
    ChatResponse request_chat(const ChatModel &model, const std::string &model_name, const ChatRequest &request) override;

    VisionResponse request_vision(const ChatModel &model, const std::string &model_name, const std::string &prompt, const std::string &base64) override;

    ImageResponse request_image(const ChatModel &model, const std::string &model_name, const std::string &prompt) override;

    // 响应解析（公开便于单测）。整份不是 JSON 对象、或聊天的返回里没有回复时，
    // 返回码为本地的 502，见 ModelApiCaller/ResponseBody.h
    ChatResponse chat_json_parse(const std::string &response);
    VisionResponse vision_json_parse(const std::string &response);
    // 生图：data[0].b64_json 优先，只有 url 时记到 image_url
    ImageResponse draw_json_parse(const std::string &response);

private:
    // proxy：本次请求开头取到的代理（空 = 直连）；timeoutMs：0 = CurlRequestControl 默认超时
    std::pair<std::string, long> http_post(const std::string &proxy, const std::string &url,
                                           const std::string &api_key, const std::string &payload,
                                           long timeoutMs = 0);

    // 回调函数
    static size_t write_callback_chat(char *ptr, size_t size, size_t nmemb, void *userdata);

    // API和端点修正
    std::string filterNonNormalChars(std::string str);

    // Response json 合法性验证
    //  std::string ResponseJsonVerify(std::string str, std::string sub = "}}");

private:
    const Live<DockOptions> &network;
    const std::atomic<bool> *running;
};

#endif // OPENAI_STANDARD_H
