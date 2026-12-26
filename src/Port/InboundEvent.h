#ifndef INBOUND_EVENT_H
#define INBOUND_EVENT_H

#include "ContentBlock.h"
#include "Conversation.h"
#include "Participant.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// 一条消息的不透明引用，由平台边缘填；核心只比较是否相同，或原样交回边缘用来引用它
struct MessageRef
{
    std::string id; // 空串表示平台没给消息号
};

// 有人在某个会话里发了一条消息：平台无关的入站形态，由平台边缘填
struct InboundEvent
{
    ConversationRef conversation;
    Participant sender;
    MessageRef ref;
    std::int64_t timestamp = 0; // Unix 秒
    std::vector<ContentBlock> content;

    // 平台上被明确 @ 的参与者编号（Participant.id 的写法），按出现顺序；广播（@全体成员）不算
    std::vector<std::string> mentions;
    // mentions 里有没有她。正文提到她的名字不算：那是不是在叫她，由她自己读上下文判断
    bool mentionsSelf = false;

    std::optional<MessageRef> replyTo; // 引用回复的是哪一条
    std::size_t sizeBytes = 0;         // 平台原始数据的字节数，供长度粗检
};

#endif // INBOUND_EVENT_H
