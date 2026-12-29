#ifndef TESTS_CONVERSATION_SCOPE_FIXTURE_H
#define TESTS_CONVERSATION_SCOPE_FIXTURE_H

#include "ChatService/ConversationScope.h"

#include <cstdint>

// 说话、历史、人格都是同一个人，也没有共享作用域
inline ConversationScope scopeOf(std::uint64_t user)
{
    ConversationScope scope;
    scope.speaker = user;
    scope.historyOf = user;
    scope.personaOf = user;
    return scope;
}

#endif // TESTS_CONVERSATION_SCOPE_FIXTURE_H
