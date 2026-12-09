#include "Log/Log.h"
#include "MessageQueue/InboundMessageQueue.h"
#include "MessageQueue/OutboundMessageQueue.h"
#include "MessageSender/QueuedMessageSender.h"
#include "Network/MyReverseWebSocket.h"
#include "Network/MyWebSocket.h"
#include "Network/OneBotHttpTransport.h"
#include "Network/TransportConfig.h"
#include "Network/WebSocketApiChannel.h"
#include "Network/DeliveryReceiptRegistry.h"
#include "Protocol/OneBot/OneBotEventDecoder.h"
#include "Protocol/OneBot/OneBotMessageEncoder.h"

#include "../Library/nlohmann/json.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        std::cerr << "usage: transport_contract_driver MODE PORT [EVENT_PORT]\n";
        return 2;
    }

    const std::string mode = argv[1];
    const std::string primaryPort = argv[2];
    TransportConfig config;
    config.connectTimeoutMs = 1000;
    config.requestTimeoutMs = 3000;
    config.maxBodyBytes = 65536;

    if (mode == "forward_websocket")
    {
        config.mode = TransportMode::ForwardWebSocket;
        config.forwardWebSocket.host = "127.0.0.1";
        config.forwardWebSocket.port = primaryPort;
        config.forwardWebSocket.path = "/onebot";
        config.forwardWebSocket.authToken = "contract-token";
    }
    else if (mode == "reverse_websocket")
    {
        config.mode = TransportMode::ReverseWebSocket;
        config.reverseWebSocket.bindHost = "127.0.0.1";
        config.reverseWebSocket.bindPort = static_cast<unsigned short>(std::stoul(primaryPort));
        config.reverseWebSocket.path = "/onebot";
        config.reverseWebSocket.authToken = "contract-token";
        // 契约测试要覆盖沉默/半截请求头，把读升级请求的时限调短，免得等满 10 秒
        config.reverseWebSocket.handshakeTimeout = std::chrono::milliseconds(500);
    }
    else if (mode == "http" && argc >= 4)
    {
        config.mode = TransportMode::Http;
        config.http.apiBaseUrl = "http://127.0.0.1:" + primaryPort;
        config.http.apiAuthToken = "contract-token";
        config.http.eventBindHost = "127.0.0.1";
        config.http.eventBindPort = static_cast<unsigned short>(std::stoul(argv[3]));
        config.http.eventPath = "/onebot/events";
        config.http.eventSignatureSecret = "contract-token";
    }
    else
    {
        std::cerr << "invalid mode\n";
        return 2;
    }

    InboundMessageQueue inboundQueue;
    OutboundMessageQueue outboundQueue;
    QueuedMessageSender sender(outboundQueue);
    OneBotEventDecoder eventDecoder;
    OneBotMessageEncoder messageEncoder;
    WebSocketApiChannel apiChannel;
    // 契约驱动不验证回执：无 sink 的注册表（投递不带 correlation_id，编码逐字不变）
    DeliveryReceiptRegistry receipts(nullptr);
    std::atomic<bool> running{true};

    sender.deliver(OutboundDelivery{
        DirectMessageTarget{"42"}, TextMessage{"contract-outbound"}});

    std::thread transportThread([&]() {
        switch (config.mode)
        {
        case TransportMode::ForwardWebSocket:
            MyWebSocket::connectWebSocket(
                config.forwardWebSocket, inboundQueue, outboundQueue,
                apiChannel, receipts, eventDecoder, messageEncoder, running);
            break;
        case TransportMode::ReverseWebSocket:
            MyReverseWebSocket::connectReverseWebSocket(
                config.reverseWebSocket, inboundQueue, outboundQueue,
                apiChannel, receipts, eventDecoder, messageEncoder, running);
            break;
        case TransportMode::Http:
            OneBotHttpTransport::run(
                config, inboundQueue, outboundQueue, eventDecoder, messageEncoder,
                nullptr, running);
            break;
        }
    });

    std::optional<InboundMessage> inboundMessage;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline)
    {
        inboundMessage = inboundQueue.tryPop();
        if (inboundMessage)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    running.store(false);
    if (transportThread.joinable())
    {
        transportThread.join();
    }

    if (!inboundMessage)
    {
        std::cerr << "contract event was not received\n";
        Log::getInstance().shutdown();
        return 1;
    }

    const nlohmann::json result = {
        {"mode", mode},
        {"user_id", inboundMessage->user_id},
        {"message_type", inboundMessage->message_type},
        {"plain_text", inboundMessage->plain_text}
    };
    std::cout << "CONTRACT_EVENT " << result.dump() << std::endl;
    Log::getInstance().shutdown();
    return 0;
}
