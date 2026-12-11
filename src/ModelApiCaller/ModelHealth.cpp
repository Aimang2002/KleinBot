#include "ModelHealth.h"

#include "../Network/CurlRequestControl.h"

#include <utility>

namespace model_health
{
HealthSeverity classify(int code)
{
    switch (code)
    {
    case -1:  // 配置里写了不认识的 API 标准：本地配置错误，改配置才会好
    case 401: // 密钥无效
    case 402: // 余额不足
    case 403: // 权限被拒
    case 404: // 模型或端点不存在
        return HealthSeverity::NeedsAttention;
    default:
        // 0 = 网络错误/超时；408/409/425/429 与 5xx 与其它非 2xx 都可能自己恢复
        return HealthSeverity::Transient;
    }
}

bool isExpectedLocalTimeout(const ChatRequest &request, const ChatResponse &response)
{
    // 只有调用方自己设了短超时，才谈得上“预期内的到点掐断”；
    // 文案比对的是适配器在 libcurl 超时分给的那一句（供应商回的 504 不会用这句话）
    return request.timeout_ms > 0 && response.code == 504 &&
           response.error_message == CurlRequestControl::failureMessage(CURLE_OPERATION_TIMEDOUT);
}

void reportCallResult(HealthReporter &reporter, const std::string &modelName, int code,
                      bool cancelled, const std::string &errorMessage,
                      bool expectedLocalTimeout)
{
    if (cancelled || expectedLocalTimeout)
        return;

    HealthSignal signal;
    signal.sourceId = kSourceId;
    signal.subject = modelName;
    signal.ok = code == 200;
    if (!signal.ok)
    {
        signal.severity = classify(code);
        signal.code = code;
        signal.detail = errorMessage;
    }
    reporter.report(std::move(signal));
}
}
