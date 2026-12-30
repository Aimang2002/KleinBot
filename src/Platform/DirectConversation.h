#ifndef DIRECT_CONVERSATION_H
#define DIRECT_CONVERSATION_H

#include "Platform.h"
#include "../Port/ParticipantNumber.h"

#include <string>

class ChatService;

// 一对一对话，不认识具体平台：收到一条 → 核心回复 → 从同一个平台送回去。
// 多人会话不归它管，收到只记一行日志
class DirectConversation final : public InboundSink
{
public:
    DirectConversation(Platform &platform, ChatService &chat, ParticipantNumberOf numberOf);

    void receive(const InboundEvent &event) override;

private:
    void answer(const InboundEvent &event, const std::string &text);
    void sendText(const ConversationRef &conversation, const std::string &text);

    Platform &platform;
    ChatService &chat;
    const ParticipantNumberOf numberOf;
};

#endif // DIRECT_CONVERSATION_H
