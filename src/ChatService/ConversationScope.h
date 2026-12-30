#ifndef CONVERSATION_SCOPE_H
#define CONVERSATION_SCOPE_H

#include "../Port/RecallReach.h"
#include <cstdint>
#include <string>

// 一次回复的边界，由调用方填好交给 ChatService。哪种场合填谁由调用方定，ChatService 只照着用，
// 不推断它们之间的关系：下面三个人可以是同一个，也可以各不相同
struct ConversationScope
{
    // 会话标识，不透明（写法见 Port/Conversation.h）。交给用量统计与工具，长期记忆记它作来源。空 = 没给
    std::string id;
    // 谁在说话：权限、长期记忆（召回与提取）、工具替谁办事都按这个人
    std::uint64_t speaker = 0;
    // 历史与滚动摘要读写谁的那份。和 speaker 分开，是因为“在和谁说话”与“这段对话记在哪”是两件事
    std::uint64_t historyOf = 0;
    // 人格与所选模型取谁的
    std::uint64_t personaOf = 0;
    // 共享作用域（ADR-019），0 = 没有：图片类工具据此选资产库，工具场合据此判断。
    // 它与 id 说的是同一件事，因为那两处还要用数字才留着，等会话有了统一编号就去掉（#60）
    std::uint64_t sharedScopeId = 0;
    // 长期记忆够得着哪些来源。分两份：回复前自动带上的，和她自己用工具去查的，可以不一样宽
    RecallReach automaticReach;
    RecallReach toolReach;
};

#endif // CONVERSATION_SCOPE_H
