#ifndef CONVERSATION_H
#define CONVERSATION_H

#include <string>

enum class ConversationKind
{
    Direct, // 一对一
    Multi   // 多人
};

// 一个会话的引用，由平台边缘填
struct ConversationRef
{
    // 不透明字符串：写法归生成它的边缘，核心只比较是否相同，不拆、不做算术
    std::string id;
    ConversationKind kind = ConversationKind::Direct;
    // 给人看的名字（如群名）；边缘拿不到时为空
    std::string title;
};

#endif // CONVERSATION_H
