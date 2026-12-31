#ifndef REPLY_MATERIAL_H
#define REPLY_MATERIAL_H

#include "../Affect/KnowledgeRecall.h"
#include "../Port/ChatRequest.h"
#include "../Port/RecallTrace.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// 群里被 @ 的一轮，除了对方那句话还带什么。单独拼一份（Message::separateMaterial）和接着连续上下文往后写
//（ContinuousAtReply.h）两种做法给出同样的几项，后面的判定、回复、执行记录不用分两套
struct ReplyMaterial
{
    // 只进这一次的请求，用完就丢
    std::string requestContext;
    std::string tailNote;
    // 连续上下文里的整份历史，对方那句话已经在里面；空 = 没走连续上下文
    std::optional<std::vector<ChatMessage>> readyHistory;

    std::vector<std::uint64_t> presentPeople; // 在场的人，含说话人；她看得到这些人的卡片
    RecallTrace given;                        // 放进请求的条目（ADR-039），不含自动召回的

    // 以下给判定器看
    std::string background;
    std::string peopleLines;
    std::string groupCardLines;
    affect::KnowledgeCard knowledge;
};

#endif // REPLY_MATERIAL_H
