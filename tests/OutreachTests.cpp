#include <gtest/gtest.h>

#include "Outreach/OutreachOutbox.h"
#include "Outreach/OutreachSourceRegistry.h"
#include "Outreach/OutreachTypes.h"
#include "Port/DeliveryReceipt.h"
#include "Port/MessageSenderPort.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace
{
constexpr std::int64_t kStartedAt = 1700000000;

class RecordingSender final : public MessageSenderPort
{
public:
    void deliver(OutboundDelivery delivery) override { deliveries.push_back(std::move(delivery)); }

    std::vector<OutboundDelivery> deliveries;
};

std::string textOf(const OutboundDelivery &delivery)
{
    const auto *text = std::get_if<TextMessage>(&delivery.message);
    return text == nullptr ? std::string() : text->content;
}

OutreachSource makeSource(const std::string &id, OutreachVoice voice = OutreachVoice::System,
                          std::int64_t cooldownSeconds = 0, bool mergeable = false,
                          bool rateLimited = false)
{
    OutreachSource source;
    source.id = id;
    source.voice = voice;
    source.cooldownSeconds = cooldownSeconds;
    source.mergeable = mergeable;
    source.rateLimited = rateLimited;
    return source;
}

OutreachNotice makeNotice(const std::string &sourceId, const std::string &topic,
                          const std::string &text, const std::string &fallback = {})
{
    OutreachNotice notice;
    notice.sourceId = sourceId;
    notice.topic = topic;
    notice.text = text;
    notice.fallbackText = fallback;
    return notice;
}

std::size_t countTexts(const std::vector<OutboundDelivery> &deliveries, const std::string &prefix)
{
    return static_cast<std::size_t>(std::count_if(
        deliveries.begin(), deliveries.end(), [&](const OutboundDelivery &delivery) {
            const std::string text = textOf(delivery);
            return text.compare(0, prefix.size(), prefix) == 0;
        }));
}

bool containsText(const std::vector<OutboundDelivery> &deliveries, const std::string &text)
{
    return std::any_of(deliveries.begin(), deliveries.end(), [&](const OutboundDelivery &delivery) {
        return textOf(delivery) == text;
    });
}

// 收件人是平台无关地址（字符串 ID + 目标变体），测试不再关心“管理员 QQ 号”
OutreachOutbox::RecipientFn fixedRecipient(const std::string &address = "recipient-1")
{
    return [address]() -> std::optional<OutboundTarget>
    { return DirectMessageTarget{address}; };
}

const OutreachRecord *findRecord(const std::vector<OutreachRecord> &records,
                                 const std::string &correlationId)
{
    for (const OutreachRecord &record : records)
        if (record.correlationId == correlationId)
            return &record;
    return nullptr;
}
} // namespace

TEST(OutreachOutboxTest, RejectsUnregisteredSource)
{
    OutreachSourceRegistry registry;
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    EXPECT_FALSE(outbox.post(makeNotice("missing", "topic", "文字")));
    outbox.flush(1000);
    EXPECT_TRUE(sender.deliveries.empty());
    EXPECT_TRUE(outbox.recent(10).empty());
}

TEST(OutreachOutboxTest, TopicCooldownDropsRepeatsInsideWindow)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 60));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    EXPECT_TRUE(outbox.post(makeNotice("s", "topic", "first")));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "first");

    // 冷却期内重复投递被丢弃
    EXPECT_TRUE(outbox.post(makeNotice("s", "topic", "second")));
    outbox.flush(1030);
    EXPECT_EQ(sender.deliveries.size(), 1U);

    // 冷却期满后放行
    EXPECT_TRUE(outbox.post(makeNotice("s", "topic", "third")));
    outbox.flush(1060);
    ASSERT_EQ(sender.deliveries.size(), 2U);
    EXPECT_EQ(textOf(sender.deliveries[1]), "third");

    // 同一轮里重复 topic 只留第一条（尚未有机会写入 lastSentAt）
    EXPECT_TRUE(outbox.post(makeNotice("s", "same-round", "x")));
    EXPECT_TRUE(outbox.post(makeNotice("s", "same-round", "y")));
    outbox.flush(2000);
    ASSERT_EQ(sender.deliveries.size(), 3U);
    EXPECT_EQ(textOf(sender.deliveries[2]), "x");

    // 不同 topic 不受影响
    EXPECT_TRUE(outbox.post(makeNotice("s", "other", "z")));
    outbox.flush(2001);
    ASSERT_EQ(sender.deliveries.size(), 4U);
    EXPECT_EQ(textOf(sender.deliveries[3]), "z");
}

// 去重按 (来源, 主题) 各自算：两个来源用同一个 topic 互不影响
TEST(OutreachOutboxTest, CooldownIsKeyedBySourceAndTopic)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("a", OutreachVoice::System, 100));
    registry.registerSource(makeSource("b", OutreachVoice::System, 100));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    outbox.post(makeNotice("a", "shared", "A1"));
    outbox.post(makeNotice("b", "shared", "B1"));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 2U);
    EXPECT_TRUE(containsText(sender.deliveries, "A1"));
    EXPECT_TRUE(containsText(sender.deliveries, "B1"));

    // 冷却期内：两个来源的同一个 topic 都被各自的冷却挡住
    outbox.post(makeNotice("a", "shared", "A2"));
    outbox.post(makeNotice("b", "shared", "B2"));
    outbox.flush(1050);
    EXPECT_EQ(sender.deliveries.size(), 2U);

    // 只有一个来源过了冷却期，另一个仍然被挡
    outbox.post(makeNotice("a", "shared", "A3"));
    outbox.flush(1100);
    ASSERT_EQ(sender.deliveries.size(), 3U);
    EXPECT_EQ(textOf(sender.deliveries[2]), "A3");
}

// 过期条目会被清掉：表不会随运行时长一直长
TEST(OutreachOutboxTest, CooldownEntriesExpireAndArePruned)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 100));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    outbox.post(makeNotice("s", "t1", "x"));
    outbox.post(makeNotice("s", "t2", "y"));
    outbox.flush(1000);
    EXPECT_EQ(outbox.cooldownEntryCount(), 2U);

    // 没有待发消息时 flush 也会清理过期条目
    outbox.flush(1100);
    EXPECT_EQ(outbox.cooldownEntryCount(), 0U);
}

// 去重表有上限：主题再多也不会无界增长
TEST(OutreachOutboxTest, CooldownTableHasSizeCap)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 3600));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    // 分批投递：队列本身也只有 64 条，一次投太多会先被队列上限截掉
    const std::size_t postCount = OutreachOutbox::kMaxCooldownEntries + 20;
    std::size_t posted = 0;
    while (posted < postCount)
    {
        const std::size_t batch = std::min(OutreachOutbox::kMaxQueuedNotices, postCount - posted);
        for (std::size_t i = 0; i < batch; ++i, ++posted)
            outbox.post(makeNotice("s", "t" + std::to_string(posted),
                                   "m" + std::to_string(posted)));
        outbox.flush(1000);
    }

    EXPECT_EQ(sender.deliveries.size(), postCount);
    EXPECT_EQ(outbox.cooldownEntryCount(), OutreachOutbox::kMaxCooldownEntries);
}

TEST(OutreachOutboxTest, RateLimitOnlyConstrainsRateLimitedSources)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    registry.registerSource(makeSource("free", OutreachVoice::System, 0, false, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    for (int i = 0; i < 8; ++i)
        EXPECT_TRUE(outbox.post(makeNotice("limited", "l" + std::to_string(i),
                                           "L" + std::to_string(i))));
    for (int i = 0; i < 8; ++i)
        EXPECT_TRUE(outbox.post(makeNotice("free", "f" + std::to_string(i),
                                           "F" + std::to_string(i))));

    outbox.flush(1000);
    EXPECT_EQ(countTexts(sender.deliveries, "L"), OutreachOutbox::kMaxRateLimitedPerHour);
    EXPECT_EQ(countTexts(sender.deliveries, "F"), 8U);
    EXPECT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour + 8U);

    // 计上限的消息在一小时后重新获得名额；不计上限的消息从来不受影响。
    // 超限的那两条（L6、L7）没有被丢掉，和这一轮新投的 L8 一起按顺序补发
    EXPECT_TRUE(outbox.post(makeNotice("limited", "after-window", "L8")));
    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    EXPECT_EQ(countTexts(sender.deliveries, "L"), OutreachOutbox::kMaxRateLimitedPerHour + 3U);
}

// 超限的消息不丢弃：留在队列里，名额空出后按原顺序再发（丢掉的很可能是“已恢复”）
TEST(OutreachOutboxTest, RateLimitDefersInsteadOfDropping)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    for (int i = 0; i < 8; ++i)
        outbox.post(makeNotice("limited", "l" + std::to_string(i), "L" + std::to_string(i)));

    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour);

    // 名额还没空出：重复 flush 不发，也不丢
    outbox.flush(1010);
    EXPECT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour);

    // 一小时后：剩下的两条按原顺序发出
    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    ASSERT_EQ(sender.deliveries.size(), 8U);
    EXPECT_EQ(textOf(sender.deliveries[6]), "L6");
    EXPECT_EQ(textOf(sender.deliveries[7]), "L7");
}

// 被留下的消息排在队列最前面：之后投递的新消息不会插到它们前面
TEST(OutreachOutboxTest, DeferredNoticesGoFirstWhenSlotsReturn)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    for (int i = 0; i < 7; ++i)
        outbox.post(makeNotice("limited", "l" + std::to_string(i), "L" + std::to_string(i)));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour);

    outbox.post(makeNotice("limited", "later", "L7"));
    outbox.flush(1010);
    EXPECT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour);

    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    ASSERT_EQ(sender.deliveries.size(), 8U);
    EXPECT_EQ(textOf(sender.deliveries[6]), "L6"); // 先投的更靠前
    EXPECT_EQ(textOf(sender.deliveries[7]), "L7");
}

// Persona 先确认名额再渲染：没名额时一次模型调用都不白花；
// 渲染失败且没有兜底时释放刚占的名额。
TEST(OutreachOutboxTest, PersonaReservesSlotBeforeRenderingAndReleasesOnFailure)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 0, false, true));
    RecordingSender sender;
    int renderCalls = 0;
    OutreachOutbox outbox(registry, sender, fixedRecipient(),
                          [&renderCalls](const OutreachRenderRequest &) {
                              ++renderCalls;
                              return std::string(); // 渲染失败，且不给兜底
                          });

    // 先把这一小时的名额用满
    for (int i = 0; i < 6; ++i)
        outbox.post(makeNotice("limited", "l" + std::to_string(i), "L" + std::to_string(i)));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 6U);

    // 没名额：不渲染，消息留下
    outbox.post(makeNotice("persona", "p", "prompt"));
    outbox.flush(1010);
    EXPECT_EQ(renderCalls, 0);
    EXPECT_EQ(sender.deliveries.size(), 6U);

    // 名额空出：渲染一次，失败且无兜底 → 跳过并释放名额
    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    EXPECT_EQ(renderCalls, 1);
    EXPECT_EQ(sender.deliveries.size(), 6U);

    // 释放掉的名额可以立刻给下一条用
    outbox.post(makeNotice("limited", "after", "L6"));
    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    ASSERT_EQ(sender.deliveries.size(), 7U);
    EXPECT_EQ(textOf(sender.deliveries[6]), "L6");
}

TEST(OutreachOutboxTest, MergesMergeableSystemMessagesButNeverPersona)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("merge", OutreachVoice::System, 0, true, false));
    registry.registerSource(makeSource("solo", OutreachVoice::System, 0, false, false));
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 0, true, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient(),
                          [](const OutreachRenderRequest &request)
                          { return "渲染:" + request.prompt; });

    outbox.post(makeNotice("merge", "t1", "a"));
    outbox.post(makeNotice("merge", "t2", "b"));
    outbox.post(makeNotice("persona", "p", "prompt"));
    outbox.post(makeNotice("solo", "s", "c"));
    outbox.flush(1000);

    ASSERT_EQ(sender.deliveries.size(), 3U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "a\nb");
    EXPECT_EQ(textOf(sender.deliveries[1]), "渲染:prompt");
    EXPECT_EQ(textOf(sender.deliveries[2]), "c");

    const std::vector<OutreachRecord> records = outbox.recent(10);
    ASSERT_EQ(records.size(), 3U);
    EXPECT_EQ(records[0].origins.size(), 2U);
    EXPECT_EQ(records[0].origins[0].sourceId, "merge");
    EXPECT_EQ(records[0].origins[0].topic, "t1");
    EXPECT_EQ(records[0].origins[1].topic, "t2");
    EXPECT_EQ(records[1].voice, OutreachVoice::Persona);
    EXPECT_EQ(records[1].origins.size(), 1U);
    EXPECT_EQ(records[1].origins[0].sourceId, "persona");
}

TEST(OutreachOutboxTest, PersonaUsesFallbackAndSkipsWhenFallbackMissing)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 0, false, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient(),
                          [](const OutreachRenderRequest &) { return std::string(); });

    outbox.post(makeNotice("persona", "with-fallback", "prompt", "兜底"));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "兜底");

    outbox.post(makeNotice("persona", "no-fallback", "prompt"));
    outbox.flush(2000);
    EXPECT_EQ(sender.deliveries.size(), 1U);
    EXPECT_TRUE(outbox.recent(10).size() == 1U);
}

TEST(OutreachOutboxTest, PersonaIsRenderedInFlushNotInPost)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 0, false, false));
    RecordingSender sender;
    int renderCalls = 0;
    OutreachOutbox outbox(registry, sender, fixedRecipient(),
                          [&renderCalls](const OutreachRenderRequest &request) {
                              ++renderCalls;
                              return "rendered:" + request.prompt;
                          });

    outbox.post(makeNotice("persona", "t", "prompt"));
    EXPECT_EQ(renderCalls, 0); // post 只入队
    outbox.flush(1000);
    EXPECT_EQ(renderCalls, 1);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "rendered:prompt");
}

// 渲染请求带来源与主题：以后要按来源选上下文时不必再改签名
TEST(OutreachOutboxTest, RenderRequestCarriesSourceAndTopic)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 0, false, false));
    RecordingSender sender;
    OutreachRenderRequest captured;
    OutreachOutbox outbox(registry, sender, fixedRecipient(),
                          [&captured](const OutreachRenderRequest &request) {
                              captured = request;
                              return "ok";
                          });

    outbox.post(makeNotice("persona", "topic-1", "提示词"));
    outbox.flush(1000);

    EXPECT_EQ(captured.sourceId, "persona");
    EXPECT_EQ(captured.topic, "topic-1");
    EXPECT_EQ(captured.prompt, "提示词");
}

// 没有收件人时不发、也不留记录；收件人出现后（热重载）下一条照常发出。
// 测试语义沿用原来的“管理员 ID 为 0 不发、恢复后发送”，只是把 0 换成 nullopt。
TEST(OutreachOutboxTest, NoRecipientDropsBatchAndRecoversAfterHotReload)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 0, false, false));
    RecordingSender sender;
    std::optional<OutboundTarget> recipient;
    OutreachOutbox outbox(registry, sender, [&recipient] { return recipient; });

    outbox.post(makeNotice("s", "t", "丢弃"));
    outbox.flush(1000);
    EXPECT_TRUE(sender.deliveries.empty());
    EXPECT_TRUE(outbox.recent(10).empty());

    recipient = DirectMessageTarget{"recipient-777"};
    outbox.post(makeNotice("s", "t2", "放行"));
    outbox.flush(2000);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    const auto *target = std::get_if<DirectMessageTarget>(&sender.deliveries[0].target);
    ASSERT_NE(target, nullptr);
    EXPECT_EQ(target->user_id, "recipient-777");
}

// 收件人地址原样透传：出口不解释、不转换，换平台只改组合根的翻译
TEST(OutreachOutboxTest, RecipientTargetIsPassedThroughVerbatim)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 0, false, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient("opaque:platform-specific/42"));

    outbox.post(makeNotice("s", "t", "hello"));
    outbox.flush(1000);

    ASSERT_EQ(sender.deliveries.size(), 1U);
    const auto *target = std::get_if<DirectMessageTarget>(&sender.deliveries[0].target);
    ASSERT_NE(target, nullptr);
    EXPECT_EQ(target->user_id, "opaque:platform-specific/42");
}

TEST(OutreachOutboxTest, QueueCapDropsOldestNotice)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 0, false, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    for (std::size_t i = 0; i <= OutreachOutbox::kMaxQueuedNotices; ++i)
        EXPECT_TRUE(outbox.post(makeNotice("s", "t" + std::to_string(i),
                                           "m" + std::to_string(i))));
    outbox.flush(1000);

    ASSERT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxQueuedNotices);
    EXPECT_FALSE(containsText(sender.deliveries, "m0"));
    EXPECT_TRUE(containsText(sender.deliveries,
                             "m" + std::to_string(OutreachOutbox::kMaxQueuedNotices)));
}

// correlation_id 带启动标识：以后持久化也不会与上一次进程的序号撞车
TEST(OutreachOutboxTest, CorrelationIdCarriesStartupStamp)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 0, false, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), {}, kStartedAt);

    outbox.post(makeNotice("s", "t", "hello"));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(sender.deliveries[0].correlation_id,
              "outreach-" + std::to_string(kStartedAt) + "-1");

    const std::vector<OutreachRecord> records = outbox.recent(1);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].sequence, 1U);
    EXPECT_EQ(records[0].correlationId, sender.deliveries[0].correlation_id);
    EXPECT_EQ(records[0].status, OutreachDeliveryStatus::Pending);
}

TEST(OutreachOutboxTest, EveryDeliveryCarriesUniqueCorrelationId)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 0, false, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), {}, kStartedAt);

    for (int i = 0; i < 3; ++i)
        outbox.post(makeNotice("s", "t" + std::to_string(i), "m" + std::to_string(i)));
    outbox.flush(1000);

    ASSERT_EQ(sender.deliveries.size(), 3U);
    std::set<std::string> ids;
    for (const OutboundDelivery &delivery : sender.deliveries)
    {
        EXPECT_FALSE(delivery.correlation_id.empty());
        EXPECT_EQ(delivery.correlation_id.rfind("outreach-" + std::to_string(kStartedAt) + "-", 0),
                  0U);
        ids.insert(delivery.correlation_id);
    }
    EXPECT_EQ(ids.size(), sender.deliveries.size());

    const std::vector<OutreachRecord> records = outbox.recent(10);
    ASSERT_EQ(records.size(), 3U);
    EXPECT_NE(findRecord(records, sender.deliveries[0].correlation_id), nullptr);
}

// 两个进程（不同启动时刻）各自的序号从 1 开始，但 correlation_id 不会相同
TEST(OutreachOutboxTest, DifferentStartupStampsNeverCollide)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 0, false, false));
    RecordingSender firstSender;
    RecordingSender secondSender;
    OutreachOutbox first(registry, firstSender, fixedRecipient(), {}, kStartedAt);
    OutreachOutbox second(registry, secondSender, fixedRecipient(), {}, kStartedAt + 60);

    first.post(makeNotice("s", "t", "a"));
    second.post(makeNotice("s", "t", "b"));
    first.flush(1000);
    second.flush(1000);

    ASSERT_EQ(firstSender.deliveries.size(), 1U);
    ASSERT_EQ(secondSender.deliveries.size(), 1U);
    EXPECT_NE(firstSender.deliveries[0].correlation_id,
              secondSender.deliveries[0].correlation_id);
}

TEST(OutreachOutboxTest, ReceiptUpdatesOwnRecordAndIgnoresForeignIds)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 0, false, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), {}, kStartedAt);

    outbox.post(makeNotice("s", "t", "hello"));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    const std::string correlationId = sender.deliveries[0].correlation_id;

    DeliveryReceipt sent;
    sent.correlation_id = correlationId;
    sent.status = "sent";
    sent.message_id_raw = "123456";
    outbox.onReceipt(sent);

    const std::vector<OutreachRecord> afterSent = outbox.recent(1);
    ASSERT_EQ(afterSent.size(), 1U);
    EXPECT_EQ(afterSent[0].status, OutreachDeliveryStatus::Sent);
    EXPECT_EQ(afterSent[0].messageIdRaw, "123456");

    // 迟到的 unknown 不能把已定案的记录降级
    DeliveryReceipt lateUnknown;
    lateUnknown.correlation_id = correlationId;
    lateUnknown.status = "unknown";
    outbox.onReceipt(lateUnknown);
    EXPECT_EQ(outbox.recent(1)[0].status, OutreachDeliveryStatus::Sent);

    // 陌生 correlation_id 静默忽略，不影响任何记录
    DeliveryReceipt foreign;
    foreign.correlation_id = "outreach-1-9999";
    foreign.status = "failed";
    foreign.message_id_raw = "456";
    outbox.onReceipt(foreign);
    EXPECT_EQ(outbox.recent(1)[0].status, OutreachDeliveryStatus::Sent);
    EXPECT_EQ(outbox.recent(1)[0].messageIdRaw, "123456");

    outbox.post(makeNotice("s", "t2", "bye"));
    outbox.flush(2000);
    DeliveryReceipt failed;
    failed.correlation_id = sender.deliveries[1].correlation_id;
    failed.status = "failed";
    outbox.onReceipt(failed);
    const std::vector<OutreachRecord> allRecords = outbox.recent(10);
    const OutreachRecord *record = findRecord(allRecords, failed.correlation_id);
    ASSERT_NE(record, nullptr);
    EXPECT_EQ(record->status, OutreachDeliveryStatus::Failed);
}

TEST(OutreachOutboxTest, RecentReturnsChronologicalTailAndHonoursRingLimit)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 0, false, false));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    constexpr int kSendCount = 60;
    for (int i = 0; i < kSendCount; ++i)
        outbox.post(makeNotice("s", "t" + std::to_string(i), "n" + std::to_string(i)));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), static_cast<std::size_t>(kSendCount));

    const std::vector<OutreachRecord> all = outbox.recent(1000);
    ASSERT_EQ(all.size(), OutreachOutbox::kMaxRecords);
    EXPECT_EQ(all.front().text, "n" + std::to_string(kSendCount -
                                                      static_cast<int>(OutreachOutbox::kMaxRecords)));
    EXPECT_EQ(all.back().text, "n" + std::to_string(kSendCount - 1));

    const std::vector<OutreachRecord> tail = outbox.recent(5);
    ASSERT_EQ(tail.size(), 5U);
    EXPECT_EQ(tail.front().text, "n55");
    EXPECT_EQ(tail.back().text, "n59");
    EXPECT_TRUE(outbox.recent(0).empty());
}

// 延后重排要按原投递顺序：合并批次与单条消息混在一起时，放回队列的顺序也按入队序号，
// 而不是“合并批次总在前”。
TEST(OutreachOutboxTest, DeferredKeepsOriginalPostOrderAcrossMergedAndSingles)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("single", OutreachVoice::System, 0, false, true));
    registry.registerSource(makeSource("merge", OutreachVoice::System, 0, true, true));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    // 先把这一小时的名额用满
    for (int i = 0; i < 6; ++i)
        outbox.post(makeNotice("single", "fill" + std::to_string(i), "F" + std::to_string(i)));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 6U);

    // 投递顺序：S1、M1、S2、M2 —— 全部延后
    outbox.post(makeNotice("single", "s1", "S1"));
    outbox.post(makeNotice("merge", "m1", "M1"));
    outbox.post(makeNotice("single", "s2", "S2"));
    outbox.post(makeNotice("merge", "m2", "M2"));
    outbox.flush(1010);
    EXPECT_EQ(sender.deliveries.size(), 6U);

    // 名额空出：按投递顺序 S1 →（M1+M2 合并）→ S2
    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    ASSERT_EQ(sender.deliveries.size(), 9U);
    EXPECT_EQ(textOf(sender.deliveries[6]), "S1");
    EXPECT_EQ(textOf(sender.deliveries[7]), "M1\nM2");
    EXPECT_EQ(textOf(sender.deliveries[8]), "S2");
}

namespace
{
// 收下渲染任务先不跑，由测试决定什么时候跑；full 为真时一件都不收
struct ManualExecutor
{
    std::vector<std::function<void()>> tasks;
    bool full = false;

    OutreachOutbox::RenderExecutor submitter()
    {
        return [this](std::function<void()> task)
        {
            if (!full)
                tasks.push_back(std::move(task));
            return !full;
        };
    }
    void runAll()
    {
        for (const auto &task : std::exchange(tasks, {}))
            task();
    }
};

std::string renderPrompt(const OutreachRenderRequest &request) { return "渲染:" + request.prompt; }
}

// 模型还没写好，不经模型的消息（故障报警）已经发出去了，哪怕它是后投的
TEST(OutreachOutboxTest, SystemMessagesDoNotWaitForPersonaRendering)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona));
    registry.registerSource(makeSource("alert"));
    RecordingSender sender;
    ManualExecutor executor;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), renderPrompt, kStartedAt, executor.submitter());

    outbox.post(makeNotice("persona", "p", "早安"));
    outbox.post(makeNotice("alert", "a", "报警"));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "报警");

    executor.runAll();
    ASSERT_EQ(sender.deliveries.size(), 2U);
    EXPECT_EQ(textOf(sender.deliveries[1]), "渲染:早安");
}

// 冷却从交出去渲染时算起：写着的时候同一主题又投进来，不会发两条；没写成则退还冷却
TEST(OutreachOutboxTest, TopicIsOnCooldownWhileRenderingAndFreedOnFailure)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 3600));
    RecordingSender sender;
    ManualExecutor executor;
    std::string rendered;
    OutreachOutbox outbox(registry, sender, fixedRecipient(),
                          [&rendered](const OutreachRenderRequest &) { return rendered; }, kStartedAt,
                          executor.submitter());

    outbox.post(makeNotice("persona", "p", "prompt"));
    outbox.flush(1000);
    outbox.post(makeNotice("persona", "p", "prompt"));
    outbox.flush(1003);
    EXPECT_EQ(executor.tasks.size(), 1U);

    executor.runAll(); // 没写成
    EXPECT_TRUE(sender.deliveries.empty());
    rendered = "早";
    outbox.post(makeNotice("persona", "p", "prompt"));
    outbox.flush(1006);
    executor.runAll();
    EXPECT_EQ(sender.deliveries.size(), 1U);
}

// 执行器满了：消息留在队列里，占的名额与冷却都退还，空出来以后只发一次
TEST(OutreachOutboxTest, PersonaWaitsInTheQueueWhileTheExecutorIsFull)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 3600, false, true));
    RecordingSender sender;
    ManualExecutor executor;
    executor.full = true;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), renderPrompt, kStartedAt, executor.submitter());

    outbox.post(makeNotice("persona", "p", "早安"));
    // 轮数多过每小时名额：名额没退还的话，后面就发不出去了
    for (std::int64_t now = 1000; now < 1030; now += 3)
        outbox.flush(now);
    EXPECT_EQ(outbox.cooldownEntryCount(), 0U);

    executor.full = false;
    outbox.flush(1030);
    outbox.flush(1033);
    executor.runAll();
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "渲染:早安");
}

namespace
{
std::size_t countOf(const std::string &text, const std::string &part)
{
    std::size_t count = 0;
    std::size_t at = text.find(part);
    while (at != std::string::npos)
    {
        ++count;
        at = text.find(part, at + part.size());
    }
    return count;
}

// 跑一轮 flush，返回这期间打到控制台的日志
std::string flushAndCaptureLog(OutreachOutbox &outbox, std::int64_t now)
{
    testing::internal::CaptureStdout();
    outbox.flush(now);
    return testing::internal::GetCapturedStdout();
}

// 投 count 条计入每小时上限的消息并发出，占掉这么多名额
void useRateSlots(OutreachOutbox &outbox, const std::string &sourceId, std::size_t count,
                  std::int64_t now)
{
    for (std::size_t i = 0; i < count; ++i)
        outbox.post(makeNotice(sourceId, "fill" + std::to_string(i), "fill"));
    outbox.flush(now);
}

// 发送时调用给定的函数，用来观察“正在发送”那一刻出口的状态
class CallbackSender final : public MessageSenderPort
{
public:
    void deliver(OutboundDelivery delivery) override
    {
        if (onDeliver)
            onDeliver();
        deliveries.push_back(std::move(delivery));
    }

    std::function<void()> onDeliver;
    std::vector<OutboundDelivery> deliveries;
};
} // namespace

// 冷却的边界：差一秒还挡着，正好到点就放行
TEST(OutreachOutboxTest, CooldownEndsExactlyAtItsLength)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 60));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    outbox.post(makeNotice("s", "topic", "first"));
    outbox.flush(1000);
    outbox.post(makeNotice("s", "topic", "too early"));
    outbox.flush(1059);
    EXPECT_EQ(sender.deliveries.size(), 1U);

    outbox.post(makeNotice("s", "topic", "on time"));
    outbox.flush(1060);
    ASSERT_EQ(sender.deliveries.size(), 2U);
    EXPECT_EQ(textOf(sender.deliveries[1]), "on time");
}

// 冷却为 0 就是不去重：同一轮里主题相同的两条都发，冷却表里也不留条目
TEST(OutreachOutboxTest, ZeroCooldownNeverDropsRepeats)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s"));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    outbox.post(makeNotice("s", "topic", "a"));
    outbox.post(makeNotice("s", "topic", "b"));
    outbox.flush(1000);
    EXPECT_EQ(sender.deliveries.size(), 2U);
    EXPECT_EQ(outbox.cooldownEntryCount(), 0U);
}

// 两种去重各记各的调试日志
TEST(OutreachOutboxTest, DroppedRepeatsAreLoggedWithTheReason)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 60));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    outbox.post(makeNotice("s", "topic", "a"));
    outbox.post(makeNotice("s", "topic", "b"));
    const std::string sameRound = flushAndCaptureLog(outbox, 1000);
    outbox.post(makeNotice("s", "topic", "c"));
    const std::string onCooldown = flushAndCaptureLog(outbox, 1001);
    EXPECT_EQ(sender.deliveries.size(), 1U);
#ifdef DEBUG
    EXPECT_EQ(countOf(sameRound, "DEBUG: 主动消息去重：同一轮重复的来源 s topic=topic"), 1U) << sameRound;
    EXPECT_EQ(countOf(onCooldown, "DEBUG: 主动消息去重：来源 s 的 topic=topic 仍在冷却期内"), 1U)
        << onCooldown;
#endif
}

// 队列为空时不去问收件人；没有收件人只提示一次
TEST(OutreachOutboxTest, RecipientIsAskedOnlyWhenThereIsSomethingToSend)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s"));
    RecordingSender sender;
    int asked = 0;
    OutreachOutbox outbox(registry, sender,
                          [&asked]() -> std::optional<OutboundTarget>
                          {
                              ++asked;
                              return std::nullopt;
                          });

    outbox.flush(1000);
    EXPECT_EQ(asked, 0);

    const std::string notice = "INFO: 当前没有收件人，主动消息丢弃（本次运行只提示一次）";
    outbox.post(makeNotice("s", "t", "a"));
    EXPECT_EQ(countOf(flushAndCaptureLog(outbox, 1001), notice), 1U);
    outbox.post(makeNotice("s", "t", "b"));
    EXPECT_EQ(countOf(flushAndCaptureLog(outbox, 1002), notice), 0U);
    EXPECT_EQ(asked, 2);
}

// 没给收件人函数等于没有收件人
TEST(OutreachOutboxTest, MissingRecipientFunctionMeansNoRecipient)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s"));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, {});

    outbox.post(makeNotice("s", "t", "a"));
    outbox.flush(1000);
    EXPECT_TRUE(sender.deliveries.empty());
}

// 合并批次只占一个名额，不论里面有几条
TEST(OutreachOutboxTest, MergedBatchUsesOneRateSlot)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("merge", OutreachVoice::System, 0, true, true));
    registry.registerSource(makeSource("single", OutreachVoice::System, 0, false, true));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    outbox.post(makeNotice("merge", "m1", "M1"));
    outbox.post(makeNotice("merge", "m2", "M2"));
    outbox.post(makeNotice("merge", "m3", "M3"));
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "M1\nM2\nM3");

    // 剩下的名额正好比上限少一个
    useRateSlots(outbox, "single", OutreachOutbox::kMaxRateLimitedPerHour, 1001);
    EXPECT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour);
}

// 没有名额时，合并批次里只有计入上限的留下等；不计入的先合成一条发出，不被它们拖住
TEST(OutreachOutboxTest, OnlyRateLimitedPartsOfAMergedBatchWait)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("single", OutreachVoice::System, 0, false, true));
    registry.registerSource(makeSource("merge-free", OutreachVoice::System, 0, true, false));
    registry.registerSource(makeSource("merge-limited", OutreachVoice::System, 0, true, true));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());
    useRateSlots(outbox, "single", OutreachOutbox::kMaxRateLimitedPerHour, 1000);
    sender.deliveries.clear();

    outbox.post(makeNotice("merge-free", "f1", "F1"));
    outbox.post(makeNotice("merge-free", "f2", "F2"));
    outbox.flush(1010);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "F1\nF2");

    outbox.post(makeNotice("merge-free", "f3", "F3"));
    outbox.post(makeNotice("merge-limited", "l1", "L1"));
    outbox.post(makeNotice("merge-free", "f4", "F4"));
    outbox.flush(1020);
    ASSERT_EQ(sender.deliveries.size(), 2U);
    EXPECT_EQ(textOf(sender.deliveries[1]), "F3\nF4");

    // 名额回来以后又能合在一起，仍按投递顺序
    outbox.post(makeNotice("merge-free", "f5", "F5"));
    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    ASSERT_EQ(sender.deliveries.size(), 3U);
    EXPECT_EQ(textOf(sender.deliveries[2]), "L1\nF5");
}

// 合并批次里的每个主题都各自进入冷却
TEST(OutreachOutboxTest, EveryTopicInAMergedBatchGoesOnCooldown)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("merge", OutreachVoice::System, 60, true));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());

    outbox.post(makeNotice("merge", "m1", "M1"));
    outbox.post(makeNotice("merge", "m2", "M2"));
    outbox.flush(1000);
    EXPECT_EQ(outbox.cooldownEntryCount(), 2U);

    outbox.post(makeNotice("merge", "m1", "again"));
    outbox.post(makeNotice("merge", "m2", "again"));
    outbox.flush(1001);
    EXPECT_EQ(sender.deliveries.size(), 1U);
}

// 每小时上限的窗口边界：差一秒名额还没空出，正好一小时就空出
TEST(OutreachOutboxTest, RateSlotReturnsExactlyAfterTheWindow)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());
    useRateSlots(outbox, "limited", OutreachOutbox::kMaxRateLimitedPerHour + 1, 1000);
    ASSERT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour);

    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds - 1);
    EXPECT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour);
    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    EXPECT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour + 1);
}

// 名额用满只告警一次，之后每轮记调试日志；名额空出过再用满，重新告警
TEST(OutreachOutboxTest, RateLimitWarnsOncePerExhaustion)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    registry.registerSource(makeSource("merge", OutreachVoice::System, 0, true, true));
    RecordingSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());
    const std::string limit = std::to_string(OutreachOutbox::kMaxRateLimitedPerHour);
    const std::string warning = "WARNING: 主动消息已达到全局每小时上限（" + limit + " 条），本次 ";
    useRateSlots(outbox, "limited", OutreachOutbox::kMaxRateLimitedPerHour, 1000);

    // 合并批次按里面的条数算，不算作一条
    outbox.post(makeNotice("merge", "m1", "M1"));
    outbox.post(makeNotice("merge", "m2", "M2"));
    outbox.post(makeNotice("limited", "s", "S"));
    const std::string first = flushAndCaptureLog(outbox, 1001);
    EXPECT_EQ(countOf(first, warning + "3 条留到名额空出后再发"), 1U) << first;

    const std::string second = flushAndCaptureLog(outbox, 1002);
    EXPECT_EQ(countOf(second, "WARNING"), 0U) << second;
#ifdef DEBUG
    EXPECT_EQ(countOf(second, "DEBUG: 主动消息仍有 3 条在等全局名额"), 1U) << second;
#endif

    const std::int64_t nextHour = 1000 + OutreachOutbox::kRateWindowSeconds;
    for (std::size_t i = 0; i < OutreachOutbox::kMaxRateLimitedPerHour; ++i)
        outbox.post(makeNotice("limited", "more" + std::to_string(i), "more"));
    const std::string third = flushAndCaptureLog(outbox, nextHour);
    EXPECT_EQ(countOf(third, warning + "2 条留到名额空出后再发"), 1U) << third;
}

// 等名额的与等渲染的混在一起：放回队列时按投递顺序，日志里各报各的条数
TEST(OutreachOutboxTest, NoticesWaitingForSlotAndRendererKeepPostOrder)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    registry.registerSource(makeSource("persona", OutreachVoice::Persona));
    RecordingSender sender;
    ManualExecutor executor;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), renderPrompt, kStartedAt, executor.submitter());
    useRateSlots(outbox, "limited", OutreachOutbox::kMaxRateLimitedPerHour, 1000);
    sender.deliveries.clear();

    executor.full = true;
    outbox.post(makeNotice("persona", "p1", "P1"));
    outbox.post(makeNotice("limited", "s1", "S1"));
    outbox.post(makeNotice("persona", "p2", "P2"));
    outbox.post(makeNotice("limited", "s2", "S2"));
    const std::string log = flushAndCaptureLog(outbox, 1001);
    EXPECT_TRUE(sender.deliveries.empty());
    EXPECT_EQ(countOf(log, "本次 2 条留到名额空出后再发"), 1U) << log;
#ifdef DEBUG
    EXPECT_EQ(countOf(log, "DEBUG: 渲染执行器已满，2 条主动消息下一轮再试"), 1U) << log;
#endif

    // 不经渲染的先发出；两条 Persona 按投递顺序交给执行器
    executor.full = false;
    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    ASSERT_EQ(sender.deliveries.size(), 2U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "S1");
    EXPECT_EQ(textOf(sender.deliveries[1]), "S2");
    executor.runAll();
    ASSERT_EQ(sender.deliveries.size(), 4U);
    EXPECT_EQ(textOf(sender.deliveries[2]), "渲染:P1");
    EXPECT_EQ(textOf(sender.deliveries[3]), "渲染:P2");
}

// 发送在锁外：发送途中可以再投递、可以读状态；这时投进来的留到下一轮，排在延后的消息后面。
// System 消息交给发送通道之后才开始冷却
TEST(OutreachOutboxTest, SendingHoldsNoLockAndCooldownStartsAfterwards)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 60));
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    CallbackSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());
    useRateSlots(outbox, "limited", OutreachOutbox::kMaxRateLimitedPerHour, 1000);
    sender.deliveries.clear();

    std::vector<std::size_t> cooldownsWhileSending;
    sender.onDeliver = [&]
    {
        cooldownsWhileSending.push_back(outbox.cooldownEntryCount());
        if (cooldownsWhileSending.size() == 1)
            outbox.post(makeNotice("limited", "new", "发送途中投的"));
    };
    outbox.post(makeNotice("s", "t1", "a"));
    outbox.post(makeNotice("limited", "old", "延后的"));
    outbox.post(makeNotice("s", "t2", "b"));
    outbox.flush(1001);
    EXPECT_EQ(sender.deliveries.size(), 2U);
    EXPECT_EQ(cooldownsWhileSending, (std::vector<std::size_t>{0, 1}));

    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    ASSERT_EQ(sender.deliveries.size(), 4U);
    EXPECT_EQ(textOf(sender.deliveries[2]), "延后的");
    EXPECT_EQ(textOf(sender.deliveries[3]), "发送途中投的");
}

// 发送通道对某一条抛异常：那一条按没发成处理、不再重试，同一轮的其余照发，等名额的照样留着
TEST(OutreachOutboxTest, SenderExceptionOnlyLosesThatMessage)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("s", OutreachVoice::System, 3600));
    registry.registerSource(makeSource("limited", OutreachVoice::System, 0, false, true));
    CallbackSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());
    useRateSlots(outbox, "limited", OutreachOutbox::kMaxRateLimitedPerHour, 1000);
    sender.deliveries.clear();

    int attempts = 0;
    sender.onDeliver = [&attempts]
    {
        if (++attempts == 1)
            throw std::runtime_error("通道坏了");
    };
    outbox.post(makeNotice("limited", "wait1", "等名额一"));
    outbox.post(makeNotice("s", "bad", "一段私话"));
    outbox.post(makeNotice("s", "good", "照发"));
    outbox.post(makeNotice("limited", "wait2", "等名额二"));
    std::string log;
    EXPECT_NO_THROW(log = flushAndCaptureLog(outbox, 1001));
    ASSERT_EQ(sender.deliveries.size(), 1U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "照发");
    EXPECT_EQ(countOf(log, "没发成"), 1U) << log;
    EXPECT_EQ(countOf(log, "通道坏了"), 1U) << log;
    EXPECT_EQ(countOf(log, "一段私话"), 0U) << "正文不进日志：" << log;
    const std::vector<OutreachRecord> records = outbox.recent(2);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].status, OutreachDeliveryStatus::Failed);
    EXPECT_EQ(records[1].status, OutreachDeliveryStatus::Pending);

    outbox.flush(1000 + OutreachOutbox::kRateWindowSeconds);
    ASSERT_EQ(sender.deliveries.size(), 3U) << "没发成的那条不重试";
    EXPECT_EQ(textOf(sender.deliveries[1]), "等名额一");
    EXPECT_EQ(textOf(sender.deliveries[2]), "等名额二");
}

// 没发成就不占名额、不进冷却；合成一条的只占过一个名额，也只退一个
TEST(OutreachOutboxTest, FailedSendReturnsItsSlotAndCooldown)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("merge", OutreachVoice::System, 3600, true, true));
    registry.registerSource(makeSource("single", OutreachVoice::System, 0, false, true));
    CallbackSender sender;
    OutreachOutbox outbox(registry, sender, fixedRecipient());
    useRateSlots(outbox, "single", 2, 1000);

    sender.onDeliver = [] { throw std::runtime_error("通道坏了"); };
    outbox.post(makeNotice("merge", "m1", "M1"));
    outbox.post(makeNotice("merge", "m2", "M2"));
    EXPECT_NO_THROW(outbox.flush(1000));
    EXPECT_EQ(outbox.cooldownEntryCount(), 0U);

    sender.onDeliver = nullptr;
    sender.deliveries.clear();
    useRateSlots(outbox, "single", OutreachOutbox::kMaxRateLimitedPerHour, 1001);
    EXPECT_EQ(sender.deliveries.size(), OutreachOutbox::kMaxRateLimitedPerHour - 2);
}

// 渲染执行器抛异常同样只影响那一条：占的名额与冷却退还，后面的照交
TEST(OutreachOutboxTest, ExecutorExceptionOnlyLosesThatMessage)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 3600, false, true));
    registry.registerSource(makeSource("alert"));
    RecordingSender sender;
    int handedOver = 0;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), renderPrompt, kStartedAt,
                          [&handedOver](const std::function<void()> &task)
                          {
                              if (++handedOver == 1)
                                  throw std::runtime_error("执行器坏了");
                              task();
                              return true;
                          });
    outbox.post(makeNotice("persona", "p1", "提示词一"));
    outbox.post(makeNotice("persona", "p2", "提示词二"));
    outbox.post(makeNotice("alert", "a", "报警"));
    std::string log;
    EXPECT_NO_THROW(log = flushAndCaptureLog(outbox, 1000));
    ASSERT_EQ(sender.deliveries.size(), 2U);
    EXPECT_EQ(textOf(sender.deliveries[0]), "渲染:提示词二");
    EXPECT_EQ(textOf(sender.deliveries[1]), "报警");
    EXPECT_EQ(outbox.cooldownEntryCount(), 1U);
    EXPECT_EQ(countOf(log, "执行器坏了"), 1U) << log;
    EXPECT_EQ(countOf(log, "提示词一"), 0U) << "正文不进日志：" << log;

    outbox.flush(1003);
    EXPECT_EQ(handedOver, 2) << "没交出去的那条不重试";
}

// 渲染好了、发送时抛异常（在执行器的线程上）：同样按没发成处理，同一主题可以再投
TEST(OutreachOutboxTest, PersonaSendFailureFreesTheTopic)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 3600, false, true));
    CallbackSender sender;
    sender.onDeliver = [] { throw std::runtime_error("通道坏了"); };
    ManualExecutor executor;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), renderPrompt, kStartedAt, executor.submitter());
    outbox.post(makeNotice("persona", "p", "早安"));
    outbox.flush(1000);
    EXPECT_NO_THROW(executor.runAll());
    EXPECT_EQ(outbox.cooldownEntryCount(), 0U);
    ASSERT_EQ(outbox.recent(1).size(), 1U);
    EXPECT_EQ(outbox.recent(1)[0].status, OutreachDeliveryStatus::Failed);
}

// Persona 相反：交给执行器之前冷却就已经记上，交出去时也不持锁
TEST(OutreachOutboxTest, PersonaCooldownStartsBeforeHandingOver)
{
    OutreachSourceRegistry registry;
    registry.registerSource(makeSource("persona", OutreachVoice::Persona, 3600));
    RecordingSender sender;
    OutreachOutbox *self = nullptr;
    std::size_t cooldownsAtHandOver = 0;
    OutreachOutbox outbox(registry, sender, fixedRecipient(), renderPrompt, kStartedAt,
                          [&](std::function<void()> task)
                          {
                              cooldownsAtHandOver = self->cooldownEntryCount();
                              task();
                              return true;
                          });
    self = &outbox;

    outbox.post(makeNotice("persona", "p", "早安"));
    outbox.flush(1000);
    EXPECT_EQ(cooldownsAtHandOver, 1U);
    EXPECT_EQ(sender.deliveries.size(), 1U);
}
