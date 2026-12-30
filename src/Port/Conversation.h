#ifndef CONVERSATION_H
#define CONVERSATION_H

#include <cstdint>
#include <functional>
#include <optional>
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

// 把平台上的号码写成会话标识（ConversationRef::id）。写法归平台边缘，由组合根交给需要的模块，
// 模块自己不拼、不拆。号码为 0（没有）时返回空串
using ConversationIdOf = std::function<std::string(ConversationKind kind, std::uint64_t number)>;

// 没接线时的默认值：一律没有标识
inline std::string noConversationId(ConversationKind, std::uint64_t)
{
    return {};
}

// 反方向：这个标识是哪种会话。认不出（空的、不是边缘写的）返回 nullopt
using ConversationKindOf = std::function<std::optional<ConversationKind>(const std::string &id)>;

inline std::optional<ConversationKind> noConversationKind(const std::string &)
{
    return std::nullopt;
}

// 一样东西是在哪个会话里留下的，给模型看时怎么称呼；返回空串 = 不说
using OriginNameOf = std::function<std::string(const std::string &origin)>;

#endif // CONVERSATION_H
