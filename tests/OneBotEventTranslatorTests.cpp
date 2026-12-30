#include <gtest/gtest.h>

#include "Protocol/OneBot/OneBotEventDecoder.h"
#include "Protocol/OneBot/OneBotEventTranslator.h"

#include <cstdint>
#include <limits>
#include <string>
#include <variant>
#include <vector>

namespace
{
constexpr std::uint64_t kBot = 9001;
constexpr std::uint64_t kOwner = 1001;
constexpr std::uint64_t kFriend = 1002;
constexpr std::uint64_t kGroup = 2002;

BotIdentity botIdentity()
{
    BotIdentity bot;
    bot.id = kBot;
    bot.managerId = kOwner;
    return bot;
}

InboundMessage directMessage(std::uint64_t userId = kFriend)
{
    InboundMessage message;
    message.post_type = "message";
    message.message_type = "private";
    message.user_id = userId;
    message.nickname = "小明";
    message.message_id = 42;
    message.message_timestamp = 1700000000;
    message.payload_size_bytes = 321;
    return message;
}

InboundMessage groupMessage(std::uint64_t userId = kFriend)
{
    InboundMessage message = directMessage(userId);
    message.message_type = "group";
    message.group_id = kGroup;
    return message;
}
}

TEST(OneBotEventTranslatorTest, DirectPlainTextMessage)
{
    InboundMessage message = directMessage();
    message.plain_text = "你好";

    const auto event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->conversation.id, "onebot:dm:1002");
    EXPECT_EQ(event->conversation.kind, ConversationKind::Direct);
    EXPECT_TRUE(event->conversation.title.empty());
    EXPECT_EQ(event->sender.id, "onebot:user:1002");
    EXPECT_EQ(event->sender.displayName, "小明");
    EXPECT_FALSE(event->sender.isOwner);
    EXPECT_FALSE(event->sender.isSelf);
    EXPECT_EQ(event->ref.id, "42");
    EXPECT_EQ(event->timestamp, 1700000000);
    EXPECT_EQ(event->sizeBytes, 321U);
    EXPECT_TRUE(event->mentions.empty());
    EXPECT_FALSE(event->mentionsSelf);
    EXPECT_FALSE(event->replyTo.has_value());
    ASSERT_EQ(event->content.size(), 1U);
    EXPECT_EQ(std::get<TextBlock>(event->content[0]).text, "你好");
}

TEST(OneBotEventTranslatorTest, GroupMessageMentioningHerUsesCardAsDisplayName)
{
    InboundMessage message = groupMessage();
    message.card = "群里的小明";
    message.plain_text = "在吗";
    message.mentioned_ids = {kOwner, kBot};

    const auto event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->conversation.id, "onebot:group:2002");
    EXPECT_EQ(event->conversation.kind, ConversationKind::Multi);
    EXPECT_TRUE(event->conversation.title.empty());
    EXPECT_EQ(event->sender.id, "onebot:user:1002"); // 与私聊里是同一个编号
    EXPECT_EQ(event->sender.displayName, "群里的小明");
    EXPECT_EQ(event->mentions,
              (std::vector<std::string>{"onebot:user:1001", "onebot:user:9001"}));
    EXPECT_TRUE(event->mentionsSelf);
}

TEST(OneBotEventTranslatorTest, MentioningOnlyOthersIsNotMentioningHerEvenIfTextNamesHer)
{
    InboundMessage message = groupMessage();
    message.plain_text = "Klein 说得对";
    message.mentioned_ids = {kOwner};

    const auto event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->mentions, std::vector<std::string>{"onebot:user:1001"});
    EXPECT_FALSE(event->mentionsSelf);
}

TEST(OneBotEventTranslatorTest, PlainImageAndStickerKeepTheirShape)
{
    InboundMessage message = directMessage();
    message.message_data_url = "http://example.test/a.png";

    auto event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    ASSERT_EQ(event->content.size(), 1U);
    ImageBlock image = std::get<ImageBlock>(event->content[0]);
    EXPECT_EQ(image.url, "http://example.test/a.png");
    EXPECT_FALSE(image.sticker);
    EXPECT_TRUE(image.summary.empty());

    message.image_is_sticker = true;
    message.image_summary = "[动画表情]";
    event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    ASSERT_EQ(event->content.size(), 1U);
    image = std::get<ImageBlock>(event->content[0]);
    EXPECT_TRUE(image.sticker);
    EXPECT_EQ(image.summary, "[动画表情]");
}

TEST(OneBotEventTranslatorTest, ContentBlocksComeInFixedOrder)
{
    InboundMessage message = groupMessage();
    message.attachment_labels = {"[视频]", "[文件 a.zip]"};
    message.face_summaries = {"[狗头]", "face:14"};
    message.message_data_url = "http://example.test/a.png";
    message.plain_text = "看这个";

    const auto event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    ASSERT_EQ(event->content.size(), 6U);
    EXPECT_EQ(std::get<TextBlock>(event->content[0]).text, "看这个");
    EXPECT_EQ(std::get<ImageBlock>(event->content[1]).url, "http://example.test/a.png");
    EXPECT_EQ(std::get<EmoteBlock>(event->content[2]).label, "[狗头]");
    EXPECT_EQ(std::get<EmoteBlock>(event->content[3]).label, "face:14");
    EXPECT_EQ(std::get<AttachmentBlock>(event->content[4]).label, "[视频]");
    EXPECT_EQ(std::get<AttachmentBlock>(event->content[5]).label, "[文件 a.zip]");
}

TEST(OneBotEventTranslatorTest, MessageWithoutContentStillBecomesAnEvent)
{
    InboundMessage message = groupMessage();
    message.mentioned_ids = {kBot};

    const auto event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->content.empty());
    EXPECT_TRUE(event->mentionsSelf);
}

TEST(OneBotEventTranslatorTest, MessageAndQuoteReferencesAcceptBothIdForms)
{
    InboundMessage message = groupMessage();
    message.reply_to_message_id = 41;
    auto event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->ref.id, "42");
    ASSERT_TRUE(event->replyTo.has_value());
    EXPECT_EQ(event->replyTo->id, "41");

    // 字符串形态优先于数字
    message.message_id_raw = "msg-b";
    message.reply_to_message_id_raw = "msg-a";
    event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->ref.id, "msg-b");
    ASSERT_TRUE(event->replyTo.has_value());
    EXPECT_EQ(event->replyTo->id, "msg-a");
}

TEST(OneBotEventTranslatorTest, MissingMessageIdGivesEmptyReference)
{
    InboundMessage message = directMessage();
    message.message_id = 0;

    const auto event = onebot::toInboundEvent(message, botIdentity());
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->ref.id.empty());
    EXPECT_FALSE(event->replyTo.has_value());
}

TEST(OneBotEventTranslatorTest, OwnerAndSelfAreDecidedAtTheEdge)
{
    BotIdentity bot = botIdentity();
    auto event = onebot::toInboundEvent(directMessage(kOwner), bot);
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->sender.isOwner);
    EXPECT_FALSE(event->sender.isSelf);

    event = onebot::toInboundEvent(groupMessage(kBot), bot);
    ASSERT_TRUE(event.has_value());
    EXPECT_FALSE(event->sender.isOwner);
    EXPECT_TRUE(event->sender.isSelf);

    // 没配置主人：谁都不是主人
    bot.managerId = 0;
    event = onebot::toInboundEvent(directMessage(kOwner), bot);
    ASSERT_TRUE(event.has_value());
    EXPECT_FALSE(event->sender.isOwner);
}

TEST(OneBotEventTranslatorTest, NonMessageEventsAreNotTranslated)
{
    for (const char *postType : {"notice", "request", "meta_event", "message_sent", ""})
    {
        InboundMessage message = groupMessage();
        message.post_type = postType;
        EXPECT_FALSE(onebot::toInboundEvent(message, botIdentity()).has_value()) << postType;
    }
}

TEST(OneBotEventTranslatorTest, MessagesWithoutConversationOrSenderAreNotTranslated)
{
    InboundMessage noGroup = groupMessage();
    noGroup.group_id = 0;
    EXPECT_FALSE(onebot::toInboundEvent(noGroup, botIdentity()).has_value());
    EXPECT_FALSE(onebot::toInboundEvent(groupMessage(0), botIdentity()).has_value());
    EXPECT_FALSE(onebot::toInboundEvent(directMessage(0), botIdentity()).has_value());
}

// 两段翻译接起来：协议 JSON → InboundMessage → InboundEvent
TEST(OneBotEventTranslatorTest, DecodedPayloadTranslatesEndToEnd)
{
    const std::string payload = R"({
        "post_type": "message", "message_type": "group", "time": 1700000000,
        "user_id": 1002, "group_id": 2002, "message_id": 42,
        "sender": {"nickname": "小明", "card": ""},
        "message": [
            {"type": "reply", "data": {"id": "41"}},
            {"type": "at", "data": {"qq": "9001"}},
            {"type": "at", "data": {"qq": "all"}},
            {"type": "text", "data": {"text": " 看看 "}},
            {"type": "face", "data": {"id": 14}}
        ]})";
    const auto decoded = OneBotEventDecoder().decode(payload);
    ASSERT_TRUE(decoded.has_value());

    const auto event = onebot::toInboundEvent(*decoded, botIdentity());
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->conversation.id, "onebot:group:2002");
    EXPECT_EQ(event->sender.displayName, "小明");
    EXPECT_EQ(event->mentions, std::vector<std::string>{"onebot:user:9001"});
    EXPECT_TRUE(event->mentionsSelf);
    ASSERT_TRUE(event->replyTo.has_value());
    EXPECT_EQ(event->replyTo->id, "41");
    ASSERT_EQ(event->content.size(), 2U);
    EXPECT_EQ(std::get<TextBlock>(event->content[0]).text, "看看");
    EXPECT_EQ(std::get<EmoteBlock>(event->content[1]).label, "face:14");
    EXPECT_EQ(event->sizeBytes, payload.size());
}

TEST(OneBotEventTranslatorTest, IdsRoundTrip)
{
    for (const std::uint64_t number : {std::uint64_t{1}, kFriend, kGroup,
                                       std::numeric_limits<std::uint64_t>::max()})
    {
        for (const ConversationKind kind : {ConversationKind::Direct, ConversationKind::Multi})
        {
            const auto parsed = onebot::parseConversationId(onebot::conversationId({kind, number}));
            ASSERT_TRUE(parsed.has_value());
            EXPECT_EQ(parsed->kind, kind);
            EXPECT_EQ(parsed->number, number);
            EXPECT_EQ(onebot::conversationKindOf(onebot::conversationId({kind, number})), kind);
        }
        EXPECT_EQ(onebot::parseParticipantId(onebot::participantId(number)), number);
    }
}

TEST(OneBotEventTranslatorTest, MalformedIdsDoNotParse)
{
    for (const char *id : {"", "onebot", "onebot:", "onebot:group", "onebot:group:", "onebot:dm:",
                           "onebot:group:abc", "onebot:group:20a", "onebot:group:-1",
                           "onebot:group:+1", "onebot:group: 1", "onebot:group:1 ",
                           "onebot:group:0", "onebot:group:01", "onebot:group:1:2",
                           "onebot:group:99999999999999999999", "onebot:room:1", "onebot:user:1",
                           "other:group:1", "ONEBOT:group:1", " onebot:group:1", "1"})
    {
        EXPECT_FALSE(onebot::parseConversationId(id).has_value()) << id;
        EXPECT_FALSE(onebot::conversationKindOf(id).has_value()) << id;
    }

    for (const char *id : {"", "onebot:user", "onebot:user:", "onebot:user:abc", "onebot:user:0",
                           "onebot:user:01", "onebot:user:1:2", "onebot:dm:1", "onebot:group:1",
                           "other:user:1", "1"})
        EXPECT_FALSE(onebot::parseParticipantId(id).has_value()) << id;
}

TEST(OneBotEventTranslatorTest, ConversationAndTargetRoundTrip)
{
    const auto groupTarget =
        onebot::toOutboundTarget({"onebot:group:2002", ConversationKind::Multi, "某群"});
    ASSERT_TRUE(groupTarget.has_value());
    EXPECT_EQ(std::get<GroupMessageTarget>(*groupTarget).group_id, "2002");
    const auto group = onebot::toConversationRef(*groupTarget);
    ASSERT_TRUE(group.has_value());
    EXPECT_EQ(group->id, "onebot:group:2002");
    EXPECT_EQ(group->kind, ConversationKind::Multi);

    const auto directTarget =
        onebot::toOutboundTarget({"onebot:dm:1002", ConversationKind::Direct, ""});
    ASSERT_TRUE(directTarget.has_value());
    EXPECT_EQ(std::get<DirectMessageTarget>(*directTarget).user_id, "1002");
    const auto direct = onebot::toConversationRef(*directTarget);
    ASSERT_TRUE(direct.has_value());
    EXPECT_EQ(direct->id, "onebot:dm:1002");
    EXPECT_EQ(direct->kind, ConversationKind::Direct);
}

TEST(OneBotEventTranslatorTest, UnresolvableConversationOrTargetIsReportedNotGuessed)
{
    EXPECT_FALSE(onebot::toOutboundTarget({"", ConversationKind::Direct, ""}).has_value());
    EXPECT_FALSE(
        onebot::toOutboundTarget({"other:group:2002", ConversationKind::Multi, ""}).has_value());
    // 编号与 kind 说的不是同一种会话
    EXPECT_FALSE(
        onebot::toOutboundTarget({"onebot:group:2002", ConversationKind::Direct, ""}).has_value());
    EXPECT_FALSE(
        onebot::toOutboundTarget({"onebot:dm:1002", ConversationKind::Multi, ""}).has_value());

    EXPECT_FALSE(onebot::toConversationRef(DirectMessageTarget{""}).has_value());
    EXPECT_FALSE(onebot::toConversationRef(GroupMessageTarget{"abc"}).has_value());
}

TEST(OneBotEventTranslatorTest, MessageRefAndReplyContextRoundTrip)
{
    const ReplyContext numeric = onebot::toReplyContext({"42"});
    EXPECT_EQ(numeric.message_id, 42);
    EXPECT_TRUE(numeric.message_id_raw.empty());
    EXPECT_TRUE(numeric.at_user_id.empty());
    EXPECT_EQ(onebot::toMessageRef(numeric).id, "42");

    // 非正整数写法、放不进 int64 的，都走字符串形态，引用不会丢
    for (const char *id : {"msg-a", "042", "-5", "0", "99999999999999999999"})
    {
        const ReplyContext raw = onebot::toReplyContext({id});
        EXPECT_EQ(raw.message_id, 0) << id;
        EXPECT_EQ(raw.message_id_raw, id);
        EXPECT_EQ(onebot::toMessageRef(raw).id, id);
    }

    const ReplyContext none = onebot::toReplyContext({});
    EXPECT_EQ(none.message_id, 0);
    EXPECT_TRUE(none.message_id_raw.empty());
    EXPECT_TRUE(onebot::toMessageRef(none).id.empty());
}

TEST(OneBotEventTranslatorTest, CapabilitiesMatchCurrentQQBehaviour)
{
    const PlatformCapabilities capabilities = onebot::oneBotCapabilities();
    EXPECT_EQ(capabilities.platformName, "QQ");
    EXPECT_FALSE(capabilities.rendersMarkup);
    // 对应 src/Message/Message.cpp 的 Message::dispatchText：群 splitTextWhole(…, 5000)、
    // 私聊 splitTextWhole(…, 4096)。那边是字面量，测试够不着，改那里时这里要一起改
    EXPECT_EQ(capabilities.maxMultiTextChars, 5000U);
    EXPECT_EQ(capabilities.maxDirectTextChars, 4096U);
    EXPECT_TRUE(capabilities.supportsImage);
    EXPECT_TRUE(capabilities.supportsVoice);
    EXPECT_TRUE(capabilities.supportsQuoteReply);
    EXPECT_TRUE(capabilities.supportsMention);
}
