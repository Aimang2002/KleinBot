#ifndef TRANSPORT_CONFIG_H
#define TRANSPORT_CONFIG_H

#include <chrono>
#include <cstddef>
#include <string>

enum class TransportMode
{
    ForwardWebSocket,
    ReverseWebSocket,
    Http
};

// 三种传输的时限与重试间隔。都是代码里的默认值，不是配置键；测试会调短。
// 取值偏宽：协议端可能在另一台机器上，宁可晚几十秒发现断线，也不误断正常的连接。
struct TransportTiming
{
    // 解析域名、连接（每个地址各算一次）、WebSocket 握手各自的时限。正常都在一秒内完成；
    // 10 秒够系统重发几次丢掉的连接请求
    std::chrono::milliseconds resolveTimeout{10000};
    std::chrono::milliseconds connectTimeout{10000};
    std::chrono::milliseconds handshakeTimeout{10000};
    // 对端这么久没有任何动静就当断开。安静到一半（45 秒）时发 ping，对端还有 45 秒可以回
    std::chrono::milliseconds idleTimeout{90000};
    // 主动连的失败后多久重连；监听失败后多久重建（端口多半还被占着，等久一点）
    std::chrono::milliseconds reconnectDelay{5000};
    std::chrono::milliseconds relistenDelay{10000};
    // HTTP 事件按连上的先后处理；先到的没发完时，后到的最多为它等这么久
    std::chrono::milliseconds eventOrderGrace{1000};
};

struct ForwardWebSocketConfig
{
    std::string host;
    std::string port;
    std::string path = "/";
    std::string authToken;
    TransportTiming timing;
};

struct ReverseWebSocketConfig
{
    std::string bindHost;
    unsigned short bindPort = 0;
    std::string path = "/";
    std::string authToken;
    TransportTiming timing;
};

struct HttpTransportConfig
{
    std::string apiBaseUrl;
    std::string apiAuthToken;
    std::string eventBindHost = "127.0.0.1";
    unsigned short eventBindPort = 0;
    std::string eventPath = "/onebot/events";
    std::string eventAuthToken;
    std::string eventSignatureSecret;
    TransportTiming timing;
};

struct TransportConfig
{
    TransportMode mode = TransportMode::ReverseWebSocket;
    ForwardWebSocketConfig forwardWebSocket;
    ReverseWebSocketConfig reverseWebSocket;
    HttpTransportConfig http;
    long connectTimeoutMs = 5000;
    long requestTimeoutMs = 15000;
    std::size_t maxBodyBytes = 1048576;
};

// 配置值/接口值（forward_websocket 等）用于持久化与兼容，不随展示措辞变化。
std::string transportModeName(TransportMode mode);

// 日志与面板的展示名，按协议端角色命名：forward_websocket = 协议端作服务器
// （Klein 主动连出），reverse_websocket = 协议端作客户端（Klein 监听）。
std::string transportModeDisplayName(TransportMode mode);

#endif
