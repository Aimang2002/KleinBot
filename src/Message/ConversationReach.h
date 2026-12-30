#ifndef CONVERSATION_REACH_H
#define CONVERSATION_REACH_H

/*
 * 会话拆分打开后（ConversationSplit.h），哪类会话看得到哪类会话里的事，只在这里定（ADR-050）。
 * 核心拿到的是函数，不知道什么是群、什么是私聊。
 */
#include "../Memory/MemoryService.h"
#include "../Port/CardNoteReach.h"
#include "../Port/Conversation.h"
#include "../Port/RecallReach.h"

#include <string>

// 长期记忆怎么整理：一批只来自一个会话；群里那批只参考群里得知的，私聊那批参考全部；现在的值按谁说得晚
MemoryHandling splitMemoryHandling(ConversationKindOf kindOf);

// 她在群里被 @ 时够得着哪些。here 是这个群的会话标识，用来分开“本群”与“别的群”。
// 回复前自动带上的：只有在群里说的，不管是哪个群
RecallReach automaticReachInGroup(ConversationKindOf kindOf, std::string here);
// 她自己去查的：说话人的全部，每条说明从哪来
RecallReach toolReachInGroup(ConversationKindOf kindOf, std::string here);
// 在场的人的备注：只自动摆在群里记的，不管是哪个群；其余的只说有，她自己去看时说明在哪记的
CardNoteReach cardNotesInGroup(ConversationKindOf kindOf, std::string here);

#endif // CONVERSATION_REACH_H
