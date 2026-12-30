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
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
// 一行一次写出，并从新的一行开始：日志在别的线程写同一个 stdout，分几次写会被插断
void printLine(const std::string &marker, const nlohmann::json &content)
{
    std::cout << "\n" + marker + " " + content.dump() + "\n" << std::flush;
}

class PrintingReceiptSink final : public DeliveryReceiptSink
{
public:
    void onReceipt(DeliveryReceipt receipt) override
    {
        printLine("CONTRACT_RECEIPT", {{"id", receipt.correlation_id}, {"status", receipt.status}});
    }
};

nlohmann::json describe(const std::string &mode, const InboundMessage &message)
{
    return {{"mode", mode},
            {"user_id", message.user_id},
            {"message_type", message.message_type},
            {"plain_text", message.plain_text}};
}

// 形如 --idle=600 的参数，单位毫秒
void applyTiming(TransportTiming &timing, const std::map<std::string, long> &options)
{
    const std::map<std::string, std::chrono::milliseconds *> fields = {
        {"connect", &timing.connectTimeout},   {"handshake", &timing.handshakeTimeout},
        {"idle", &timing.idleTimeout},         {"reconnect", &timing.reconnectDelay},
        {"relisten", &timing.relistenDelay},   {"order-grace", &timing.eventOrderGrace}};
    for (const auto &[name, field] : fields)
    {
        if (options.count(name) != 0)
            *field = std::chrono::milliseconds(options.at(name));
    }
}

// 常驻：收到的事件逐条打印；标准输入逐行给命令，stop 或输入关闭时返回。
//   send 文字   投递一条要回执的私聊
//   call        发一次等结果的 API 调用，打印有没有拿到响应
void serve(const std::string &mode, InboundMessageQueue &inboundQueue,
           QueuedMessageSender &sender, WebSocketApiChannel &apiChannel)
{
    std::atomic<bool> serving{true};
    std::thread printer([&]() {
        while (serving.load())
        {
            if (auto message = inboundQueue.tryPop())
                printLine("CONTRACT_EVENT", describe(mode, *message));
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    std::vector<std::thread> calls;
    std::string command;
    while (std::getline(std::cin, command) && command != "stop")
    {
        if (command.rfind("send ", 0) == 0)
        {
            const std::string text = command.substr(5);
            sender.deliver(OutboundDelivery{
                DirectMessageTarget{"42"}, TextMessage{text}, std::nullopt, text});
        }
        else if (command == "call")
        {
            calls.emplace_back([&apiChannel]() {
                const auto result = apiChannel.call(
                    "get_status", nlohmann::json::object(), std::chrono::seconds(30));
                printLine("CONTRACT_CALL", {{"network_error", result.networkError}});
            });
        }
    }
    for (std::thread &call : calls)
        call.join();
    serving.store(false);
    printer.join();
}
}

int main(int argc, char **argv)
{
    std::cout << std::unitbuf; // 测试脚本等着读日志，写了就要立刻看得到
    Log::getInstance();        // 先打开日志文件：有的用例之后会让进程开不出新文件
    std::vector<std::string> positional;
    std::map<std::string, long> options;
    bool serving = false;
    for (int index = 1; index < argc; ++index)
    {
        const std::string argument = argv[index];
        const auto equals = argument.find('=');
        if (argument == "--serve")
            serving = true;
        else if (argument.rfind("--", 0) == 0 && equals != std::string::npos)
            options[argument.substr(2, equals - 2)] = std::stol(argument.substr(equals + 1));
        else
            positional.push_back(argument);
    }
    if (positional.size() < 2)
    {
        std::cerr << "usage: transport_contract_driver MODE PORT [EVENT_PORT] [--serve] [--NAME=MS]\n";
        return 2;
    }

    const std::string mode = positional[0];
    const std::string primaryPort = positional[1];
    TransportConfig config;
    config.connectTimeoutMs = 1000;
    config.requestTimeoutMs = options.count("request") != 0 ? options["request"] : 3000;
    config.maxBodyBytes = 65536;

    if (mode == "forward_websocket")
    {
        config.mode = TransportMode::ForwardWebSocket;
        config.forwardWebSocket.host = "127.0.0.1";
        config.forwardWebSocket.port = primaryPort;
        config.forwardWebSocket.path = "/onebot";
        config.forwardWebSocket.authToken = "contract-token";
        applyTiming(config.forwardWebSocket.timing, options);
    }
    else if (mode == "reverse_websocket")
    {
        config.mode = TransportMode::ReverseWebSocket;
        config.reverseWebSocket.bindHost = "127.0.0.1";
        config.reverseWebSocket.bindPort = static_cast<unsigned short>(std::stoul(primaryPort));
        config.reverseWebSocket.path = "/onebot";
        config.reverseWebSocket.authToken = "contract-token";
        // 契约测试要覆盖沉默/半截请求头，把读升级请求的时限调短，免得等满 10 秒
        config.reverseWebSocket.timing.handshakeTimeout = std::chrono::milliseconds(500);
        applyTiming(config.reverseWebSocket.timing, options);
    }
    else if (mode == "http" && positional.size() >= 3)
    {
        config.mode = TransportMode::Http;
        config.http.apiBaseUrl = "http://127.0.0.1:" + primaryPort;
        config.http.apiAuthToken = "contract-token";
        config.http.eventBindHost = "127.0.0.1";
        config.http.eventBindPort = static_cast<unsigned short>(std::stoul(positional[2]));
        config.http.eventPath = "/onebot/events";
        config.http.eventSignatureSecret = "contract-token";
        applyTiming(config.http.timing, options);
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
    // 只有 --serve 的 send 命令带 correlation_id、会有回执；契约用例的投递不带，编码逐字不变
    PrintingReceiptSink receiptSink;
    DeliveryReceiptRegistry receipts(&receiptSink);
    std::atomic<bool> running{true};

    if (!serving)
    {
        sender.deliver(OutboundDelivery{
            DirectMessageTarget{"42"}, TextMessage{"contract-outbound"}});
    }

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
                &receiptSink, running);
            break;
        }
    });

    if (serving)
    {
        serve(mode, inboundQueue, sender, apiChannel);
        running.store(false);
        transportThread.join();
        Log::getInstance().shutdown();
        return 0;
    }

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

    printLine("CONTRACT_EVENT", describe(mode, *inboundMessage));
    Log::getInstance().shutdown();
    return 0;
}
