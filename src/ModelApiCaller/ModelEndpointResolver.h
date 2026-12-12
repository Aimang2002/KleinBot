#ifndef MODEL_ENDPOINT_RESOLVER_H
#define MODEL_ENDPOINT_RESOLVER_H

/*
 * 专用模型端点（models.vision / models.drawing / models.worker）的唯一解析点。
 *
 * 两种配置形态：
 *   - 全配形态：model + endpoint + api_standard (+ api_key)，直连；
 *   - 注册表形态：只填 model，端点/密钥/API 标准在调用时按名字从 ModelRegistry
 *     解析（注册表热重载即时生效）。名字未注册时原样返回（端点为空），由调用方的
 *     就绪检查（modelEndpointReadinessText）或回退逻辑处理。
 * 调用方不要冻结解析结果：需要随注册表热重载的地方持有 EndpointProvider，
 * 每次调用时取一次。
 * 配置这一半同样在调用时取（ADR-023，配置实时生效）：组合根把 LiveSettings 里的
 * 活值交给 registryEndpoint，provider 每次调用先取一份配置快照、再按注册表解析，
 * models.* 重载后下一次调用即用新值。
 * 只有组合根（main）与测试应包含本头文件：EndpointProvider / fixedEndpoint /
 * currentEndpoint 在 ModelEndpointOptions.h，toChatModel 在 EndpointChatModel.h，
 * 使用方因此不依赖 ModelRegistry。
 */
#include "ModelEndpointOptions.h"
#include "../ModelRegistry/ChatModel.h"
#include "../ModelRegistry/ModelRegistry.h"
#include "../utils/Live.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

// 注册表形态解析：endpoint 为空且 model 非空、且注册表找得到该名字时，用注册条目
// 补齐 endpoint/apiKey/apiStandard；其余情况原样返回
inline ModelEndpointOptions resolveEndpoint(const ModelEndpointOptions &configured,
                                            const ModelRegistry &registry)
{
    ModelEndpointOptions resolved = configured;
    if (resolved.endpoint.empty() && !resolved.model.empty())
    {
        if (const std::optional<ChatModel> found = registry.find(resolved.model))
        {
            resolved.endpoint = found->endpoint;
            resolved.apiKey = found->api_key;
            resolved.apiStandard = found->api_standard;
            // 地址与密钥换成了注册表那一项的，来源也跟着换，出了问题才能指到对的地方
            resolved.source = found->source;
        }
    }
    return resolved;
}

// 配置与注册表都在调用时取：每次调用先取一份配置快照，再按注册表解析。
// configured 与 registry 都必须比返回的 provider 活得久（组合根栈对象）
inline EndpointProvider registryEndpoint(const Live<ModelEndpointOptions> &configured,
                                         const ModelRegistry &registry)
{
    return [&configured, &registry]()
    { return resolveEndpoint(*configured.get(), registry); };
}

// 临时的活值活不过 provider，不许传
EndpointProvider registryEndpoint(const Live<ModelEndpointOptions> &&, const ModelRegistry &) = delete;

// 配置固定为传入的值，只有注册表那一半在调用时解析（测试与不需要配置活值的场景；产品代码
// 不再使用）；registry 必须比返回的 provider 活得久
inline EndpointProvider registryEndpoint(ModelEndpointOptions configured, const ModelRegistry &registry)
{
    return [configured = std::move(configured), &registry]()
    { return resolveEndpoint(configured, registry); };
}

// 一次解析同时给出“要调用的端点”和“记录用的模型名”，二者出自同一份输入、成对一致
// （judge 每次决策调用一次，ADR-023）：
//   preferredModel 非空且在注册表里 → 用它的注册条目，名字就是它；
//   否则用 fallback（如 models.worker）按注册表解析，名字是 fallback 的模型名；
//   fallback 也没写模型名时端点未配置，调用方（ChatService::buildOnceWith）回退默认对话模型，
//   名字取 defaultModel。
inline LabeledEndpoint resolveLabeledEndpoint(const std::string &preferredModel,
                                              const ModelEndpointOptions &fallback,
                                              const std::string &defaultModel,
                                              const ModelRegistry &registry)
{
    if (!preferredModel.empty() && registry.find(preferredModel).has_value())
        return {resolveEndpoint(ModelEndpointOptions{preferredModel}, registry), preferredModel};
    return {resolveEndpoint(fallback, registry),
            !fallback.model.empty() ? fallback.model : defaultModel};
}

// 按顺序换模型的调用目标（ADR-037）：sources 按给定顺序逐个解析——只写了模型名的按注册表补齐，
// 全配形态原样直连；解析不出可调用端点的（没写、没注册、缺地址或 API 标准）跳过；同一个模型
// （模型名与端点都相同）只留第一次出现。都解析不出时返回空，调用方按自己的规则处理
inline EndpointChain resolveEndpointChain(const std::vector<ModelEndpointOptions> &sources,
                                          const ModelRegistry &registry)
{
    EndpointChain chain;
    for (const ModelEndpointOptions &source : sources)
    {
        const ModelEndpointOptions resolved = resolveEndpoint(source, registry);
        if (!resolved.configured())
            continue;
        const bool seen = std::any_of(chain.begin(), chain.end(),
                                      [&resolved](const LabeledEndpoint &existing)
                                      {
                                          return existing.endpoint.model == resolved.model &&
                                                 existing.endpoint.endpoint == resolved.endpoint;
                                      });
        if (!seen)
            chain.push_back({resolved, resolved.model});
    }
    return chain;
}

#endif // MODEL_ENDPOINT_RESOLVER_H
