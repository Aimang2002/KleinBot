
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
#include <string>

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
    const Live<DockOptions> &network;
    const std::atomic<bool> *running;
};

#endif // OPENAI_STANDARD_H
