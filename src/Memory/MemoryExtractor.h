#ifndef MEMORY_EXTRACTOR_H
#define MEMORY_EXTRACTOR_H

#include "MemoryItem.h"
#include "../ModelApiCaller/Dock.hpp"
#include "../ModelApiCaller/ModelEndpointOptions.h"
#include "../ModelRegistry/ModelRegistry.h"
#include "../Port/ChatRequest.h"
#include "../Port/ChatResponse.h"
#include "../Port/Conversation.h"
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// 一次提取的结果：Done = 模型的回答读得出（几条算几条，没什么可记也算）；Unreadable = 模型答了，但整份读不出
//（不是 JSON 对象、没有 memories 数组、被截断），已经再问过一次，这一批放弃；Failed = 换过的模型都没成（或没有
// 可用的模型），这次的请求该存进学习积压（ADR-037）；Cancelled = 关机取消
struct ExtractionOutcome
{
    enum class Status
    {
        Done,
        Unreadable,
        Failed,
        Cancelled
    };
    Status status = Status::Failed;
    std::vector<MemoryMutation> mutations;
    std::string answer; // 模型回的原文：结果没写进库时留着，再写不用再问
};

// 一次提取发给模型的东西：system 与 user 提示词，加上结果要记的来源（来源不发给模型）。换过的模型都没成时
// 原样存进学习积压、之后原样重发（ADR-037）
struct ExtractionRequest
{
    std::string systemPrompt;
    std::string userPrompt;
    std::int64_t sourceStartId = 0;
    std::int64_t sourceEndId = 0;
    std::string origin;        // 整批来自同一个会话才有值，混着的为空
    bool hasSourceRows = true; // 整批每一轮都有原文行才为真
    bool hasUnsavedTurns = false; // 有没落库的轮次：它不在上面的行号范围里，撤回时要另外认出来
    std::int64_t knownSourceId = 0; // 列给模型参考的已有记忆里最晚的来源行号，同 ExtractionContext::latest_source_id
    std::string answer; // 不为空 = 模型已经回了，只是没写进库
};

// 这些轮次都来自同一个会话时返回它，混着的返回空
std::string commonOrigin(const std::vector<MemoryTurn> &turns);

class MemoryExtractor
{
public:
    // 发一次请求：默认经 Dock，测试换成假的
    using Requester = std::function<ChatResponse(const ModelEndpointOptions &, const ChatRequest &)>;

    // conversationIdOf：给用量统计标明这次提取的是谁的对话
    MemoryExtractor(Dock &dock, const ModelRegistry &models, ConversationIdOf conversationIdOf = noConversationId)
        : requester([&dock](const ModelEndpointOptions &endpoint, const ChatRequest &request)
                    { return dock.RequestChat(endpoint, request); }),
          models(models), conversationIdOf(std::move(conversationIdOf)) {}
    MemoryExtractor(Requester requester, const ModelRegistry &models,
                    ConversationIdOf conversationIdOf = noConversationId)
        : requester(std::move(requester)), models(models), conversationIdOf(std::move(conversationIdOf)) {}

    // 把一批对话写成发给模型的请求（不调模型）。known（S3c，ADR-038）：这个人已有的主体与相关的已有记忆，
    // 列在对话之前，让模型沿用已有的名字；空 = 不列
    ExtractionRequest buildRequest(uint64_t user_id, const std::vector<MemoryTurn> &turns,
                                   const ExtractionContext &known = {}) const;
    // 按顺序换模型（ADR-037）发请求并解析：chain 依次试，首选没成或超时就改用下一个；都没成或 chain 为空算没成。
    // 回答整份读不出时原样再问一次，至多一次
    ExtractionOutcome send(uint64_t user_id, const ExtractionRequest &request, const EndpointChain &chain);
    // 从模型的回答里读出要写的，不问模型：结果只会是 Done 或 Unreadable。坏一条丢一条
    static ExtractionOutcome readAnswer(uint64_t user_id, const ExtractionRequest &request, const std::string &answer);
    // 只有一个模型名时的顺序：注册了就是它自己；没注册记 ERROR、返回空
    EndpointChain singleModel(const std::string &modelName) const;
    // buildRequest + send；没有对话时什么都不调
    ExtractionOutcome extract(uint64_t user_id, const std::vector<MemoryTurn> &turns, const EndpointChain &chain);

private:
    ExtractionOutcome ask(uint64_t user_id, const ExtractionRequest &request, const EndpointChain &chain);

    Requester requester;
    const ModelRegistry &models;
    ConversationIdOf conversationIdOf;
};

#endif // MEMORY_EXTRACTOR_H
