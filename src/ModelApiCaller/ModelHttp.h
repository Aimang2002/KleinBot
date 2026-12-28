#ifndef MODEL_HTTP_H
#define MODEL_HTTP_H

/*
 * 向模型服务发 POST（两个适配器共用）：检查配置、清洗地址与密钥、超时、取消、代理、重试，
 * 没发成时给出与供应商报错同一形状的 JSON。各家不同的只有鉴权头，由适配器给出。
 */
#include "../ModelRegistry/ChatModel.h"

#include <atomic>
#include <curl/curl.h>
#include <string>
#include <vector>

namespace model_http
{
struct Reply
{
    std::string body;
    long status = 0; // HTTP 状态码；没发成时是本地给的 500 / 503 / 504
};

// 用清洗过的密钥写出这一家的鉴权头，每项是完整的一行“名字: 值”
using AuthHeaders = std::vector<std::string> (*)(const std::string &apiKey);

// 请求还没送到对方就失败了（解析域名、建立连接、与代理或对方握手）：只有这种失败可以重试。
// 送出之后才断开的，对方可能已经处理并计费，再发一次会重复付费，交给上层决定换不换模型
bool failedBeforeSending(CURLcode result);

// proxy：本次请求开头取到的代理（空 = 按环境变量）；timeoutMs：0 = CurlRequestControl 默认超时。
// 程序停止时返回空的 Reply，调用方凭 cancellationRequested 认出取消
Reply postJson(const ChatModel &model, AuthHeaders authHeaders, const std::string &payload,
               const std::string &proxy, const std::atomic<bool> *running, long timeoutMs = 0);
} // namespace model_http

#endif // MODEL_HTTP_H
