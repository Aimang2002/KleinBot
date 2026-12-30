#ifndef ONEBOT_EVENT_TRANSLATOR_H
#define ONEBOT_EVENT_TRANSLATOR_H

/*
 * OneBot 边缘的第二段翻译：第一段 OneBotEventDecoder 把协议 JSON 变成 InboundMessage（没有协议
 * 细节，仍是 QQ 的形状），这里再变成平台无关的 InboundEvent；反方向把核心交回的引用换成现有的
 * 出站结构。全部是纯函数。
 *
 * 编号的写法只在这里定义和解析，核心当不透明字符串用：
 *   会话    onebot:group:<群号> / onebot:dm:<对方号>
 *   参与者  onebot:user:<号>
 * 号码是不带前导零的正整数（0 在 InboundMessage 里表示“没有”），所以一个会话或一个人只有一种写法。
 */
#include "../../Port/BotIdentity.h"
#include "../../Port/InboundEvent.h"
#include "../../Port/InboundMessage.h"
#include "../../Port/OutboundDelivery.h"
#include "../../Port/PlatformCapabilities.h"

#include <cstdint>
#include <optional>
#include <string>

namespace onebot
{
struct ConversationNumber
{
    ConversationKind kind = ConversationKind::Direct;
    std::uint64_t number = 0; // Multi 是群号，Direct 是对方号
};

std::string conversationId(const ConversationNumber &conversation);
std::optional<ConversationNumber> parseConversationId(const std::string &id);
// 只要种类时用，形状同 Port/Conversation.h 的 ConversationKindOf
std::optional<ConversationKind> conversationKindOf(const std::string &id);

std::string participantId(std::uint64_t userId);
std::optional<std::uint64_t> parseParticipantId(const std::string &id);

// 只翻译 message 事件；其余事件，以及缺群号或发送者号、指不出会话和人的消息，返回 nullopt
std::optional<InboundEvent> toInboundEvent(const InboundMessage &message, const BotIdentity &bot);

// 会话引用 ↔ 出站目标。编号不是本平台的、写法不对、或与 kind 不符时返回 nullopt，由调用方处理，
// 不猜一个目标发出去
std::optional<OutboundTarget> toOutboundTarget(const ConversationRef &conversation);
std::optional<ConversationRef> toConversationRef(const OutboundTarget &target);

// 消息引用 ↔ 回复上下文的消息号部分；要不要 @ 谁（at_user_id）不由消息引用决定，留空给调用方填。
// 正整数写法的引用还原成数字形态，其余原样放进字符串形态
ReplyContext toReplyContext(const MessageRef &ref);
MessageRef toMessageRef(const ReplyContext &reply);

PlatformCapabilities oneBotCapabilities();
}

#endif // ONEBOT_EVENT_TRANSLATOR_H
