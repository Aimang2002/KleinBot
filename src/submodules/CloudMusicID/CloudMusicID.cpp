#include "../../Log/Log.h"
#include "../../Log/LogText.h"
#include "../../utils/CurlRequestControl.h"
#include "CloudMusicID.h"
#include "../../../Library/nlohmann/json.hpp"
#include <cstddef>
#include <exception>
#include <memory>
#include <utility>
#include <curl/curl.h>

namespace
{
// 只要一条结果，正常响应几 KB
constexpr std::size_t kMaxResponseBytes = 1024 * 1024;
}

CloudMusicID::CloudMusicID(const std::atomic<bool> *running, CloudMusicOptions options)
    : running(running), options(std::move(options))
{
}

nlohmann::json CloudMusicID::searchSong(const std::string &songName)
{
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl)
    {
        LOG_ERROR("curl初始化失败!");
        return {};
    }

    // 只编码歌名这一个参数：歌名里的 & 和 = 不能变成别的参数
    const std::unique_ptr<char, decltype(&curl_free)> encodedName(
        curl_easy_escape(curl.get(), songName.c_str(), static_cast<int>(songName.size())), curl_free);
    if (!encodedName)
    {
        LOG_ERROR("歌名编码失败");
        return {};
    }
    const std::string request = options.searchUrl + "?s=" + encodedName.get() + "&type=1&limit=1";
    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        curl_slist_append(nullptr, "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/58.0.3029.110 Safari/537.3"),
        curl_slist_free_all);

    CurlRequestControl::LimitedBody response(kMaxResponseBytes);
    curl_easy_setopt(curl.get(), CURLOPT_URL, request.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    CurlRequestControl::receiveInto(curl.get(), response);
    CurlRequestControl::configure(curl.get(), running, options.connectTimeoutMs, options.requestTimeoutMs);

    const CURLcode result = curl_easy_perform(curl.get());
    if (CurlRequestControl::wasCancelled(result, running))
    {
        LOG_INFO("搜歌请求已因程序停止而取消");
        return {};
    }
    if (response.exceeded)
    {
        LOG_ERROR("搜歌接口的响应超过大小限制");
        return {};
    }
    if (result != CURLE_OK)
    {
        LOG_ERROR("请求失败: " + std::string(curl_easy_strerror(result)));
        return {};
    }

    try
    {
        LOG_DEBUG(response.content);
        return nlohmann::json::parse(response.content);
    }
    catch (const std::exception &e)
    {
        LOG_ERROR("搜歌接口的响应不是 JSON：" + log_text::reasonOf(e));
        return {};
    }
}
