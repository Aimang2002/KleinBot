#ifndef RESPONSE_BODY_H
#define RESPONSE_BODY_H

/*
 * 模型响应体的入口（两个适配器共用）：先确认整份是一个 JSON 对象，再由各自的解析函数读字段。
 *
 * 整份不是 JSON 对象（网关的 HTML 错误页、被截断的 JSON）是这次调用没成，不是“模型回了空话”。
 * 调用方只凭返回码认失败，所以 HTTP 200 也要换成本地的 502——与 curl 没成时映射成本地 503 / 504
 * （CurlRequestControl::failureStatusCode）是同一个做法。
 */
#include "../../Library/nlohmann/json.hpp"

#include <stdexcept>
#include <string>

namespace response_body
{
inline constexpr int kMalformedCode = 502;
inline constexpr const char *kMalformedMessage = "模型服务返回的内容不是有效的 JSON，请稍后重试。";

// 不是合法 JSON、或顶层不是对象时抛异常，由解析函数的 catch 换成 malformed
inline nlohmann::json parseObject(const std::string &body)
{
    nlohmann::json document = nlohmann::json::parse(body);
    if (!document.is_object())
        throw std::invalid_argument(std::string("顶层不是对象，而是 ") + document.type_name());
    return document;
}

// ChatResponse / VisionResponse / ImageResponse 的失败字段同名、类型不同
template <typename Response>
Response malformed()
{
    Response response;
    response.code = kMalformedCode;
    response.error_message = kMalformedMessage;
    return response;
}

// 解析完再填 HTTP 状态码。供应商自己给的失败码（401、404……）更具体，自检按它给处理建议，
// 不用 502 盖掉；只有“HTTP 200 但响应体坏了”才留下解析时定的失败码
template <typename Response>
void applyHttpStatus(Response &response, long httpStatus)
{
    if (httpStatus != 200 || response.code == 0)
        response.code = static_cast<int>(httpStatus);
}
} // namespace response_body

#endif // RESPONSE_BODY_H
