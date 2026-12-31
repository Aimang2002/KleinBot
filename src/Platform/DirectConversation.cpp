#include "DirectConversation.h"

#include "../Application/NonTextLabels.h"
#include "../ChatService/ChatService.h"
#include "../ChatService/ReplyStatusText.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../Port/UsageLabels.h"
#include "../utils/TextSplit.h"
#include "../utils/Utils.hpp"

#include <algorithm>
#include <exception>
#include <utility>

namespace
{
// 事实可能是对方自己填的（如群名片）。压成一行，免得靠换行冒充另一段标题
std::string oneLine(std::string text)
{
    std::replace_if(text.begin(), text.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
    return text;
}

std::string factSection(const std::string &title, const std::vector<PlatformFact> &facts)
{
    if (facts.empty())
        return {};
    std::string section = "[" + title + "]（由平台给出）";
    for (const PlatformFact &fact : facts)
        section += "\n" + oneLine(fact.name) + "：" + oneLine(fact.content);
    return section;
}

std::string factsText(Platform &platform, const InboundEvent &event)
{
    std::string text = factSection("关于对方", platform.about(event.sender));
    const std::string conversation = factSection("关于这个会话", platform.about(event.conversation));
    if (!text.empty() && !conversation.empty())
        text += "\n";
    return text + conversation;
}
} // namespace

DirectConversation::DirectConversation(Platform &platform, ChatService &chat, ParticipantNumberOf numberOf)
    : platform(platform), chat(chat), numberOf(std::move(numberOf))
{
}

void DirectConversation::receive(const InboundEvent &event)
{
    if (event.conversation.kind != ConversationKind::Direct)
    {
        LOG_INFO("一对一对话不处理多人会话的消息：" + event.conversation.id);
        return;
    }
    const std::string text = contentText(event.content);
    if (utils::trim(text).empty())
        return;
    try
    {
        answer(event, text);
    }
    catch (const std::exception &error)
    {
        // 一条消息出了异常不该让整个平台停下，也不能让对方干等
        LOG_ERROR("处理一对一消息时出现异常：" + log_text::reasonOf(error));
        platform.send(event.conversation, TextMessage{"系统提示：处理这条消息时出错了，请稍后再试。"});
    }
}

void DirectConversation::answer(const InboundEvent &event, const std::string &text)
{
    const std::uint64_t person = numberOf(event.sender);
    ConversationScope scope;
    scope.id = event.conversation.id;
    scope.speaker = person;
    scope.historyOf = person;
    scope.personaOf = person;

    // 平台给的事实只进这一次的请求：它随时会变，内容也可能是对方自己填的，不进历史、不进 system
    ReplyExtras extras;
    extras.requestContext = factsText(platform, event);
    extras.usageLabel = kPrivateReplyUsageLabel;
    const ChatReply reply = chat.reply(scope, text, std::move(extras));

    // 工具要发的东西先送，她的话在后
    for (const OutboundMessage &message : reply.outbound_messages)
        platform.send(event.conversation, message);

    switch (reply.status)
    {
    case ReplyStatus::Spoke:
        sendText(event.conversation, reply.text);
        if (reply.notice)
            platform.send(event.conversation, TextMessage{noticeText(*reply.notice)});
        break;
    case ReplyStatus::Failed:
    case ReplyStatus::NoContent:
        platform.send(event.conversation, TextMessage{failureText(reply)});
        break;
    case ReplyStatus::Silent:
        break;
    }
}

void DirectConversation::sendText(const ConversationRef &conversation, const std::string &text)
{
    if (utils::trim(text).empty())
        return;
    const std::size_t limit = platform.capabilities().maxDirectTextChars;
    if (limit == 0)
    {
        platform.send(conversation, TextMessage{text});
        return;
    }
    for (const std::string &segment : splitTextWhole(text, limit))
        platform.send(conversation, TextMessage{segment});
}
