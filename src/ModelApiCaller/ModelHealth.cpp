#include "ModelHealth.h"

#include "../Network/CurlRequestControl.h"

#include <cctype>
#include <string>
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

std::string subjectFor(const std::string &modelName, const std::string &source)
{
    return source.empty() ? modelName : modelName + "，" + source;
}

std::string adviceFor(int code, const std::string &source)
{
    // 来源以英文字母、数字结尾（如“配置 models.vision”）时补一个空格再接中文，读起来不粘连
    std::string where = source.empty() ? "该模型的配置" : source;
    const unsigned char last = static_cast<unsigned char>(where.back());
    if (last < 0x80 && std::isalnum(last))
        where += ' ';
    switch (code)
    {
    case 401:
        return "密钥无效或已被吊销，请检查" + where + "里的密钥";
    case 402:
        return "余额不足，请给" + where + "对应的账户充值";
    case 403:
        return "没有权限或被拒绝访问，请检查" + where + "的密钥权限、账户状态或地域限制";
    case 404:
        return "模型名或接口地址不对，请检查" + where + "里的模型名与地址";
    case -1:
        // -1 不止“API 标准写错”：标准本身不支持这类调用（例如某标准不能生图）也是它
        return "接口标准不支持这次调用，请检查" + where + "的 API 标准是否写对、是否支持这项功能";
    case 400:
    case 413:
    case 422:
        return "请求被拒绝（参数或内容不被接受），请检查" + where +
               "的模型名与参数；如果只是个别内容触发，可以不用管";
    default:
        return "供应商或网络暂时出错，通常会自己恢复；如果一直不恢复，请检查" + where +
               "的网络、代理与接口地址";
    }
}

void reportCallResult(HealthReporter &reporter, const std::string &modelName, int code,
                      bool cancelled, const std::string &errorMessage,
                      bool expectedLocalTimeout, const std::string &source)
{
    if (cancelled || expectedLocalTimeout)
        return;

    HealthSignal signal;
    signal.sourceId = kSourceId;
    signal.subject = subjectFor(modelName, source);
    signal.ok = code == 200;
    if (!signal.ok)
    {
        signal.severity = classify(code);
        signal.code = code;
        signal.detail = errorMessage;
        signal.hint = adviceFor(code, source);
    }
    reporter.report(std::move(signal));
}
}
