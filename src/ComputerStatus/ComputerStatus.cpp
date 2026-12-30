#include "ComputerStatus.h"
#include "../Log/Log.h"
#include "../utils/CurlRequestControl.h"
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <sstream>
#include <curl/curl.h>

#if defined(__linux__)
#include <cerrno>
#include <system_error>
#include <sys/types.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif
#if defined(__WIN32) || defined(__WIN64)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")

#endif

namespace
{
// 正常响应就是一行地址
constexpr std::size_t kMaxResponseBytes = 4096;
}

ComputerStatus::ComputerStatus(const std::atomic<bool> *running, PublicIpOptions options)
    : running(running), options(std::move(options))
{
}

std::string ComputerStatus::getInet4()
{
    std::string ipv4Addresses;
#if defined(__linux__) // defined(_WIN32) || defined(_WIN64)
    struct ifaddrs *ifAddrStruct = nullptr;
    if (getifaddrs(&ifAddrStruct) == -1)
    {
        LOG_ERROR("无法获取接口地址...");
        return std::string();
    }

    for (struct ifaddrs *ifa = ifAddrStruct; ifa != nullptr; ifa = ifa->ifa_next)
    {
        if (ifa->ifa_addr == nullptr)
        {
            continue;
        }

        if (ifa->ifa_addr->sa_family == AF_INET)
        {
            struct sockaddr_in *addr = reinterpret_cast<struct sockaddr_in *>(ifa->ifa_addr);
            char ipAddr[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &(addr->sin_addr), ipAddr, INET_ADDRSTRLEN);
            // ipv4Addresses.append("Interface:");
            // ipv4Addresses.append(ifa->ifa_name);
            ipv4Addresses.append("IPv4 Address: ");
            ipv4Addresses.append(ipAddr);
            ipv4Addresses.append("\n\n");
        }
    }
    freeifaddrs(ifAddrStruct);

#endif

#if defined(_WIN32) || defined(_WIN64)
    ULONG buflen = sizeof(IP_ADAPTER_ADDRESSES);
    IP_ADAPTER_ADDRESSES *pAddresses = (IP_ADAPTER_ADDRESSES *)malloc(buflen);

    if (GetAdaptersAddresses(AF_INET, 0, NULL, pAddresses, &buflen) == ERROR_BUFFER_OVERFLOW)
    {
        free(pAddresses);
        pAddresses = (IP_ADAPTER_ADDRESSES *)malloc(buflen);
    }

    if (GetAdaptersAddresses(AF_INET, 0, NULL, pAddresses, &buflen) == NO_ERROR)
    {
        for (IP_ADAPTER_ADDRESSES *pCurr = pAddresses; pCurr; pCurr = pCurr->Next)
        {
            for (IP_ADAPTER_UNICAST_ADDRESS *pUnicast = pCurr->FirstUnicastAddress; pUnicast != NULL; pUnicast = pUnicast->Next)
            {
                ipv4Addresses.append("IPv4 Address: ");
                SOCKADDR_IN *sa_in = (SOCKADDR_IN *)pUnicast->Address.lpSockaddr;
                ipv4Addresses.append(inet_ntoa(sa_in->sin_addr));
                ipv4Addresses.append("\n\n");
            }
        }
    }

    free(pAddresses);
#endif
    return ipv4Addresses;
}

std::string ComputerStatus::getInet6()
{
    std::string ipv6Addresses;
#if defined(__linux__)
    struct ifaddrs *ifaddr, *ifa;

    if (getifaddrs(&ifaddr) == -1)
    {
        LOG_ERROR("无法获取 IPv6 接口地址：" + std::error_code(errno, std::generic_category()).message());
        return "";
    }

    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next)
    {
        if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET6)
        {
            char addr[INET6_ADDRSTRLEN];
            void *tempAddrPtr = &((struct sockaddr_in6 *)ifa->ifa_addr)->sin6_addr;
            inet_ntop(AF_INET6, tempAddrPtr, addr, INET6_ADDRSTRLEN);
            // ipv6Addresses += ifa->ifa_name;
            ipv6Addresses += "IPv6 Address：";
            ipv6Addresses += addr;
            ipv6Addresses.append("\n\n");
        }
    }

    freeifaddrs(ifaddr);
#endif

#if defined(_WIN32) || defined(_WIN64)
    ULONG buflen = sizeof(IP_ADAPTER_ADDRESSES);
    IP_ADAPTER_ADDRESSES *pAddresses = (IP_ADAPTER_ADDRESSES *)malloc(buflen);

    if (GetAdaptersAddresses(AF_INET6, 0, NULL, pAddresses, &buflen) == ERROR_BUFFER_OVERFLOW)
    {
        free(pAddresses);
        pAddresses = (IP_ADAPTER_ADDRESSES *)malloc(buflen);
    }

    if (GetAdaptersAddresses(AF_INET6, 0, NULL, pAddresses, &buflen) == NO_ERROR)
    {
        for (IP_ADAPTER_ADDRESSES *pCurr = pAddresses; pCurr; pCurr = pCurr->Next)
        {
            for (IP_ADAPTER_UNICAST_ADDRESS *pUnicast = pCurr->FirstUnicastAddress; pUnicast != NULL; pUnicast = pUnicast->Next)
            {
                if (pUnicast->Address.lpSockaddr->sa_family == AF_INET6)
                {
                    ipv6Addresses.append("IPv6 Address: ");
                    char addressString[INET6_ADDRSTRLEN];
                    sockaddr_in6 *ipv6Addr = (sockaddr_in6 *)pUnicast->Address.lpSockaddr;
                    inet_ntop(AF_INET6, &(ipv6Addr->sin6_addr), addressString, sizeof(addressString));
                    ipv6Addresses.append(addressString);
                    ipv6Addresses.append("\n\n");
                }
            }
        }
    }

    free(pAddresses);
#endif
    return ipv6Addresses;
}

std::string ComputerStatus::getPublicIP()
{
    std::string addresses;
    for (const PublicIpService &service : options.services)
    {
        const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
        if (!curl)
            return "Failed to initialize CURL";

        CurlRequestControl::LimitedBody response(kMaxResponseBytes);
        curl_easy_setopt(curl.get(), CURLOPT_URL, service.url.c_str());
        CurlRequestControl::receiveInto(curl.get(), response);
        CurlRequestControl::configure(curl.get(), running, options.connectTimeoutMs, options.requestTimeoutMs);

        const CURLcode result = curl_easy_perform(curl.get());
        if (CurlRequestControl::wasCancelled(result, running))
        {
            LOG_INFO("公网 IP 查询已因程序停止而取消");
            return {};
        }
        if (result == CURLE_OK)
            addresses.append(service.label + response.content + "\n");
        else
            LOG_ERROR("公网 IP 查询失败（" + service.url + "）：" +
                      (response.exceeded ? "响应超过大小限制" : curl_easy_strerror(result)));
    }
    return addresses;
}

ComputerStatus::~ComputerStatus()
{
}