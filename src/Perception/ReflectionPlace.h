#ifndef REFLECTION_PLACE_H
#define REFLECTION_PLACE_H

/*
 * 一次回想看的是哪一处的经历：一个群，或与一个人的私聊。回想的排队、去重、进度、退避、积压、忘掉都按它。
 * 它在库里叫什么、日志里怎么称呼只在这里定。
 */
#include "../Port/Conversation.h"

#include <cstdint>
#include <string>

namespace affect
{
struct ReflectionPlace
{
    ConversationKind kind = ConversationKind::Direct;
    std::uint64_t id = 0; // 群号，或对方的号
};

bool operator==(const ReflectionPlace &left, const ReflectionPlace &right);
bool operator<(const ReflectionPlace &left, const ReflectionPlace &right);

// 进度在 perception_meta 里的键
std::string progressKey(const ReflectionPlace &place);
// 这种场合的回想在学习积压里的种类；积压的属主是场合的号
// （群的键与种类是最早就有的写法，不带“群”字：改了，库里的老进度与没补上的积压就认不出来了）
constexpr const char *backlogKind(ConversationKind kind)
{
    return kind == ConversationKind::Multi ? "reflection" : "reflection.private";
}

// 给人看的称呼：“群”“群 123”
std::string placeNoun(ConversationKind kind);
std::string placeLabel(const ReflectionPlace &place);
} // namespace affect

#endif // REFLECTION_PLACE_H
