#include "OneBotEventTranslator.h"

#include <charconv>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace onebot
{
namespace
{
constexpr std::string_view kGroupPrefix = "onebot:group:";
constexpr std::string_view kDirectPrefix = "onebot:dm:";
constexpr std::string_view kUserPrefix = "onebot:user:";

// 整段都是不带前导零的正整数、且不溢出才算数
template <typename Integer>
std::optional<Integer> parsePositive(std::string_view text)
{
    if (text.empty() || text.front() < '1' || text.front() > '9')
        return std::nullopt;
    Integer value = 0;
    const char *const end = text.data() + text.size();
    const auto [stopped, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc() || stopped != end)
        return std::nullopt;
    return value;
}

std::optional<std::uint64_t> parsePrefixed(std::string_view id, std::string_view prefix)
{
    if (id.substr(0, prefix.size()) != prefix)
        return std::nullopt;
    return parsePositive<std::uint64_t>(id.substr(prefix.size()));
}

std::string prefixed(std::string_view prefix, std::uint64_t number)
{
    return std::string(prefix) + std::to_string(number);
}

// InboundMessage 与 ReplyContext 里消息号的双形态：字符串形态优先，数字 0 表示没有
MessageRef messageRef(std::int64_t number, const std::string &raw)
{
    if (!raw.empty())
        return {raw};
    return {number != 0 ? std::to_string(number) : std::string()};
}

// 解码器总会填 content。只填了旧字段的 InboundMessage 是手工构造的，它没有先后可言，
// 固定按文字、图片、表情、附件的顺序放，不让内容悄悄丢掉
std::vector<ContentBlock> contentOf(const InboundMessage &message)
{
    if (!message.content.empty())
        return message.content;

    std::vector<ContentBlock> content;
    if (!message.plain_text.empty())
        content.push_back(TextBlock{message.plain_text});
    if (!message.message_data_url.empty() || message.image_url_missing)
        content.push_back(ImageBlock{message.message_data_url, message.image_is_sticker,
                                     message.image_summary});
    for (const std::string &label : message.face_summaries)
        content.push_back(EmoteBlock{label});
    for (const std::string &label : message.attachment_labels)
        content.push_back(AttachmentBlock{label});
    return content;
}
}

std::string conversationId(const ConversationNumber &conversation)
{
    return prefixed(conversation.kind == ConversationKind::Multi ? kGroupPrefix : kDirectPrefix,
                    conversation.number);
}

std::optional<ConversationNumber> parseConversationId(const std::string &id)
{
    if (const auto group = parsePrefixed(id, kGroupPrefix))
        return ConversationNumber{ConversationKind::Multi, *group};
    if (const auto user = parsePrefixed(id, kDirectPrefix))
        return ConversationNumber{ConversationKind::Direct, *user};
    return std::nullopt;
}

std::optional<ConversationKind> conversationKindOf(const std::string &id)
{
    const auto parsed = parseConversationId(id);
    if (!parsed)
        return std::nullopt;
    return parsed->kind;
}

std::string participantId(std::uint64_t userId)
{
    return prefixed(kUserPrefix, userId);
}

std::optional<std::uint64_t> parseParticipantId(const std::string &id)
{
    return parsePrefixed(id, kUserPrefix);
}

std::optional<InboundEvent> toInboundEvent(const InboundMessage &message, const BotIdentity &bot)
{
    if (message.post_type != "message")
        return std::nullopt;

    const ConversationNumber conversation = message.message_type == "group"
        ? ConversationNumber{ConversationKind::Multi, message.group_id}
        : ConversationNumber{ConversationKind::Direct, message.user_id};
    if (conversation.number == 0 || message.user_id == 0)
        return std::nullopt;

    InboundEvent event;
    event.conversation.id = conversationId(conversation);
    event.conversation.kind = conversation.kind;

    event.sender.id = participantId(message.user_id);
    event.sender.displayName = !message.card.empty() ? message.card : message.nickname;
    event.sender.isOwner = bot.managerId != 0 && message.user_id == bot.managerId;
    event.sender.isSelf = message.user_id == bot.id;

    event.ref = messageRef(message.message_id, message.message_id_raw);
    event.timestamp = message.message_timestamp;
    event.content = contentOf(message);

    event.mentions.reserve(message.mentioned_ids.size());
    for (const std::uint64_t mentioned : message.mentioned_ids)
    {
        if (mentioned == 0)
            continue;
        event.mentions.push_back(participantId(mentioned));
        event.mentionsSelf = event.mentionsSelf || mentioned == bot.id;
    }

    MessageRef quoted = messageRef(message.reply_to_message_id, message.reply_to_message_id_raw);
    if (!quoted.id.empty())
        event.replyTo = std::move(quoted);
    event.sizeBytes = message.payload_size_bytes;
    return event;
}

std::optional<OutboundTarget> toOutboundTarget(const ConversationRef &conversation)
{
    const auto parsed = parseConversationId(conversation.id);
    if (!parsed || parsed->kind != conversation.kind)
        return std::nullopt;
    const std::string number = std::to_string(parsed->number);
    if (parsed->kind == ConversationKind::Multi)
        return GroupMessageTarget{number};
    return DirectMessageTarget{number};
}

std::optional<ConversationRef> toConversationRef(const OutboundTarget &target)
{
    return std::visit([](const auto &concrete) -> std::optional<ConversationRef> {
        using Target = std::decay_t<decltype(concrete)>;
        ConversationNumber conversation;
        std::optional<std::uint64_t> number;
        if constexpr (std::is_same_v<Target, DirectMessageTarget>)
        {
            conversation.kind = ConversationKind::Direct;
            number = parsePositive<std::uint64_t>(concrete.user_id);
        }
        else if constexpr (std::is_same_v<Target, GroupMessageTarget>)
        {
            conversation.kind = ConversationKind::Multi;
            number = parsePositive<std::uint64_t>(concrete.group_id);
        }
        else
        {
            static_assert(!sizeof(Target *), "Unhandled OutboundTarget alternative");
        }
        if (!number)
            return std::nullopt;
        conversation.number = *number;
        return ConversationRef{conversationId(conversation), conversation.kind, {}};
    }, target);
}

ReplyContext toReplyContext(const MessageRef &ref)
{
    ReplyContext reply;
    if (const auto number = parsePositive<std::int64_t>(ref.id))
        reply.message_id = *number;
    else
        reply.message_id_raw = ref.id;
    return reply;
}

MessageRef toMessageRef(const ReplyContext &reply)
{
    return messageRef(reply.message_id, reply.message_id_raw);
}

PlatformCapabilities oneBotCapabilities()
{
    PlatformCapabilities capabilities;
    capabilities.platformName = "QQ";
    capabilities.rendersMarkup = false;
    // 与 Message::dispatchText 现在用的两个上限相同
    capabilities.maxDirectTextChars = 4096;
    capabilities.maxMultiTextChars = 5000;
    capabilities.supportsImage = true;
    capabilities.supportsVoice = true;
    capabilities.supportsQuoteReply = true;
    capabilities.supportsMention = true;
    return capabilities;
}
}
