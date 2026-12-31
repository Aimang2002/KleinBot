#include <gtest/gtest.h>

#include "Application/EventRouter.h"
#include "Event/FriendRequestNotifier.h"
#include "Network/OneBotApiChannel.h"
#include "Outreach/OutreachOutbox.h"
#include "Outreach/OutreachSourceRegistry.h"
#include "Port/MessageSenderPort.h"
#include "Port/OutboundMessage.h"
#include "Protocol/OneBot/OneBotEventDecoder.h"

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace
{
class RecordingHandler final : public EventHandler
{
public:
    void handle(const InboundMessage &event) override
    {
        received.push_back(event);
    }

    std::vector<InboundMessage> received;
};
}

TEST(OneBotEventDecoderNoticeTest, DecodesPokeNoticeWithNotifySubType)
{
    OneBotEventDecoder decoder;
    const auto event = decoder.decode(R"({
        "post_type": "notice",
        "notice_type": "notify",
        "sub_type": "poke",
        "user_id": 10001,
        "group_id": 8823,
        "target_id": 10086,
        "time": 1757010000
    })");

    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->post_type, "notice");
    EXPECT_EQ(event->notice_type, "notify");
    EXPECT_EQ(event->sub_type, "poke");
    EXPECT_EQ(event->user_id, 10001ULL);
    EXPECT_EQ(event->group_id, 8823ULL);
    EXPECT_EQ(event->target_id, 10086ULL);
    EXPECT_EQ(event->message_timestamp, 1757010000LL);
    EXPECT_TRUE(event->raw_message.empty());
}

TEST(OneBotEventDecoderNoticeTest, DecodesGroupIncreaseDecreaseNotices)
{
    OneBotEventDecoder decoder;
    const auto increase = decoder.decode(R"({
        "post_type": "notice",
        "notice_type": "group_increase",
        "sub_type": "approve",
        "user_id": 20001,
        "group_id": 8823,
        "operator_id": 10002,
        "time": 1757010100
    })");
    ASSERT_TRUE(increase.has_value());
    EXPECT_EQ(increase->notice_type, "group_increase");
    EXPECT_EQ(increase->sub_type, "approve");
    EXPECT_EQ(increase->operator_id, 10002ULL);

    const auto decrease = decoder.decode(R"({
        "post_type": "notice",
        "notice_type": "group_decrease",
        "sub_type": "leave",
        "user_id": 20002,
        "group_id": 8823,
        "operator_id": 20002,
        "time": 1757010200
    })");
    ASSERT_TRUE(decrease.has_value());
    EXPECT_EQ(decrease->notice_type, "group_decrease");
    EXPECT_EQ(decrease->sub_type, "leave");
}

TEST(OneBotEventDecoderNoticeTest, DecodesFriendRequestEvent)
{
    OneBotEventDecoder decoder;
    const auto request = decoder.decode(R"({
        "post_type": "request",
        "request_type": "friend",
        "user_id": 30001,
        "comment": "我是群里的XX，加个好友",
        "flag": "REQUEST_FLAG_123",
        "time": 1757010300
    })");

    ASSERT_TRUE(request.has_value());
    EXPECT_EQ(request->post_type, "request");
    EXPECT_EQ(request->request_type, "friend");
    EXPECT_EQ(request->user_id, 30001ULL);
    EXPECT_EQ(request->comment, "我是群里的XX，加个好友");
    EXPECT_EQ(request->flag, "REQUEST_FLAG_123");
    EXPECT_EQ(request->message_timestamp, 1757010300LL);
}

TEST(OneBotEventDecoderNoticeTest, MessageEventUnaffectedByNoticeFields)
{
    OneBotEventDecoder decoder;
    const auto message = decoder.decode(R"({
        "post_type": "message",
        "message_type": "group",
        "user_id": 10001,
        "group_id": 8823,
        "raw_message": "hello",
        "message": [{"type": "text", "data": {"text": "hello"}}],
        "message_id": 5566,
        "time": 1757010400,
        "sender": {"nickname": "Tester", "card": "卡片"}
    })");

    ASSERT_TRUE(message.has_value());
    EXPECT_EQ(message->plain_text, "hello");
    EXPECT_TRUE(message->notice_type.empty());
    EXPECT_TRUE(message->request_type.empty());
    EXPECT_TRUE(message->flag.empty());
    EXPECT_EQ(message->target_id, 0ULL);
}

// 回归（2026-09-19 真机）：JS 系实现端（LLOneBot/NapCat）会把数字字段字符串化，
// 标量类型差异不允许抛异常丢整条事件
TEST(OneBotEventDecoderNoticeTest, StringTypedNumericFieldsStillDecode)
{
    OneBotEventDecoder decoder;
    const auto event = decoder.decode(R"({
        "post_type": "message",
        "message_type": "private",
        "user_id": "1000000046",
        "group_id": "8823",
        "time": "1757010400",
        "message_id": "1234567",
        "raw_message": "test",
        "message": [{"type": "text", "data": {"text": "test"}}]
    })");

    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->user_id, 1000000046ULL);
    EXPECT_EQ(event->group_id, 8823ULL);
    EXPECT_EQ(event->message_timestamp, 1757010400LL);
    EXPECT_EQ(event->plain_text, "test");
    EXPECT_EQ(event->message_id_raw, "1234567");
}

TEST(OneBotEventDecoderNoticeTest, GarbageNumericFieldFallsBackAndStillDecodes)
{
    OneBotEventDecoder decoder;
    const auto event = decoder.decode(R"({
        "post_type": "notice",
        "notice_type": "notify",
        "sub_type": "poke",
        "user_id": "not-a-number",
        "target_id": [1, 2],
        "time": 1757010500
    })");

    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->user_id, 0ULL);
    EXPECT_EQ(event->target_id, 0ULL);
    EXPECT_EQ(event->message_timestamp, 1757010500LL);
}

TEST(OneBotEventDecoderNoticeTest, StringTypedEchoStillResolves)
{
    OneBotEventDecoder decoder;
    const auto response = decoder.decodeResponse(R"({
        "status": "ok",
        "retcode": "0",
        "echo": "42",
        "data": {"message_id": 777}
    })");

    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->echo, 42LL);
    EXPECT_EQ(response->retcode, 0LL);
    EXPECT_EQ(response->status, "ok");
}

TEST(EventRouterTest, RouteKeyRules)
{
    InboundMessage poke;
    poke.post_type = "notice";
    poke.notice_type = "notify";
    poke.sub_type = "poke";
    EXPECT_EQ(EventRouter::routeKey(poke), "notice.notify.poke");

    // notify 家族之外不再细分
    InboundMessage increase;
    increase.post_type = "notice";
    increase.notice_type = "group_increase";
    increase.sub_type = "approve";
    EXPECT_EQ(EventRouter::routeKey(increase), "notice.group_increase");

    InboundMessage recall;
    recall.post_type = "notice";
    recall.notice_type = "group_recall";
    EXPECT_EQ(EventRouter::routeKey(recall), "notice.group_recall");

    InboundMessage friendRequest;
    friendRequest.post_type = "request";
    friendRequest.request_type = "friend";
    EXPECT_EQ(EventRouter::routeKey(friendRequest), "request.friend");
}

TEST(EventRouterTest, DispatchDeliversToSubscribersInOrder)
{
    EventRouter router;
    RecordingHandler first;
    RecordingHandler second;
    RecordingHandler other;

    router.subscribe("notice.notify.poke", first);
    router.subscribe("notice.notify.poke", second);
    router.subscribe("notice.group_increase", other);

    InboundMessage poke;
    poke.post_type = "notice";
    poke.notice_type = "notify";
    poke.sub_type = "poke";
    poke.user_id = 42;
    router.dispatch(poke);

    ASSERT_EQ(first.received.size(), 1u);
    EXPECT_EQ(first.received[0].user_id, 42ULL);
    ASSERT_EQ(second.received.size(), 1u);
    EXPECT_TRUE(other.received.empty());
}

TEST(EventRouterTest, UnsubscribedEventIsSilentlyDropped)
{
    EventRouter router;
    RecordingHandler handler;
    router.subscribe("notice.notify.poke", handler);

    InboundMessage essence;
    essence.post_type = "notice";
    essence.notice_type = "notify";
    essence.sub_type = "essence";
    router.dispatch(essence); // 无订阅者：不抛异常、不送达

    InboundMessage unknown;
    unknown.post_type = "notice";
    unknown.notice_type = "notify";
    unknown.sub_type = "lucky_king";
    router.dispatch(unknown);

    EXPECT_TRUE(handler.received.empty());
}

// ===== T6 事件回应 handler =====

namespace
{
class RecordingSender final : public MessageSenderPort
{
public:
    void deliver(OutboundDelivery delivery) override
    {
        delivered.push_back(std::move(delivery));
    }

    std::vector<OutboundDelivery> delivered;

    const std::string *textAt(std::size_t index) const
    {
        const auto *text = std::get_if<TextMessage>(&delivered[index].message);
        return text ? &text->content : nullptr;
    }
};

class FakeApiChannel final : public OneBotApiChannel
{
public:
    OneBotApiResult call(const std::string &action, nlohmann::json params,
                         std::chrono::milliseconds) override
    {
        actions.push_back(action);
        paramsList.push_back(std::move(params));
        return result;
    }

    std::vector<std::string> actions;
    std::vector<nlohmann::json> paramsList;
    OneBotApiResult result;
};

}

namespace
{
// 通报经主动消息出口（ADR-043）：这里用真的出口 + 记录发送器的 sender，
// 去重由出口按来源声明的 1 小时冷却负责（notifier 自己不再记 flag）
struct RequestHarness
{
    std::int64_t now = 1000;
    // 收件人现在是平台无关地址：notifier 只负责内容与主题，发给谁由这个函数决定
    std::optional<OutboundTarget> recipient = DirectMessageTarget{"notify-target"};
    RecordingSender sender;
    FakeApiChannel api;
    OutreachSourceRegistry sources;
    OutreachOutbox outbox;

    RequestHarness()
        : outbox(sources, sender, [this]() -> std::optional<OutboundTarget> { return recipient; })
    {
        sources.registerSource({FriendRequestNotifier::kOutreachSourceId, OutreachVoice::System,
                                3600, false, false});
    }

    FriendRequestNotifier::Notify notify()
    {
        return [this](const std::string &topic, const std::string &text)
        { outbox.post(OutreachNotice{FriendRequestNotifier::kOutreachSourceId, topic, text, {}}); };
    }

    void flush() { outbox.flush(now); }
};

InboundMessage friendRequestEvent(const std::string &flag)
{
    InboundMessage event;
    event.post_type = "request";
    event.request_type = "friend";
    event.user_id = 30001;
    event.comment = "我是群里的XX";
    event.flag = flag;
    return event;
}
}

TEST(FriendRequestNotifierTest, NotifiesManagerOncePerFlag)
{
    RequestHarness harness;
    FriendRequestNotifier notifier(harness.api, harness.notify(), 99999);

    notifier.handle(friendRequestEvent("FLAG_A"));
    harness.flush();
    notifier.handle(friendRequestEvent("FLAG_A")); // 同 flag、冷却期内：出口丢弃
    harness.now += 10;
    harness.flush();
    notifier.handle(friendRequestEvent("FLAG_B")); // 不同 flag 正常通报
    harness.flush();

    ASSERT_EQ(harness.sender.delivered.size(), 2u);
    ASSERT_TRUE(std::holds_alternative<DirectMessageTarget>(harness.sender.delivered[0].target));
    EXPECT_EQ(std::get<DirectMessageTarget>(harness.sender.delivered[0].target).user_id,
              "notify-target");
    const std::string &text = *harness.sender.textAt(0);
    EXPECT_NE(text.find("30001"), std::string::npos);
    EXPECT_NE(text.find("我是群里的XX"), std::string::npos);
    EXPECT_NE(text.find("FLAG_A"), std::string::npos);
    EXPECT_NE(text.find("后续版本"), std::string::npos) << "注明自动处理未开放";
}

TEST(FriendRequestNotifierTest, NicknameAppendedOnlyWhenStrangerInfoSucceeds)
{
    RequestHarness harness;
    harness.api.result.retcode = 0;
    harness.api.result.data = nlohmann::json({{"nickname", "小白"}});
    FriendRequestNotifier notifier(harness.api, harness.notify(), 99999);

    notifier.handle(friendRequestEvent("FLAG_A"));
    harness.flush();
    EXPECT_EQ(harness.api.actions.size(), 1u);
    EXPECT_EQ(harness.api.actions[0], "get_stranger_info");
    EXPECT_NE(harness.sender.textAt(0)->find("小白"), std::string::npos);

    harness.now += 10;
    harness.api.result.networkError = true; // 查询失败：省略昵称但照常通报
    notifier.handle(friendRequestEvent("FLAG_B"));
    harness.flush();
    const std::string &text = *harness.sender.textAt(1);
    EXPECT_EQ(text.find("小白"), std::string::npos);
    EXPECT_NE(text.find("30001"), std::string::npos);
}

// Issue #21：昵称是 null 时只省略昵称，申请照常通报
TEST(FriendRequestNotifierTest, NullNicknameIsOmittedAndTheRequestIsStillReported)
{
    RequestHarness harness;
    harness.api.result.retcode = 0;
    harness.api.result.data = nlohmann::json({{"nickname", nullptr}});
    FriendRequestNotifier notifier(harness.api, harness.notify(), 99999);

    notifier.handle(friendRequestEvent("FLAG_A"));
    harness.flush();
    ASSERT_EQ(harness.sender.delivered.size(), 1u);
    EXPECT_NE(harness.sender.textAt(0)->find("QQ 30001，验证语"), std::string::npos) << "号码后面没有昵称括号";
}

TEST(FriendRequestNotifierTest, WithoutManagerConfiguredStaysSilent)
{
    RequestHarness harness;
    harness.recipient.reset();
    FriendRequestNotifier notifier(harness.api, harness.notify(), 0);

    notifier.handle(friendRequestEvent("FLAG_A"));
    harness.flush();

    EXPECT_TRUE(harness.sender.delivered.empty());
    EXPECT_TRUE(harness.api.actions.empty());
}

// 投递走出口：topic 就是申请的 flag，notifier 自己不记 flag
TEST(FriendRequestNotifierTest, PostsWithTheFlagAsTopic)
{
    RequestHarness harness;
    std::string topic;
    std::string text;
    FriendRequestNotifier notifier(
        harness.api,
        [&](const std::string &postedTopic, const std::string &postedText)
        {
            topic = postedTopic;
            text = postedText;
        },
        99999);

    notifier.handle(friendRequestEvent("FLAG_C"));
    EXPECT_EQ(topic, "FLAG_C");
    EXPECT_NE(text.find("FLAG_C"), std::string::npos);
}
