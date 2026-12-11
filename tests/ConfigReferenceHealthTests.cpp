#include <gtest/gtest.h>

#include "Bootstrap/ConfigReferenceHealth.h"
#include "Configuration/SchemaConfig.h"
#include "Port/HealthReporter.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace
{
class RecordingReporter final : public HealthReporter
{
public:
    void report(HealthSignal signal) override { signals.push_back(std::move(signal)); }

    const HealthSignal *find(const std::string &subject) const
    {
        const auto found = std::find_if(signals.begin(), signals.end(),
                                        [&subject](const HealthSignal &signal)
                                        { return signal.subject == subject; });
        return found == signals.end() ? nullptr : &*found;
    }

    std::size_t count(const std::string &subject) const
    {
        return static_cast<std::size_t>(std::count_if(
            signals.begin(), signals.end(),
            [&subject](const HealthSignal &signal) { return signal.subject == subject; }));
    }

    void clear() { signals.clear(); }

    std::vector<HealthSignal> signals;
};

SchemaConfig baseConfig()
{
    SchemaConfig config;
    config.chat.defaultModel = "chat-default";
    config.memory.model = config.chat.defaultModel;
    return config;
}
}

// 硬引用缺模型：这个键上报 NeedsAttention 失败，带诊断原文
TEST(ConfigReferenceHealthTest, ErrorDiagnosticBecomesAttentionFailure)
{
    SchemaConfig config = baseConfig();
    config.chat.defaultModel = "missing-model";
    config.memory.model = "missing-model";

    RecordingReporter reporter;
    ConfigReferenceHealth health(reporter);
    health.poll(config, {"other-model"});

    const HealthSignal *signal = reporter.find("chat.default_model");
    ASSERT_NE(signal, nullptr);
    EXPECT_EQ(signal->sourceId, "config");
    EXPECT_FALSE(signal->ok);
    EXPECT_EQ(signal->severity, HealthSeverity::NeedsAttention);
    EXPECT_NE(signal->detail.find("missing-model"), std::string::npos);
    EXPECT_EQ(health.trackedFailureCount(), 1U);
}

// 修好之后同一个键上报一次 ok：汇总器据此发“已恢复”；之后不再反复报 ok
TEST(ConfigReferenceHealthTest, FixedReferenceIsReportedHealthyOnce)
{
    SchemaConfig config = baseConfig();
    config.chat.defaultModel = "missing-model";
    config.memory.model = "missing-model";
    RecordingReporter reporter;
    ConfigReferenceHealth health(reporter);

    health.poll(config, {"other-model"});
    ASSERT_FALSE(reporter.find("chat.default_model")->ok);

    config.chat.defaultModel = "other-model";
    config.memory.model = "other-model";
    reporter.clear();
    health.poll(config, {"other-model"});

    const HealthSignal *signal = reporter.find("chat.default_model");
    ASSERT_NE(signal, nullptr);
    EXPECT_TRUE(signal->ok);
    EXPECT_EQ(signal->sourceId, "config");
    EXPECT_EQ(health.trackedFailureCount(), 0U);

    // 再查一轮：已经不是失败键，不再上报成功（不给汇总器刷成功样本）
    reporter.clear();
    health.poll(config, {"other-model"});
    EXPECT_TRUE(reporter.signals.empty());
}

// 软引用的 Warning 有回退，不算坏；它没报过失败，所以也不会被报 ok
TEST(ConfigReferenceHealthTest, SoftReferenceWarningIsNotReported)
{
    SchemaConfig config = baseConfig();
    config.affect.enabled = true;
    config.affect.policy = "judge";
    config.affect.judgeModel = "judge-missing";

    RecordingReporter reporter;
    ConfigReferenceHealth health(reporter);
    health.poll(config, {"chat-default"});

    EXPECT_EQ(reporter.find("affect.judge_model"), nullptr);
    EXPECT_TRUE(reporter.signals.empty());
    EXPECT_EQ(health.trackedFailureCount(), 0U);
}

// 注册表为空（首次部署还没有表）：整轮跳过，一条也不报，失败记忆也不动
TEST(ConfigReferenceHealthTest, EmptyRegistrySkipsTheWholeRound)
{
    SchemaConfig config = baseConfig();
    config.chat.defaultModel = "missing-model";

    RecordingReporter reporter;
    ConfigReferenceHealth health(reporter);
    health.poll(config, {});
    EXPECT_TRUE(reporter.signals.empty());
    EXPECT_EQ(health.trackedFailureCount(), 0U);

    // 先记下一个失败键，再遇到空注册表：记忆保留，注册表回来后仍会重新报
    config.chat.defaultModel = "chat-default";
    config.chat.defaultModel = "missing-model";
    health.poll(config, {"other-model"});
    ASSERT_EQ(health.trackedFailureCount(), 1U);
    reporter.clear();
    health.poll(config, {});
    EXPECT_TRUE(reporter.signals.empty());
    EXPECT_EQ(health.trackedFailureCount(), 1U);
}

// 只有真的报过失败的键才会被报 ok：没坏过的键既不报失败也不报成功
TEST(ConfigReferenceHealthTest, HealthyKeysAreNotReportedAtAll)
{
    SchemaConfig config = baseConfig();
    RecordingReporter reporter;
    ConfigReferenceHealth health(reporter);
    health.poll(config, {"chat-default"});
    EXPECT_TRUE(reporter.signals.empty());

    // 没启用的功能、直连旧形态的键都不会被当成“失败”或“恢复”
    config.affect.enabled = false;
    config.affect.judgeModel = "judge-missing";
    config.models.vision.endpoint = "https://example.test/vision";
    config.models.vision.model = "direct-model";
    health.poll(config, {"chat-default"});
    EXPECT_TRUE(reporter.signals.empty());
}

// 一次坏多个键：每个都记下来，修好一个就只报那一个恢复
TEST(ConfigReferenceHealthTest, MultipleFailuresRecoverIndependently)
{
    SchemaConfig config = baseConfig();
    config.chat.defaultModel = "missing-chat";
    config.memory.model = "missing-chat"; // 与默认模型同名，只由 chat.default_model 报一次
    config.models.vision.model = "missing-vision";

    RecordingReporter reporter;
    ConfigReferenceHealth health(reporter);
    health.poll(config, {"other-model"});
    EXPECT_EQ(health.trackedFailureCount(), 2U);
    EXPECT_TRUE(reporter.find("chat.default_model") != nullptr);
    EXPECT_TRUE(reporter.find("models.vision.model") != nullptr);

    config.chat.defaultModel = "other-model";
    config.memory.model = "other-model";
    reporter.clear();
    health.poll(config, {"other-model"});

    ASSERT_NE(reporter.find("chat.default_model"), nullptr);
    EXPECT_TRUE(reporter.find("chat.default_model")->ok);
    ASSERT_NE(reporter.find("models.vision.model"), nullptr);
    EXPECT_FALSE(reporter.find("models.vision.model")->ok);
    EXPECT_EQ(reporter.count("models.vision.model"), 1U); // 仍坏着就继续报失败
    EXPECT_EQ(health.trackedFailureCount(), 1U);
}
