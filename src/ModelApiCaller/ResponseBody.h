#ifndef RESPONSE_BODY_H
#define RESPONSE_BODY_H

/*
 * 模型响应体的入口（两个适配器共用）：先确认整份是一个 JSON 对象，再由各自的解析函数读字段。
 *
 * 整份不是 JSON 对象（网关的 HTML 错误页、被截断的 JSON）是这次调用没成，不是“模型回了空话”。
 * 调用方只凭返回码认失败，所以 HTTP 200 也要换成本地的 502——与 curl 没成时映射成本地 503 / 504
 * （CurlRequestControl::failureStatusCode）是同一个做法。
 * 整份是 JSON 对象、但没有装回复的那个字段，也按这个做法算失败：往正文里填一句占位文字，
 * 调用方会当成一次成功的回复，不换模型，还把占位文字当成她的话发出去。
 */
#include "../Log/Log.h"
#include "../utils/Encoding.h"
#include "../../Library/nlohmann/json.hpp"

#include <stdexcept>
#include <string>

namespace response_body
{
inline constexpr int kUnusableBodyCode = 502;
inline constexpr const char *kMalformedMessage = "模型服务返回的内容不是有效的 JSON，请稍后重试。";
inline constexpr const char *kMissingReplyMessage = "模型服务的返回里没有回复内容，请稍后重试。";

// 不是合法 JSON、或顶层不是对象时抛异常，由解析函数的 catch 换成 malformed
inline nlohmann::json parseObject(const std::string &body)
{
    nlohmann::json document = nlohmann::json::parse(utils::toValidUtf8(body));
    if (!document.is_object())
        throw std::invalid_argument(std::string("顶层不是对象，而是 ") + document.type_name());
    return document;
}

// ChatResponse / VisionResponse / ImageResponse 的失败字段同名、类型不同
template <typename Response>
Response unusableBody(const char *message)
{
    Response response;
    response.code = kUnusableBodyCode;
    response.error_message = message;
    return response;
}

template <typename Response>
Response malformed()
{
    return unusableBody<Response>(kMalformedMessage);
}

inline std::string joinedKeys(const nlohmann::json &document)
{
    std::string keys;
    for (const auto &item : document.items())
        keys += (keys.empty() ? "" : "、") + item.key();
    return keys.empty() ? "（一个也没有）" : keys;
}

// error_message 会进工具结果，她可能转述给聊天里的人，而上游的文字可能带账户信息：只说固定的一句，
// 日志也只写有哪些键，不写值
template <typename Response>
Response missingReply(const nlohmann::json &document)
{
    LOG_ERROR("模型服务的返回里没有回复内容，顶层的键：" + joinedKeys(document));
    return unusableBody<Response>(kMissingReplyMessage);
}

// 解析完再填 HTTP 状态码。供应商自己给的失败码（401、404……）更具体，自检按它给处理建议，
// 不用 502 盖掉；只有“HTTP 200 但响应体用不了”才留下解析时定的失败码
template <typename Response>
void applyHttpStatus(Response &response, long httpStatus)
{
    if (httpStatus != 200 || response.code == 0)
        response.code = static_cast<int>(httpStatus);
}
} // namespace response_body

#endif // RESPONSE_BODY_H
