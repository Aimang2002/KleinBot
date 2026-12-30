#include "MyWebSocket.h"
#include "../Log/LogText.h"
#include "OneBotWebSocketSession.h"
#include "BearerAuth.h"
#include "HostResolver.h"
#include "IoPump.h"
#include "TransportRetry.h"
#include "../utils/Encoding.h"

#include <boost/system/system_error.hpp>

namespace
{
// 逐个地址尝试，每个地址各有时限：一个地址不通不耽误试下一个
void connectToAny(net::io_context &ioContext, tcp::socket &socket,
                  const HostResolver::Addresses &addresses,
                  std::chrono::milliseconds timeout, const std::atomic<bool> &running)
{
    beast::error_code error = net::error::host_not_found;
    for (const auto &address : addresses)
    {
        bool completed = false;
        socket.async_connect(address.endpoint(), [&](beast::error_code result) {
            error = result;
            completed = true;
        });
        if (pumpUntil(ioContext, completed, running, std::chrono::steady_clock::now() + timeout) &&
            !error)
        {
            return;
        }
        const bool timedOut = !completed;
        closeAndDrain(ioContext, socket);
        if (!running.load())
        {
            break;
        }
        if (timedOut)
        {
            error = net::error::timed_out;
        }
    }
    throw beast::system_error(error);
}
}

void MyWebSocket::connectWebSocket(
    const ForwardWebSocketConfig &config,
    InboundMessageQueue &inboundQueue,
    OutboundMessageQueue &outboundQueue,
    WebSocketApiChannel &apiChannel,
    DeliveryReceiptRegistry &receipts,
    const OneBotEventDecoder &eventDecoder,
    const OneBotMessageEncoder &messageEncoder,
    const std::atomic<bool> &running)
{
    const std::string endpoint = config.host + ":" + config.port + config.path;
    const TransportTiming &timing = config.timing;
    HostResolver resolver;
    RetryLog retryLog;
    while (running.load())
    {
        std::string stage = "解析地址";
        std::string failure;
        try
        {
            const HostResolver::Addresses addresses =
                resolver.resolve(config.host, config.port, timing.resolveTimeout, running);

            // 每次连接用新的 IO 上下文。它声明在流之前、析构在流之后：
            // 中途放弃时没执行的回调只会被销毁，不会被调用
            io_context ioc;
            websocket::stream<tcp::socket> ws(ioc);
            ws.set_option(webSocketTimeouts(timing));
            if (!config.authToken.empty())
            {
                const std::string authorizationValue = BearerAuth::buildAuthorizationValue(config.authToken);
                ws.set_option(websocket::stream_base::decorator(
                    [authorizationValue](websocket::request_type &request) {
                        request.set(beast::http::field::authorization, authorizationValue);
                    }));
            }

            stage = "连接";
            connectToAny(ioc, ws.next_layer(), addresses, timing.connectTimeout, running);

            // 握手以升级到WebSocket连接
            stage = "握手";
            runToCompletion(ioc, running, [&](auto done) {
                ws.async_handshake(config.host + ":" + config.port, config.path, done);
            });

            stage = "会话";
            retryLog.succeeded("WebSocket（服务器模式）连接成功（目标 " + endpoint + "）");
            runOneBotWebSocketSession(
                ws, ioc, inboundQueue, outboundQueue, apiChannel, receipts,
                eventDecoder, messageEncoder, running);
        }
        catch (boost::system::system_error const &se)
        {
            // 系统错误消息是本地 ANSI 编码（中文 Windows 为 GBK），转 UTF-8 后再进日志
            failure = utils::localToUtf8(se.what());
        }
        catch (std::exception const &e)
        {
            failure = log_text::reasonOf(e);
        }

        if (running.load())
        {
            retryLog.failed("WebSocket（服务器模式）" + stage + "失败（目标 " + endpoint + "）：" +
                            failure + "；稍后自动重连");
            waitBeforeRetry(running, timing.reconnectDelay);
        }
    }

    LOG_INFO("WebSocket（服务器模式）线程已退出");
}
