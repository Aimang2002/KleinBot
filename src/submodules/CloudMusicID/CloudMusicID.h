#ifndef CLOUDMUSICID_H
#define CLOUDMUSICID_H

#include <atomic>
#include <string>
#include "../../../Library/nlohmann/json_fwd.hpp"

struct CloudMusicOptions
{
    std::string searchUrl = "https://music.163.com/api/search/get/web";
    long connectTimeoutMs = 5000;
    long requestTimeoutMs = 15000;
};

class CloudMusicID
{
public:
    // running：程序的运行标志，变成 false 时进行中的请求立即取消；空 = 不接停止信号
    explicit CloudMusicID(const std::atomic<bool> *running = nullptr, CloudMusicOptions options = {});

    // 搜一首歌，返回接口的原始 JSON；没搜成（超时、取消、响应过大或不是 JSON）返回空 JSON
    nlohmann::json searchSong(const std::string &songName);

private:
    const std::atomic<bool> *const running;
    const CloudMusicOptions options;
};

#endif
