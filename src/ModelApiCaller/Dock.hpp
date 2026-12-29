#ifndef DOCK_H
#define DOCK_H

#include "OpenAIStandard/OpenAIStandard.h"
#include "AnthropicStandard/AnthropicStandard.h"
#include "../Port/ChatResponse.h"
#include "../Port/VisionResponse.h"
#include "../Port/ImageResponse.h"
#include "../Port/LLMPort.h"
#include "../Log/Log.h"
#include "DockOptions.h"
#include "EndpointChatModel.h"
#include "ModelHealth.h"
#include "../Port/HealthReporter.h"
#include "../Port/ModelUsageReporter.h"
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

    // 健康上报端口（组合根注入）：默认指向空对象，现有构造与调用方不必改动。
    // 传 nullptr 恢复为空对象。只在启动期设置，之后只读
    void setHealthReporter(HealthReporter *reporter)
    {
        this->healthReporter = reporter != nullptr ? reporter : &nullHealthReporter();
    }

    // 用量上报端口（组合根注入），接法与健康上报相同
    void setUsageReporter(ModelUsageReporter *reporter)
    {
        this->usageReporter = reporter != nullptr ? reporter : &nullModelUsageReporter();
    }

    // 三种调用都可以带用途标签与会话标识（聊天在 ChatRequest 的 usage_label、conversation_id），
    // 只随用量上报，不交给适配器
    ChatResponse RequestChat(const ChatModel &model, const std::string &model_name, const ChatRequest &request)
    {
        ChatResponse response;
        auto LLM = this->registryLLM.find(model.api_standard);
        if (LLM == this->registryLLM.end())
        {
            LOG_ERROR("错误的API规范");
            response.code = -1;
            response.error_message = "你的服务API规范为：" + model.api_standard + "，当前并未支持";
            reportOutcome(model, model_name, request.usage_label, request.conversation_id, response);
            return response;
        }
        response = LLM->second->request_chat(model, model_name, request);
        // 调用方给的短超时到点掐掉是预期内的快速失败，与 cancelled 一样不报给健康汇总（用量照样记一次失败）
        reportOutcome(model, model_name, request.usage_label, request.conversation_id, response,
                      model_health::isExpectedLocalTimeout(request, response));
        return response;
    }

    VisionResponse RequestVision(const ChatModel &model, const std::string &model_name, const std::string &prompt, const std::string &base64,
                                 const std::string &usageLabel = {}, const std::string &conversationId = {})
    {
        VisionResponse response;
        auto LLM = this->registryLLM.find(model.api_standard);
        if (LLM == this->registryLLM.end())
        {
            LOG_ERROR("错误的API规范");
            response.code = -1;
            response.error_message = "你的服务API规范为：" + model.api_standard + "，当前并未支持";
            reportOutcome(model, model_name, usageLabel, conversationId, response);
            return response;
        }
        response = LLM->second->request_vision(model, model_name, prompt, base64);
        reportOutcome(model, model_name, usageLabel, conversationId, response);
        return response;
    }

    ImageResponse RequestDraw(const ChatModel &model, const std::string &model_name, const std::string &prompt,
                              const std::string &usageLabel = {}, const std::string &conversationId = {})
    {
        ImageResponse response;
        auto LLM = this->registryLLM.find(model.api_standard);
        if (LLM == this->registryLLM.end())
        {
            LOG_ERROR("错误的API规范");
            response.code = -1;
            response.error_message = "你的服务API规范为：" + model.api_standard + "，当前并未支持";
            reportOutcome(model, model_name, usageLabel, conversationId, response);
            return response;
        }
        response = LLM->second->request_image(model, model_name, prompt);
        reportOutcome(model, model_name, usageLabel, conversationId, response);
        return response;
    }

    // 专用端点（models.vision/drawing/worker，已经 resolveEndpoint 解析）的便捷重载：
    // 端点→ChatModel 的字段映射只在 toChatModel 一处
    ChatResponse RequestChat(const ModelEndpointOptions &endpoint, const ChatRequest &request)
    {
        return RequestChat(toChatModel(endpoint), endpoint.model, request);
    }

    VisionResponse RequestVision(const ModelEndpointOptions &endpoint, const std::string &prompt, const std::string &base64,
                                 const std::string &usageLabel = {}, const std::string &conversationId = {})
    {
        return RequestVision(toChatModel(endpoint), endpoint.model, prompt, base64, usageLabel, conversationId);
    }

    ImageResponse RequestDraw(const ModelEndpointOptions &endpoint, const std::string &prompt,
                              const std::string &usageLabel = {}, const std::string &conversationId = {})
    {
        return RequestDraw(toChatModel(endpoint), endpoint.model, prompt, usageLabel, conversationId);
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
    // 三个 Response 类型各自有 code/cancelled/error_message，字段名相同、类型不同，
    // 用模板收在一处，免得三次上报各写一遍
    template <typename Response>
    // model.source 一并上报：同名模型可能来自不同的配置，警报要指到真正要改的那一处
    void reportOutcome(const ChatModel &model, const std::string &model_name,
                       const std::string &usageLabel, const std::string &conversationId, const Response &response,
                       bool expectedLocalTimeout = false)
    {
        model_health::reportCallResult(*this->healthReporter, model_name, response.code,
                                       response.cancelled, response.error_message,
                                       expectedLocalTimeout, model.source);
        reportUsage(model_name, usageLabel, conversationId, response);
    }

    // 取消的调用不记：没有结果，也不算失败
    template <typename Response>
    void reportUsage(const std::string &model_name, const std::string &usageLabel,
                     const std::string &conversationId, const Response &response)
    {
        if (response.cancelled)
            return;
        try
        {
            ModelUsage usage;
            usage.model = model_name;
            usage.label = usageLabel;
            usage.conversation_id = conversationId;
            usage.ok = response.code == 200;
            usage.input_tokens = response.input_tokens;
            usage.cached_input_tokens = response.cached_input_tokens;
            usage.output_tokens = response.output_tokens;
            this->usageReporter->report(usage);
        }
        catch (...)
        {
            // 统计是旁路：记不上也不能丢掉已经拿到的回复。这里也不记日志，内存不足时记日志同样会抛
        }
    }

    std::unordered_map<std::string, std::unique_ptr<LLMPort>> registryLLM;
    HealthReporter *healthReporter = &nullHealthReporter();
    ModelUsageReporter *usageReporter = &nullModelUsageReporter();
};

#endif
