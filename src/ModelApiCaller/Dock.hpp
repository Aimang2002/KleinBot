#ifndef DOCK_H
#define DOCK_H

#include "OpenAIStandard/OpenAIStandard.h"
#include "AnthropicStandard/AnthropicStandard.h"
#include "../Message/Person.hpp"
#include "../Port/ChatResponse.h"
#include "../Port/VisionResponse.h"
#include "../Port/ImageResponse.h"
#include "../Port/LLMPort.h"
#include "../Log/Log.h"
#include "DockOptions.h"
#include "EndpointChatModel.h"
#include <atomic>
#include <string>
#include <memory>
#include <unordered_map>
#include <utility>

class Dock
{
public:
    // network：组合根的活值（ADR-023）。两个适配器各自持引用，每次请求开头取一次代理
    explicit Dock(const Live<DockOptions> &network, const std::atomic<bool> *running = nullptr)
    {
        this->registryLLM.emplace("OpenAI", std::make_unique<OpenAIStandard>(network, running));
        this->registryLLM.emplace("Anthropic", std::make_unique<AnthropicStandard>(network, running));
    }

    ChatResponse RequestChat(const ChatModel &model, const std::string &model_name, const ChatRequest &request)
    {
        ChatResponse response;
        auto LLM = this->registryLLM.find(model.api_standard);
        if (LLM == this->registryLLM.end())
        {
            LOG_ERROR("错误的API规范");
            response.code = -1;
            response.error_message = "你的服务API规范为：" + model.api_standard + "，当前并未支持";
            return response;
        }
        response = LLM->second->request_chat(model, model_name, request);
        return response;
    }

    VisionResponse RequestVision(const ChatModel &model, const std::string &model_name, const std::string &prompt, const std::string &base64)
    {
        VisionResponse response;
        auto LLM = this->registryLLM.find(model.api_standard);
        if (LLM == this->registryLLM.end())
        {
            LOG_ERROR("错误的API规范");
            response.code = -1;
            response.error_message = "你的服务API规范为：" + model.api_standard + "，当前并未支持";
            return response;
        }
        response = LLM->second->request_vision(model, model_name, prompt, base64);
        return response;
    }

    ImageResponse RequestDraw(const ChatModel &model, const std::string &model_name, const std::string &prompt)
    {
        ImageResponse response;
        auto LLM = this->registryLLM.find(model.api_standard);
        if (LLM == this->registryLLM.end())
        {
            LOG_ERROR("错误的API规范");
            response.code = -1;
            response.error_message = "你的服务API规范为：" + model.api_standard + "，当前并未支持";
            return response;
        }
        response = LLM->second->request_image(model, model_name, prompt);
        return response;
    }

    // 专用端点（models.vision/drawing/worker，已经 resolveEndpoint 解析）的便捷重载：
    // 端点→ChatModel 的字段映射只在 toChatModel 一处
    ChatResponse RequestChat(const ModelEndpointOptions &endpoint, const ChatRequest &request)
    {
        return RequestChat(toChatModel(endpoint), endpoint.model, request);
    }

    VisionResponse RequestVision(const ModelEndpointOptions &endpoint, const std::string &prompt, const std::string &base64)
    {
        return RequestVision(toChatModel(endpoint), endpoint.model, prompt, base64);
    }

    ImageResponse RequestDraw(const ModelEndpointOptions &endpoint, const std::string &prompt)
    {
        return RequestDraw(toChatModel(endpoint), endpoint.model, prompt);
    }

    // 按 APIStandard 名注册（或替换）一个适配器：扩展点，也是测试注入 Fake 适配器的 seam
    void registerStandard(const std::string &name, std::unique_ptr<LLMPort> port)
    {
        this->registryLLM[name] = std::move(port);
    }

    // 析构函数
    ~Dock()
    {
    }

private:
    std::unordered_map<std::string, std::unique_ptr<LLMPort>> registryLLM;
};

#endif
