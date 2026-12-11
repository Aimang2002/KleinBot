#include <gtest/gtest.h>

#include "Bootstrap/HealthAlertPump.h"
#include "Health/HealthAggregator.h"
#include "Health/HealthProfileRegistry.h"
#include "Health/HealthTypes.h"
#include "Outreach/OutreachOutbox.h"
#include "Outreach/OutreachSourceRegistry.h"
#include "Port/MessageSenderPort.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{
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

HealthProfile modelProfile()
{
    HealthProfile profile;
    profile.id = "model";
    profile.displayName = "模型";
    profile.attentionWindowSeconds = 300;
    profile.attentionMinFailures = 3;
    profile.attentionMinRatio = 0.5;
    profile.recoverySuccesses = 3;
    profile.recoveryQuietSeconds = 0;
    profile.minOutageToReportSeconds = 0;
    profile.alertCooldownSeconds = 3600;
    return profile;
}

HealthSignal failure(const std::string &subject)
{
    HealthSignal signal;
    signal.sourceId = "model";
    signal.subject = subject;
    signal.ok = false;
    signal.severity = HealthSeverity::NeedsAttention;
    signal.code = 402;
    signal.detail = "余额不足";
    return signal;
}
} // namespace

// 关着时不 collect、也不投递：汇总器只累积样本
TEST(HealthAlertPumpTest, DisabledDoesNotCollectOrPost)
{
    HealthProfileRegistry profiles;
    profiles.registerProfile(modelProfile());
    HealthAggregator health(profiles);

    OutreachSourceRegistry sources;
    sources.registerSource(
        {health_alert_pump::kOutreachSourceId, OutreachVoice::System, 0, true, true});
    RecordingSender sender;
    OutreachOutbox outbox(sources, sender,
                          []() -> std::optional<OutboundTarget>
                          { return DirectMessageTarget{"pump-target"}; });

    for (int i = 0; i < 3; ++i)
        health.report(failure("m1"));

    health_alert_pump::pumpHealthAlerts(health, outbox, false, 1000);
    EXPECT_TRUE(sender.deliveries.empty());
    EXPECT_TRUE(outbox.recent(10).empty());
}

// 打开后按窗口照常判定：关着时攒下的失败，打开就补报
TEST(HealthAlertPumpTest, EnabledReportsAccumulatedFailures)
{
    HealthProfileRegistry profiles;
    profiles.registerProfile(modelProfile());
    HealthAggregator health(profiles);

    OutreachSourceRegistry sources;
    sources.registerSource(
        {health_alert_pump::kOutreachSourceId, OutreachVoice::System, 0, true, true});
    RecordingSender sender;
    OutreachOutbox outbox(sources, sender,
                          []() -> std::optional<OutboundTarget>
                          { return DirectMessageTarget{"pump-target"}; });

    for (int i = 0; i < 3; ++i)
        health.report(failure("m1"));

    // 关着几轮：不报
    health_alert_pump::pumpHealthAlerts(health, outbox, false, 1000);
    health_alert_pump::pumpHealthAlerts(health, outbox, false, 1010);
    EXPECT_TRUE(sender.deliveries.empty());

    // 打开：这一轮的 collect 就把报警补上
    health_alert_pump::pumpHealthAlerts(health, outbox, true, 1020);
    outbox.flush(1020);
    ASSERT_EQ(sender.deliveries.size(), 1U);
    const std::string text = textOf(sender.deliveries[0]);
    EXPECT_NE(text.find("【自检】"), std::string::npos);
    EXPECT_NE(text.find("模型"), std::string::npos);
    EXPECT_NE(text.find("m1"), std::string::npos);
    EXPECT_NE(text.find("余额不足"), std::string::npos);
}

// 事件被翻译成出口的 health 来源与 "health:<source>:<subject>" 主题
TEST(HealthAlertPumpTest, PostsThroughHealthOutreachSourceWithStableTopic)
{
    HealthProfileRegistry profiles;
    profiles.registerProfile(modelProfile());
    HealthAggregator health(profiles);

    OutreachSourceRegistry sources;
    sources.registerSource(
        {health_alert_pump::kOutreachSourceId, OutreachVoice::System, 0, true, true});
    RecordingSender sender;
    OutreachOutbox outbox(sources, sender,
                          []() -> std::optional<OutboundTarget>
                          { return DirectMessageTarget{"pump-target"}; });

    for (int i = 0; i < 3; ++i)
        health.report(failure("m1"));
    health_alert_pump::pumpHealthAlerts(health, outbox, true, 1000);
    outbox.flush(1000);

    ASSERT_EQ(sender.deliveries.size(), 1U);
    const auto *target = std::get_if<DirectMessageTarget>(&sender.deliveries[0].target);
    ASSERT_NE(target, nullptr);
    EXPECT_EQ(target->user_id, "pump-target");

    const std::vector<OutreachRecord> records = outbox.recent(1);
    ASSERT_EQ(records.size(), 1U);
    ASSERT_EQ(records[0].origins.size(), 1U);
    EXPECT_EQ(records[0].origins[0].sourceId, health_alert_pump::kOutreachSourceId);
    EXPECT_EQ(records[0].origins[0].topic, "health:model:m1");
}

// 关着时不推进冷却：关着期间不会把“刚报过”的冷却走完，打开后不会立刻重复报
TEST(HealthAlertPumpTest, DisabledDoesNotAdvanceCooldownState)
{
    HealthProfileRegistry profiles;
    profiles.registerProfile(modelProfile());
    HealthAggregator health(profiles);

    OutreachSourceRegistry sources;
    sources.registerSource(
        {health_alert_pump::kOutreachSourceId, OutreachVoice::System, 0, true, true});
    RecordingSender sender;
    OutreachOutbox outbox(sources, sender,
                          []() -> std::optional<OutboundTarget>
                          { return DirectMessageTarget{"pump-target"}; });

    for (int i = 0; i < 3; ++i)
        health.report(failure("m1"));
    health_alert_pump::pumpHealthAlerts(health, outbox, true, 1000);
    outbox.flush(1000);
    ASSERT_EQ(sender.deliveries.size(), 1U);

    // 关掉：即使又积累了失败，也不判定（冷却不会被推进）
    for (int i = 0; i < 3; ++i)
        health.report(failure("m1"));
    health_alert_pump::pumpHealthAlerts(health, outbox, false, 1010);
    outbox.flush(1010);
    EXPECT_EQ(sender.deliveries.size(), 1U);

    // 重新打开但还在冷却期内：仍然不重复报
    health_alert_pump::pumpHealthAlerts(health, outbox, true, 1020);
    outbox.flush(1020);
    EXPECT_EQ(sender.deliveries.size(), 1U);
}
