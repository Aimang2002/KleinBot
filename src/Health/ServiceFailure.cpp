#include "ServiceFailure.h"
#include "HealthAggregator.h"
#include "../ModelApiCaller/ModelHealth.h"

namespace service_failure
{
std::string reasonFor(int code)
{
    switch (code)
    {
    case -1:
        return "当前配置的接口不支持这项功能";
    case 200:
        return "服务没有给出结果";
    case 400:
    case 413:
    case 422:
        return "请求被拒绝，可能是内容或参数不被接受";
    case 408:
    case 504:
        return "服务响应超时";
    case 429:
        return "服务正忙，请求太多";
    default:
        break;
    }
    return model_health::classify(code) == HealthSeverity::NeedsAttention
               ? "服务没配好或账户不可用，需要管理员处理"
               : "服务暂时出错";
}

std::string forLog(int code, const std::string &message)
{
    const std::string reason = HealthAggregator::sanitizeDetail(message);
    return "状态码 " + std::to_string(code) + "，原因：" + (reason.empty() ? "（未提供）" : reason);
}
} // namespace service_failure
