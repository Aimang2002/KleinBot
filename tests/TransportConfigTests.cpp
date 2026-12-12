#include <gtest/gtest.h>

#include "Bootstrap/RuntimeSettings.h"
#include "Configuration/ConfigLoader.h"
#include "Network/TransportConfig.h"

#include "../Library/nlohmann/json.hpp"

#include <filesystem>
#include <fstream>

namespace
{
const char *validConfig = R"({
    "schema_version": 1,
    "bot": {"id": 10001, "manager_id": 10002, "name": "Klein"},
    "chat": {"default_model": "test-model"},
    "models": {"registry_path": "ModelsName.json"},
    "communication": {
        "protocol": {"type": "onebot"},
        "active_transport": "local",
        "transports": {
            "local": {
                "type": "reverse_websocket",
                "bind": "127.0.0.1",
                "port": 8600
            }
        }
    }
})";

bool hasDiagnostic(const ConfigLoadResult &result, ConfigSeverity severity, const std::string &path)
{
    for (const auto &diagnostic : result.diagnostics)
    {
        if (diagnostic.severity == severity && diagnostic.path == path)
            return true;
    }
    return false;
}
}

TEST(ConfigLoaderTest, DecodesTypedConfigurationAndDefaults)
{
    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadText(validConfig);

    ASSERT_TRUE(result.canStart());
    ASSERT_NE(result.config, nullptr);
    EXPECT_EQ(result.config->bot.id, 10001U);
    const RuntimeSettings runtime = buildRuntimeSettings(*result.config);
    // 专用端点的来源记成各自的配置路径，自检据此指到要改的那一项
    EXPECT_EQ(runtime.models.vision.source, "配置 models.vision");
    EXPECT_EQ(runtime.models.drawing.source, "配置 models.drawing");
    EXPECT_EQ(runtime.models.worker.source, "配置 models.worker");
    EXPECT_FALSE(result.config->chat.workerThreads.has_value());
    EXPECT_TRUE(runtime.messageExecution.dynamicScaling);
    EXPECT_GE(runtime.messageExecution.initialWorkerThreads, 1U);
    EXPECT_EQ(runtime.messageExecution.maxWorkerThreads,
              runtime.messageExecution.initialWorkerThreads * 4U);
    EXPECT_EQ(runtime.messageExecution.maxPendingMessages, 1024U);
    EXPECT_EQ(runtime.transport.mode, TransportMode::ReverseWebSocket);
    EXPECT_EQ(runtime.transport.reverseWebSocket.bindPort, 8600);
    EXPECT_EQ(runtime.transport.connectTimeoutMs, 5000);
}

TEST(ConfigLoaderTest, UsesSafeDefaultsForInvalidOptionalFields)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["chat"]["worker_threads"] = "many";

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    EXPECT_TRUE(result.canStart());
    ASSERT_NE(result.config, nullptr);
    EXPECT_FALSE(result.config->chat.workerThreads.has_value());
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::Warning, "chat.worker_threads"));
}

TEST(ConfigLoaderTest, UsesExplicitWorkerThreadCountAsFixedPool)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["chat"]["worker_threads"] = 6;

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    ASSERT_TRUE(result.canStart());
    ASSERT_TRUE(result.config->chat.workerThreads.has_value());
    EXPECT_EQ(*result.config->chat.workerThreads, 6U);
    const RuntimeSettings runtime = buildRuntimeSettings(*result.config);
    EXPECT_FALSE(runtime.messageExecution.dynamicScaling);
    EXPECT_EQ(runtime.messageExecution.initialWorkerThreads, 6U);
    EXPECT_EQ(runtime.messageExecution.maxWorkerThreads, 6U);
}

TEST(ConfigLoaderTest, QueueCapacityAndIdleTimeoutStayInternal)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["chat"]["max_pending_messages"] = 2048;
    document["chat"]["worker_idle_seconds"] = 45;

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    // 历史配置中的键不再被识别：按未知字段忽略并回落到程序内部定值
    ASSERT_TRUE(result.canStart());
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::Warning, "chat.max_pending_messages"));
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::Warning, "chat.worker_idle_seconds"));
    const RuntimeSettings runtime = buildRuntimeSettings(*result.config);
    EXPECT_EQ(runtime.messageExecution.maxPendingMessages,
              MessageExecutionOptions::kMaxPendingMessages);
    EXPECT_EQ(runtime.messageExecution.workerIdleSeconds,
              MessageExecutionOptions::kWorkerIdleSeconds);
}

TEST(ConfigLoaderTest, LegacyMemoryIdleSecondsKeyIsIgnoredAsUnknownField)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["memory"] = {{"enabled", true}, {"batch_turns", 5}, {"idle_seconds", 20}};

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    // idle_seconds 已更名 idle_minutes（单位改为分钟）：旧键按未知字段忽略
    ASSERT_TRUE(result.canStart());
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::Warning, "memory.idle_seconds"));
    ASSERT_NE(result.config, nullptr);
    EXPECT_EQ(result.config->memory.idleMinutes, 1U);
    EXPECT_EQ(result.config->memory.batchTurns, 5U);
}

TEST(ConfigLoaderTest, RejectsMissingActiveTransportButIgnoresUnknownFields)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["future_extension"] = true;
    document["communication"]["active_transport"] = "missing";

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    EXPECT_FALSE(result.canStart());
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::Warning, "$.future_extension"));
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::Fatal,
                              "communication.transports.missing"));
}

TEST(ConfigLoaderTest, DisablesIncompleteOptionalVoiceFeature)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["voice"] = {{"enabled", true}, {"host", "http://127.0.0.1"}};

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    EXPECT_TRUE(result.canStart());
    ASSERT_NE(result.config, nullptr);
    EXPECT_FALSE(result.config->voice.enabled);
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::FeatureDisabled, "voice"));
}

TEST(ConfigLoaderTest, MissingOptionalModelSecretDisablesFeatureWithoutBlockingStartup)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["models"]["drawing"] = {
        {"model", "image-model"},
        {"endpoint", "https://example.invalid"},
        {"api_standard", "OpenAI"},
        {"api_key", {{"from_env", "KLEINBOT_TEST_MISSING_SECRET"}}}
    };

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    EXPECT_TRUE(result.canStart());
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::FeatureDisabled,
                              "models.drawing.api_key"));
}

// 杂务模型注册表形态（2026-09-19）：只填 model、端点与密钥由注册表条目提供，
// 不再报"模型配置不完整"；显式全配的旧形态仍直连
TEST(ConfigLoaderTest, WorkerModelOnlyRegistryFormLoadsWithoutDiagnostics)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["models"]["worker"] = {{"model", "worker-model"}};

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    EXPECT_TRUE(result.canStart());
    EXPECT_FALSE(hasDiagnostic(result, ConfigSeverity::FeatureDisabled, "models.worker"));
    ASSERT_NE(result.config, nullptr);
    EXPECT_EQ(result.config->models.worker.model, "worker-model");
    EXPECT_TRUE(result.config->models.worker.endpoint.empty());
}

TEST(ConfigLoaderTest, WorkerExplicitEndpointFormRemainsDirect)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["models"]["worker"] = {
        {"model", "worker-model"},
        {"endpoint", "https://example.invalid"},
        {"api_standard", "OpenAI"}
    };

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    EXPECT_TRUE(result.canStart());
    EXPECT_FALSE(hasDiagnostic(result, ConfigSeverity::FeatureDisabled, "models.worker"));
    ASSERT_NE(result.config, nullptr);
    EXPECT_EQ(result.config->models.worker.endpoint, "https://example.invalid");
}

// 视觉/生图模型同样允许注册表形态（2026-10-31，ModelEndpointResolver）：只填注册名，
// 端点与密钥在调用时从注册表解析，不报"模型配置不完整"
TEST(ConfigLoaderTest, VisionAndDrawingModelOnlyRegistryFormLoadsWithoutDiagnostics)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["models"]["vision"] = {{"model", "vision-model"}};
    document["models"]["drawing"] = {{"model", "drawing-model"}};

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    EXPECT_TRUE(result.canStart());
    EXPECT_FALSE(hasDiagnostic(result, ConfigSeverity::FeatureDisabled, "models.vision"));
    EXPECT_FALSE(hasDiagnostic(result, ConfigSeverity::FeatureDisabled, "models.drawing"));
    ASSERT_NE(result.config, nullptr);
    EXPECT_EQ(result.config->models.vision.model, "vision-model");
    EXPECT_TRUE(result.config->models.vision.endpoint.empty());
    EXPECT_EQ(result.config->models.drawing.model, "drawing-model");
    EXPECT_TRUE(result.config->models.drawing.endpoint.empty());
}

TEST(ConfigLoaderTest, VisionPartialEndpointFormIsStillIncomplete)
{
    // 不是"只填名字"的半截全配形态仍按不完整处理（与 worker 一致）
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["models"]["vision"] = {
        {"model", "vision-model"},
        {"api_standard", "OpenAI"}
    };

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    EXPECT_TRUE(result.canStart());
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::FeatureDisabled, "models.vision"));
}

TEST(ConfigLoaderTest, DecodesHttpEventSignatureSecret)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["communication"]["active_transport"] = "http";
    document["communication"]["transports"]["http"] = {
        {"type", "http"},
        {"api", {{"base_url", "http://127.0.0.1:3000"}}},
        {"events", {
            {"bind", "127.0.0.1"},
            {"port", 4000},
            {"path", "/onebot/events"},
            {"secret", {{"literal", "event-secret"}}}
        }}
    };

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    ASSERT_TRUE(result.canStart());
    ASSERT_NE(result.config, nullptr);
    EXPECT_EQ(result.config->communication.activeProfile.eventSecret, "event-secret");
    const RuntimeSettings runtime = buildRuntimeSettings(*result.config);
    EXPECT_EQ(runtime.transport.http.eventSignatureSecret, "event-secret");
    EXPECT_TRUE(runtime.transport.http.eventAuthToken.empty());
}

TEST(TransportConfigTest, DisplayNamesFollowProtocolSideRole)
{
    // 展示名按协议端角色：forward_websocket = 协议端服务器，reverse_websocket = 协议端客户端
    EXPECT_EQ(transportModeDisplayName(TransportMode::ForwardWebSocket), "服务器模式");
    EXPECT_EQ(transportModeDisplayName(TransportMode::ReverseWebSocket), "客户端模式");
    EXPECT_EQ(transportModeDisplayName(TransportMode::Http), "HTTP");
}

TEST(ConfigLoaderTest, WarnsWhenForwardAndReverseWebSocketShareAnAddress)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["communication"]["transports"]["forward"] = {
        {"type", "forward_websocket"},
        {"host", "localhost"},
        {"port", 8600}
    };

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    // 回环别名也算同地址；只告警不阻断（非活动档案不参与监听）
    ASSERT_TRUE(result.canStart());
    EXPECT_TRUE(hasDiagnostic(result, ConfigSeverity::Warning,
                              "communication.transports.local.port"));
}

TEST(ConfigLoaderTest, DoesNotWarnWhenForwardAndReverseWebSocketUseDifferentPorts)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["communication"]["transports"]["forward"] = {
        {"type", "forward_websocket"},
        {"host", "127.0.0.1"},
        {"port", 3001}
    };

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    ASSERT_TRUE(result.canStart());
    EXPECT_FALSE(hasDiagnostic(result, ConfigSeverity::Warning,
                               "communication.transports.local.port"));
}

TEST(ConfigLoaderTest, UsesLegacyEventAccessTokenAsSignatureSecret)
{
    nlohmann::json document = nlohmann::json::parse(validConfig);
    document["communication"]["active_transport"] = "http";
    document["communication"]["transports"]["http"] = {
        {"type", "http"},
        {"api", {{"base_url", "http://127.0.0.1:3000"}}},
        {"events", {
            {"port", 4000},
            {"access_token", {{"literal", "legacy-token"}}}
        }}
    };

    ConfigLoader loader;
    const ConfigLoadResult result = loader.loadDocument(document);

    ASSERT_TRUE(result.canStart());
    const RuntimeSettings runtime = buildRuntimeSettings(*result.config);
    EXPECT_EQ(runtime.transport.http.eventAuthToken, "legacy-token");
    EXPECT_EQ(runtime.transport.http.eventSignatureSecret, "legacy-token");
}
