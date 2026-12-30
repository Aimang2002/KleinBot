#ifndef CONVERSATION_SPLIT_H
#define CONVERSATION_SPLIT_H

// 会话拆分的总开关（ADR-049，#45）：群聊与私聊各用各的边界。临时的：拆分分几片做，做完之前新写法先放着不用；
// 离线采样看过、部署者打开并确认没问题之后，把旧写法和这个常量一起删掉。不做成配置键，免得成了要一直维护的选项。
// 现在只控制长期记忆怎么攒批（假 = 按人，真 = 按人加会话），由组合根据此构造 MemoryService
inline constexpr bool kConversationSplitEnabled = false;

#endif // CONVERSATION_SPLIT_H
