/************************
* 该模块是用于运维警告使用的，主要是针对服务器的一些个性要求做上报或者获取服务器信息。

************************/

#ifndef COMPUTERSTATUS_H
#define COMPUTERSTATUS_H

#include <atomic>
#include <string>
#include <vector>

struct PublicIpService
{
    std::string url;
    std::string label; // 写在查到的地址前面
};

struct PublicIpOptions
{
    std::vector<PublicIpService> services{{"http://ip.3322.net", "IPv4 Address: "},
                                          {"http://ipv6.icanhazip.com", "IPv6 Address: "}};
    // 每个服务各算各的
    long connectTimeoutMs = 5000;
    long requestTimeoutMs = 10000;
};

class ComputerStatus
{
public:
    // running：程序的运行标志，变成 false 时进行中的查询立即取消；空 = 不接停止信号
    explicit ComputerStatus(const std::atomic<bool> *running = nullptr, PublicIpOptions options = {});
    std::string getInet4();
    std::string getInet6();
    // 依次问每个服务，没问到的跳过；都没问到返回空串
    std::string getPublicIP();
    ~ComputerStatus();

private:
    const std::atomic<bool> *const running;
    const PublicIpOptions options;
};

#endif // COMPUTERSTATUS_H