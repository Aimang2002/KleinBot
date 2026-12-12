#include <gtest/gtest.h>

#include "ModelApiCaller/Dock.hpp"
#include "ModelApiCaller/ModelHealth.h"
#include "Network/CurlRequestControl.h"
#include "Port/HealthReporter.h"

#include <curl/curl.h>

#include <string>
#include <utility>
#include <vector>

namespace
{
// 记录上报内容的假端口
class RecordingReporter final : public HealthReporter
{
public:
    void report(HealthSignal signal) override { signals.push_back(std::move(signal)); }

    std::vector<HealthSignal> signals;
};

// 按预设答复的假适配器：不联网，只把构造时给的响应返回
class StubPort final : public LLMPort
{
public:
    explicit StubPort(ChatResponse response) : response(std::move(response)) {}

    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &) override
    {
        ++chatCalls;
        return response;
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        VisionResponse vision;
        vision.code = response.code;
        vision.cancelled = response.cancelled;
        vision.error_message = response.error_message;
        vision.content = response.content;
        return vision;
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override
    {
        ImageResponse image;
        image.code = response.code;
        image.cancelled = response.cancelled;
        image.error_message = response.error_message;
        image.image_base64 = response.content;
        return image;
    }

    int chatCalls = 0;

private:
    ChatResponse response;
};

ChatResponse answer(int code, const std::string &error = {})
{
    ChatResponse response;
    response.code = code;
    response.error_message = error;
    if (code == 200)
        response.content = "好";
    return response;
}
} // namespace

TEST(ModelHealthTest, AttentionCodesAreTheOnesThatNeverHealByThemselves)
{
    // -1 是“配置里写了不认识的 API 标准”：本地配置错误，改配置才会好，归 NeedsAttention
    for (int code : {-1, 401, 402, 403, 404})
        EXPECT_EQ(model_health::classify(code), HealthSeverity::NeedsAttention) << code;

    // 网络/超时（0）、408、409、425、429、5xx 与其它非 2xx 都可能自己恢复
    for (int code : {0, 408, 409, 425, 429, 500, 502, 503, 504, 418})
        EXPECT_EQ(model_health::classify(code), HealthSeverity::Transient) << code;
}

TEST(ModelHealthTest, ReportFillsSubjectCodeAndDetail)
{
    RecordingReporter reporter;

    model_health::reportCallResult(reporter, "m1", 200, false, "");
    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_EQ(reporter.signals[0].sourceId, "model");
    EXPECT_EQ(reporter.signals[0].subject, "m1");
    EXPECT_TRUE(reporter.signals[0].ok);

    model_health::reportCallResult(reporter, "m2", 402, false, "余额不足");
    ASSERT_EQ(reporter.signals.size(), 2U);
    EXPECT_FALSE(reporter.signals[1].ok);
    EXPECT_EQ(reporter.signals[1].severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(reporter.signals[1].code, 402);
    EXPECT_EQ(reporter.signals[1].detail, "余额不足");

    model_health::reportCallResult(reporter, "m3", 0, false, "连接超时");
    ASSERT_EQ(reporter.signals.size(), 3U);
    EXPECT_EQ(reporter.signals[2].severity, HealthSeverity::Transient);
    EXPECT_EQ(reporter.signals[2].code, 0);
}

TEST(ModelHealthTest, CancelledCallIsNotReported)
{
    RecordingReporter reporter;
    model_health::reportCallResult(reporter, "m1", 0, true, "已取消");
    EXPECT_TRUE(reporter.signals.empty());
}

TEST(ModelHealthTest, DockReportsEveryChatCallEnding)
{
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    RecordingReporter reporter;
    dock.setHealthReporter(&reporter);

    ChatModel model;
    model.api_standard = "Fake";
    ChatRequest request;

    dock.registerStandard("Fake", std::make_unique<StubPort>(answer(200)));
    const ChatResponse ok = dock.RequestChat(model, "model-a", request);
    EXPECT_EQ(ok.code, 200);
    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_EQ(reporter.signals[0].subject, "model-a");
    EXPECT_TRUE(reporter.signals[0].ok);

    dock.registerStandard("Fake", std::make_unique<StubPort>(answer(402, "余额不足")));
    dock.RequestChat(model, "model-a", request);
    ASSERT_EQ(reporter.signals.size(), 2U);
    EXPECT_FALSE(reporter.signals[1].ok);
    EXPECT_EQ(reporter.signals[1].severity, HealthSeverity::NeedsAttention);

    dock.registerStandard("Fake", std::make_unique<StubPort>(answer(503, "上游不可用")));
    dock.RequestChat(model, "model-b", request);
    ASSERT_EQ(reporter.signals.size(), 3U);
    EXPECT_EQ(reporter.signals[2].subject, "model-b");
    EXPECT_EQ(reporter.signals[2].severity, HealthSeverity::Transient);
}

TEST(ModelHealthTest, DockReportsCancelledAsNothing)
{
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    RecordingReporter reporter;
    dock.setHealthReporter(&reporter);

    ChatResponse cancelled;
    cancelled.cancelled = true;
    dock.registerStandard("Fake", std::make_unique<StubPort>(cancelled));

    ChatModel model;
    model.api_standard = "Fake";
    dock.RequestChat(model, "model-a", ChatRequest{});
    EXPECT_TRUE(reporter.signals.empty());
}

TEST(ModelHealthTest, DockReportsVisionAndDrawThroughTheSameSeam)
{
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    RecordingReporter reporter;
    dock.setHealthReporter(&reporter);

    ChatModel model;
    model.api_standard = "Fake";

    dock.registerStandard("Fake", std::make_unique<StubPort>(answer(429, "限流")));
    dock.RequestVision(model, "vision-model", "看图", "aGVsbG8=");
    dock.RequestDraw(model, "draw-model", "画图");

    ASSERT_EQ(reporter.signals.size(), 2U);
    EXPECT_EQ(reporter.signals[0].subject, "vision-model");
    EXPECT_EQ(reporter.signals[0].severity, HealthSeverity::Transient);
    EXPECT_EQ(reporter.signals[1].subject, "draw-model");
    EXPECT_EQ(reporter.signals[1].severity, HealthSeverity::Transient);
}

TEST(ModelHealthTest, EndpointOverloadReportsOnceWithTheEndpointModelName)
{
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    RecordingReporter reporter;
    dock.setHealthReporter(&reporter);
    dock.registerStandard("Fake", std::make_unique<StubPort>(answer(200)));

    ModelEndpointOptions endpoint;
    endpoint.model = "endpoint-model";
    endpoint.endpoint = "https://example.test/chat";
    endpoint.apiStandard = "Fake";
    dock.RequestChat(endpoint, ChatRequest{});

    ASSERT_EQ(reporter.signals.size(), 1U); // 便捷重载最终汇到 ChatModel 版本，不重复上报
    EXPECT_EQ(reporter.signals[0].subject, "endpoint-model");
}

// 判定器/回想那类“调用方设了短超时、到点我们自己掐掉”的调用：与取消一样不算故障
TEST(ModelHealthTest, ExpectedLocalTimeoutIsRecognised)
{
    ChatRequest shortTimeout;
    shortTimeout.timeout_ms = 60000;
    ChatResponse localTimeout;
    localTimeout.code = 504;
    localTimeout.error_message = CurlRequestControl::failureMessage(CURLE_OPERATION_TIMEDOUT);

    EXPECT_TRUE(model_health::isExpectedLocalTimeout(shortTimeout, localTimeout));

    // 没设短超时：504 就算真的故障
    ChatRequest defaultTimeout;
    defaultTimeout.timeout_ms = 0;
    EXPECT_FALSE(model_health::isExpectedLocalTimeout(defaultTimeout, localTimeout));

    // 供应商自己回的 504：走响应体解析，文案不是本地超时那一句
    ChatResponse upstreamGatewayTimeout = localTimeout;
    upstreamGatewayTimeout.error_message = "Gateway Timeout";
    EXPECT_FALSE(model_health::isExpectedLocalTimeout(shortTimeout, upstreamGatewayTimeout));

    // 不是 504 就谈不上“本地超时”
    ChatResponse serverError = localTimeout;
    serverError.code = 503;
    EXPECT_FALSE(model_health::isExpectedLocalTimeout(shortTimeout, serverError));
}

TEST(ModelHealthTest, ExpectedLocalTimeoutIsNotReported)
{
    RecordingReporter reporter;
    model_health::reportCallResult(reporter, "m1", 504, false, "timeout", true);
    EXPECT_TRUE(reporter.signals.empty());

    model_health::reportCallResult(reporter, "m1", 504, false, "timeout", false);
    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_FALSE(reporter.signals[0].ok);
    EXPECT_EQ(reporter.signals[0].severity, HealthSeverity::Transient);
}

// Dock 里真走一遍：调用方给了短超时、适配器回了本地超时 → 不上报
TEST(ModelHealthTest, DockSkipsExpectedLocalTimeout)
{
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    RecordingReporter reporter;
    dock.setHealthReporter(&reporter);

    ChatResponse localTimeout;
    localTimeout.code = 504;
    localTimeout.error_message = CurlRequestControl::failureMessage(CURLE_OPERATION_TIMEDOUT);
    dock.registerStandard("Fake", std::make_unique<StubPort>(localTimeout));

    ChatModel model;
    model.api_standard = "Fake";

    ChatRequest shortTimeout;
    shortTimeout.timeout_ms = 60000;
    dock.RequestChat(model, "model-a", shortTimeout);
    EXPECT_TRUE(reporter.signals.empty());

    // 同样的响应，但调用方没设短超时：算真故障
    dock.RequestChat(model, "model-a", ChatRequest{});
    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_EQ(reporter.signals[0].severity, HealthSeverity::Transient);
}

TEST(ModelHealthTest, UnknownApiStandardIsNeedsAttention)
{
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    RecordingReporter reporter;
    dock.setHealthReporter(&reporter);

    ChatModel model;
    model.api_standard = "Missing";
    const ChatResponse response = dock.RequestChat(model, "model-x", ChatRequest{});
    EXPECT_EQ(response.code, -1);
    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_FALSE(reporter.signals[0].ok);
    EXPECT_EQ(reporter.signals[0].severity, HealthSeverity::NeedsAttention);
    EXPECT_EQ(reporter.signals[0].code, -1);
}

TEST(ModelHealthTest, DockKeepsWorkingWithoutAReporter)
{
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    dock.registerStandard("Fake", std::make_unique<StubPort>(answer(200)));
    ChatModel model;
    model.api_standard = "Fake";
    EXPECT_EQ(dock.RequestChat(model, "model-a", ChatRequest{}).code, 200);

    // 传 nullptr 回到空对象，不崩
    dock.setHealthReporter(nullptr);
    EXPECT_EQ(dock.RequestChat(model, "model-a", ChatRequest{}).code, 200);
}

// 同名模型可能来自不同配置：跟踪对象带上来源，建议也指到那一处（线上那次就是
// 看图直连配置里的密钥失效，而注册表里同名模型的密钥是好的）
TEST(ModelHealthTest, SubjectAndAdvicePointAtTheSource)
{
    RecordingReporter reporter;
    model_health::reportCallResult(reporter, "deepseek-flash", 401, false, "invalid key", false,
                                   "配置 models.vision");
    model_health::reportCallResult(reporter, "deepseek-flash", 200, false, "", false,
                                   "配置 models.vision");
    model_health::reportCallResult(reporter, "deepseek-flash", 200, false, "", false,
                                   "模型注册表里 api.deepseek.com 那一项");

    ASSERT_EQ(reporter.signals.size(), 3U);
    EXPECT_EQ(reporter.signals[0].subject, "deepseek-flash，配置 models.vision");
    EXPECT_NE(reporter.signals[0].hint.find("请检查配置 models.vision 里的密钥"), std::string::npos);
    EXPECT_EQ(reporter.signals[1].subject, reporter.signals[0].subject)
        << "同一来源的成功与失败要计在同一个对象上";
    EXPECT_NE(reporter.signals[2].subject, reporter.signals[0].subject)
        << "来源不同就是不同的对象";
    EXPECT_TRUE(reporter.signals[1].hint.empty()) << "成功不带建议";
}

TEST(ModelHealthTest, AdviceSaysWhatToDoForEachCode)
{
    const std::string where = "配置 models.vision";
    EXPECT_NE(model_health::adviceFor(401, where).find("密钥无效"), std::string::npos);
    EXPECT_NE(model_health::adviceFor(402, where).find("余额不足"), std::string::npos);
    EXPECT_NE(model_health::adviceFor(403, where).find("没有权限"), std::string::npos);
    EXPECT_NE(model_health::adviceFor(404, where).find("模型名或接口地址"), std::string::npos);
    EXPECT_NE(model_health::adviceFor(-1, where).find("API 标准"), std::string::npos);
    EXPECT_NE(model_health::adviceFor(503, where).find("通常会自己恢复"), std::string::npos);
    for (int code : {401, 402, 403, 404, -1, 503})
        EXPECT_NE(model_health::adviceFor(code, where).find(where), std::string::npos) << code;
    EXPECT_NE(model_health::adviceFor(401, "").find("该模型的配置"), std::string::npos);
    // 英文结尾的来源后面补一个空格再接中文
    EXPECT_NE(model_health::adviceFor(401, where).find("请检查配置 models.vision 里的密钥"),
              std::string::npos);
    // -1 不只是“标准写错”，400 一类是请求被拒、不是“会自己恢复”
    EXPECT_NE(model_health::adviceFor(-1, where).find("不支持这次调用"), std::string::npos);
    for (int code : {400, 413, 422})
    {
        const std::string advice = model_health::adviceFor(code, where);
        EXPECT_NE(advice.find("请求被拒绝"), std::string::npos) << code;
        EXPECT_EQ(advice.find("自己恢复"), std::string::npos) << code;
    }
    // 中文来源不补空格，英文结尾才补
    EXPECT_NE(model_health::adviceFor(401, "模型注册表里 a.example.com 那一项")
                  .find("那一项里的密钥"),
              std::string::npos);
}

TEST(ModelHealthTest, DockReportsTheEndpointSource)
{
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    RecordingReporter reporter;
    dock.setHealthReporter(&reporter);
    dock.registerStandard("Fake", std::make_unique<StubPort>(answer(401, "invalid key")));

    ModelEndpointOptions endpoint;
    endpoint.model = "deepseek-flash";
    endpoint.endpoint = "https://example.test/chat";
    endpoint.apiStandard = "Fake";
    endpoint.source = "配置 models.vision";
    dock.RequestVision(endpoint, "看看", "aGVsbG8=");

    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_EQ(reporter.signals[0].subject, "deepseek-flash，配置 models.vision");
    EXPECT_EQ(reporter.signals[0].severity, HealthSeverity::NeedsAttention);
    EXPECT_NE(reporter.signals[0].hint.find("配置 models.vision"), std::string::npos);
}
