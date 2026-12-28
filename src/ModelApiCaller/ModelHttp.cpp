#include "ModelHttp.h"
#include "../Log/Log.h"
#include "../utils/CurlRequestControl.h"
#include "../../Library/nlohmann/json.hpp"

#include <cctype>
#include <chrono>
#include <cstddef>
#include <memory>
#include <new>
#include <thread>

namespace
{
constexpr int kMaxAttempts = 5;
constexpr std::chrono::seconds kRetryInterval{1};

size_t appendToBody(char *data, size_t size, size_t count, void *userdata)
{
    const size_t length = size * count;
    try
    {
        static_cast<std::string *>(userdata)->append(data, length);
    }
    catch (const std::bad_alloc &)
    {
        LOG_ERROR("内存不足，收不下模型服务的返回");
        return 0; // 少于 length 时 curl 会中止这次请求
    }
    return length;
}

// 地址与密钥多是粘贴来的，会混进换行、空格和不可见字符
std::string withoutInvisibleCharacters(const std::string &text)
{
    std::string result;
    for (const unsigned char character : text)
    {
        if (std::isprint(character) && !std::isspace(character))
            result += static_cast<char>(character);
    }
    return result;
}

// 与供应商报错同一个形状，解析函数不用另写一种读法
model_http::Reply localFailure(const char *message, long status)
{
    return {nlohmann::json{{"error", {{"message", message}}}}.dump(), status};
}
}

bool model_http::failedBeforeSending(CURLcode result)
{
    switch (result)
    {
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_SSL_CONNECT_ERROR: // TLS 握手没完成
    case CURLE_PROXY:             // SOCKS 代理握手没完成
        return true;
    default:
        return false;
    }
}

model_http::Reply model_http::postJson(const ChatModel &model, AuthHeaders authHeaders,
                                       const std::string &payload, const std::string &proxy,
                                       const std::atomic<bool> *running, long timeoutMs)
{
    if (model.endpoint.empty() || model.api_key.empty())
    {
        LOG_ERROR("endpoint 或 api_key 为空，无法发送请求");
        return localFailure("模型服务配置不完整，请联系管理员。", 500);
    }

    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (curl == nullptr)
    {
        LOG_ERROR("无法创建http请求...");
        return localFailure("无法初始化模型网络请求。", 503);
    }

    curl_slist *headerList = curl_slist_append(nullptr, "Content-Type: application/json");
    for (const std::string &header : authHeaders(withoutInvisibleCharacters(model.api_key)))
        headerList = curl_slist_append(headerList, header.c_str());
    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(headerList, curl_slist_free_all);

    curl_easy_setopt(curl.get(), CURLOPT_URL, withoutInvisibleCharacters(model.endpoint).c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.length()));
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, appendToBody);
    const long timeout = timeoutMs > 0 ? timeoutMs : CurlRequestControl::kDefaultTimeoutMs;
    CurlRequestControl::configure(curl.get(), running, timeout, timeout);
    if (!proxy.empty())
        curl_easy_setopt(curl.get(), CURLOPT_PROXY, proxy.c_str());

    for (int attempt = 1;; ++attempt)
    {
        Reply reply; // 每次尝试各用一份：半截的返回不能和下一次的拼在一起
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &reply.body);
        const CURLcode result = curl_easy_perform(curl.get());
        if (CurlRequestControl::wasCancelled(result, running))
        {
            LOG_INFO("模型请求已因程序停止而取消");
            return {};
        }
        if (result == CURLE_OK)
        {
            curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &reply.status);
            return reply;
        }

        LOG_WARNING("模型请求失败：" + std::string(curl_easy_strerror(result)));
        if (!failedBeforeSending(result) || attempt == kMaxAttempts)
            return localFailure(CurlRequestControl::failureMessage(result),
                                CurlRequestControl::failureStatusCode(result));
        std::this_thread::sleep_for(kRetryInterval);
    }
}
