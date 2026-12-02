#ifndef MODEL_FAILOVER_H
#define MODEL_FAILOVER_H

/*
 * 按顺序换模型（ADR-037）：一次后台模型调用（回想、长期记忆提取），首选没成或超时就按顺序改用
 * 下一个，直到有一个成功或都试过。这里只管顺序与日志，请求怎么发由调用方给出（call），因此
 * 不依赖 Dock、注册表与任何业务。
 *   - 成功：返回码 200 且内容非空；
 *   - 取消（关机）：立即停，不换下一个；
 *   - 其余（4xx/5xx、超时、空回复）：后面还有就记一行 WARNING“<用途>：<模型> 没成（…），改用 <下一个>”，
 *     换下一个；最后一个也没成时不记，由调用方按自己的规则记（它知道这次算不算、下次什么时候再试）。
 * 每个模型各用调用方给的超时，最坏耗时是各自超时之和：只给后台任务用，不用在有人等着的路径上。
 */
#include "ModelEndpointOptions.h"
#include "../Log/Log.h"
#include "../Port/ChatResponse.h"

#include <cstddef>
#include <functional>
#include <string>

struct FailoverResult
{
    ChatResponse response;  // 成功的那一次；都没成时是最后一次的（chain 为空时什么都没调，code 为 0）
    std::string modelLabel; // response 出自哪个模型
    std::size_t attempts = 0;

    bool ok() const { return !response.cancelled && response.code == 200 && !response.content.empty(); }
};

// 没成的原因（只给日志用）：504 多半是适配器把本次超时映射出来的本地码，也可能是网关超时
inline std::string describeFailure(const ChatResponse &response)
{
    if (response.code == 200)
        return "回复是空的";
    if (response.code == 504)
        return "504，超时";
    return "返回码 " + std::to_string(response.code);
}

using ModelCall = std::function<ChatResponse(const ModelEndpointOptions &)>;

// purpose 只用于日志（如“回想”“长期记忆提取”）
inline FailoverResult requestInOrder(const EndpointChain &chain, const std::string &purpose,
                                     const ModelCall &call)
{
    FailoverResult result;
    for (std::size_t index = 0; index < chain.size(); ++index)
    {
        result.response = call(chain[index].endpoint);
        result.modelLabel = chain[index].modelLabel;
        ++result.attempts;
        if (result.response.cancelled || result.ok())
            break;
        if (index + 1 < chain.size())
            LOG_WARNING(purpose + "：" + chain[index].modelLabel + " 没成（" + describeFailure(result.response) +
                        "），改用 " + chain[index + 1].modelLabel);
    }
    return result;
}

#endif // MODEL_FAILOVER_H
