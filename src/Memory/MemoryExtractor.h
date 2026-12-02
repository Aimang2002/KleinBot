#ifndef MEMORY_EXTRACTOR_H
#define MEMORY_EXTRACTOR_H

#include "MemoryItem.h"
#include "../ModelApiCaller/Dock.hpp"
#include "../ModelApiCaller/ModelEndpointOptions.h"
#include "../ModelRegistry/ModelRegistry.h"
#include "../Port/ChatRequest.h"
#include "../Port/ChatResponse.h"
#include <functional>
#include <string>
#include <utility>
#include <vector>

class MemoryExtractor
{
public:
    // 发一次请求：默认经 Dock，测试换成假的
    using Requester = std::function<ChatResponse(const ModelEndpointOptions &, const ChatRequest &)>;

    MemoryExtractor(Dock &dock, const ModelRegistry &models)
        : requester([&dock](const ModelEndpointOptions &endpoint, const ChatRequest &request)
                    { return dock.RequestChat(endpoint, request); }),
          models(models) {}
    MemoryExtractor(Requester requester, const ModelRegistry &models)
        : requester(std::move(requester)), models(models) {}
    // modelName：本次提取用的模型名，由调用方按当前配置给出（memory.model 改了下一批即用新模型）；
    // 只用这一个、不换（没注册时记 ERROR、什么都不提取）
    std::vector<MemoryMutation> extract(uint64_t user_id, const std::vector<MemoryTurn> &turns,
                                        const std::string &modelName);
    // 按顺序换模型（ADR-037）：chain 依次试，首选没成或超时就改用下一个；都没成时什么都不提取
    std::vector<MemoryMutation> extract(uint64_t user_id, const std::vector<MemoryTurn> &turns,
                                        const EndpointChain &chain);

private:
    Requester requester;
    const ModelRegistry &models;
};

#endif // MEMORY_EXTRACTOR_H
