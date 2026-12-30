#include "OneBotHttpTransport.h"
#include "../utils/CurlRequestControl.h"

#include "BearerAuth.h"
#include "TransportRetry.h"
#include "VoiceAttachmentCleanup.h"
#include "WebhookSignature.h"
#include "WebSocketHead.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../Protocol/OneBot/OneBotMessageId.h"
#include "../utils/Encoding.h"

#include <boost/system/system_error.hpp>

#include <curl/curl.h>

#include <chrono>
#include <list>
#include <memory>
#include <thread>

namespace
{
struct HttpCancellationState
{
    const std::atomic<bool> &transportRunning;
    const std::atomic<bool> &applicationRunning;
};

size_t appendResponse(char *data, size_t size, size_t count, void *output)
{
    auto *response = static_cast<std::string *>(output);
    response->append(data, size * count);
    return size * count;
}

int cancelWhenStopped(void *runningPointer, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    const auto *state = static_cast<const HttpCancellationState *>(runningPointer);
    return state->transportRunning.load() && state->applicationRunning.load() ? 0 : 1;
}

std::string actionUrl(const std::string &baseUrl, const std::string &action)
{
    if (!baseUrl.empty() && baseUrl.back() == '/')
    {
        return baseUrl + action;
    }
    return baseUrl + "/" + action;
}

void sendHttpResponse(
    beast::tcp_stream &stream,
    unsigned version,
    beast::http::status status,
    const std::string &message = "")
{
    beast::http::response<beast::http::string_body> response{status, version};
    response.set(beast::http::field::server, "KleinBot");
    response.keep_alive(false);
    response.body() = message;
    response.prepare_payload();
    beast::error_code ignoredError;
    beast::http::write(stream, response, ignoredError);
}

// 请求一个字节都没发出去（协议端没开、连不上）：对方肯定没收到。发出过一部分就说不准了
bool nothingWasSent(CURL *curl)
{
    long sentBytes = 0;
    return curl_easy_getinfo(curl, CURLINFO_REQUEST_SIZE, &sentBytes) == CURLE_OK && sentBytes == 0;
}

// 一次投递的回执只发一次：离开作用域时若还没发过，按 unknown 兜底
// （异常路径、provider 初始化失败等都走这里，不会漏回执也不会伪造 sent）
class ReceiptOnce
{
public:
    ReceiptOnce(DeliveryReceiptSink *sink, std::string correlationId)
        : sink(sink), correlationId(std::move(correlationId)) {}

    ~ReceiptOnce()
    {
        if (!sent)
            emit("unknown", "", 0, "未取得协议响应");
    }

    void emit(const char *status, std::string messageIdRaw, std::int64_t retcode,
              std::string detail)
    {
        if (sent || sink == nullptr || correlationId.empty())
        {
            sent = true;
            return;
        }
        sent = true;
        DeliveryReceipt receipt;
        receipt.correlation_id = correlationId;
        receipt.status = status;
        receipt.message_id_raw = std::move(messageIdRaw);
        receipt.retcode = retcode;
        receipt.detail = std::move(detail);
        try
        {
            sink->onReceipt(std::move(receipt));
        }
        catch (const std::exception &error)
        {
            LOG_ERROR("投递回执处理异常：" + log_text::reasonOf(error));
        }
    }

private:
    DeliveryReceiptSink *const sink;
    const std::string correlationId;
    bool sent = false;
};

// 一条已连上的事件上报连接：读完一个请求、答复、关闭
struct EventConnection
{
    explicit EventConnection(tcp::socket socket) : stream(std::move(socket)) {}

    beast::tcp_stream stream;
    beast::flat_buffer buffer;
    beast::http::request_parser<beast::http::string_body> parser;
    beast::error_code readError;
    bool readCompleted = false;
    const std::chrono::steady_clock::time_point acceptedAt = std::chrono::steady_clock::now();
};

// 事件服务的一个监听周期。构造时开始监听；serve 一直服务到收到停止信号（返回）
// 或监听器出错（抛出，由调用方等一会儿再建一个新的）。
//
// 多条连接同时读：连上不发数据、或发得极慢的，只占着自己那一条，到时限关掉。
// 处理仍按连上的先后，保住消息的先后；但为先到的最多等 eventOrderGrace。
class EventServer
{
public:
    EventServer(const TransportConfig &config, InboundMessageQueue &inboundQueue,
                const OneBotEventDecoder &eventDecoder, const std::atomic<bool> &running);
    void serve();

private:
    // 同时保留的连接数；再多就断开最早的，免得占光描述符。协议端正常只用一两条
    static constexpr std::size_t kMaxConnections = 64;

    void startReading(tcp::socket socket);
    void answerReadyRequests();
    void answer(EventConnection &connection);

    const TransportConfig &config;
    InboundMessageQueue &inboundQueue;
    const OneBotEventDecoder &eventDecoder;
    const std::atomic<bool> &running;
    // 声明在连接之前、析构在连接之后：没执行的回调随它销毁，不会再碰已经没了的连接
    net::io_context ioContext{1};
    tcp::acceptor acceptor{ioContext};
    std::list<EventConnection> connections; // 按连上的先后；回调持有元素地址，所以用 list
};

EventServer::EventServer(const TransportConfig &config, InboundMessageQueue &inboundQueue,
                         const OneBotEventDecoder &eventDecoder, const std::atomic<bool> &running)
    : config(config), inboundQueue(inboundQueue), eventDecoder(eventDecoder), running(running)
{
    acceptor.open(tcp::v4());
    acceptor.set_option(tcp::acceptor::reuse_address(true));
    acceptor.bind({net::ip::make_address(config.http.eventBindHost), config.http.eventBindPort});
    acceptor.listen();
}

void EventServer::serve()
{
    tcp::socket socket{ioContext};
    beast::error_code acceptError;
    bool acceptCompleted = false;
    const auto acceptNext = [&]() {
        acceptCompleted = false;
        acceptor.async_accept(socket, [&](beast::error_code error) {
            acceptError = error;
            acceptCompleted = true;
        });
    };

    acceptNext();
    // 监听器出错后不再接新的，但先把已经连上的答完再重建：每条都有时限，不会一直等
    while (running.load() && !(acceptError && connections.empty()))
    {
        ioContext.run_one_for(std::chrono::milliseconds(50));
        ioContext.restart();
        if (acceptCompleted && !acceptError)
        {
            startReading(std::move(socket));
            acceptNext();
        }
        answerReadyRequests();
    }

    if (running.load())
    {
        throw beast::system_error(acceptError);
    }
}

void EventServer::startReading(tcp::socket socket)
{
    if (connections.size() >= kMaxConnections)
    {
        connections.front().stream.close(); // 它的读随即以错误结束，由 answerReadyRequests 收走
    }
    EventConnection &connection = connections.emplace_back(std::move(socket));
    connection.stream.expires_after(std::chrono::milliseconds(config.requestTimeoutMs));
    connection.parser.body_limit(config.maxBodyBytes);
    beast::http::async_read(connection.stream, connection.buffer, connection.parser,
        [&connection](beast::error_code error, std::size_t) {
            connection.readError = error;
            connection.readCompleted = true;
        });
}

void EventServer::answerReadyRequests()
{
    const auto now = std::chrono::steady_clock::now();
    for (auto connection = connections.begin(); connection != connections.end();)
    {
        if (!connection->readCompleted)
        {
            if (now - connection->acceptedAt < config.http.timing.eventOrderGrace)
            {
                return; // 它刚连上、多半马上就发完：后到的先等着，不抢在它前面
            }
            ++connection;
            continue;
        }

        try
        {
            answer(*connection);
        }
        catch (const std::exception &error)
        {
            LOG_ERROR("OneBot HTTP事件处理失败，只影响这一个请求：" + log_text::reasonOf(error));
        }
        connection = connections.erase(connection);
    }
}

void EventServer::answer(EventConnection &connection)
{
    beast::tcp_stream &stream = connection.stream;
    if (connection.readError)
    {
        const auto status = connection.readError == beast::http::error::body_limit
            ? beast::http::status::payload_too_large
            : beast::http::status::bad_request;
        sendHttpResponse(stream, 11, status);
        return;
    }

    const auto request = connection.parser.release();
    if (request.method() != beast::http::verb::post)
    {
        sendHttpResponse(stream, request.version(), beast::http::status::method_not_allowed);
        return;
    }
    if (request.target() != config.http.eventPath)
    {
        sendHttpResponse(stream, request.version(), beast::http::status::not_found);
        return;
    }

    const auto contentType = request[beast::http::field::content_type];
    if (contentType.substr(0, std::string_view("application/json").size()) != "application/json")
    {
        sendHttpResponse(stream, request.version(), beast::http::status::bad_request);
        return;
    }

    const auto authorization = request[beast::http::field::authorization];
    const auto signature = request["X-Signature"];
    const bool authenticationConfigured =
        !config.http.eventAuthToken.empty() ||
        !config.http.eventSignatureSecret.empty();
    const bool bearerAuthorized =
        !config.http.eventAuthToken.empty() &&
        BearerAuth::isAuthorized(
            std::string_view(authorization.data(), authorization.size()),
            config.http.eventAuthToken);
    const bool signatureAuthorized =
        !config.http.eventSignatureSecret.empty() &&
        WebhookSignature::isAuthorized(
            std::string_view(signature.data(), signature.size()),
            request.body(), config.http.eventSignatureSecret);
    if (authenticationConfigured && !bearerAuthorized && !signatureAuthorized)
    {
        sendHttpResponse(stream, request.version(), beast::http::status::unauthorized);
        LOG_WARNING("OneBot HTTP事件认证失败，已拒绝请求");
        return;
    }

    try
    {
        const std::string body = utils::toValidUtf8(request.body());
        const nlohmann::json payload = nlohmann::json::parse(body);
        if (!payload.is_object() || !payload.contains("post_type"))
        {
            sendHttpResponse(stream, request.version(), beast::http::status::bad_request);
            return;
        }

        if (auto event = eventDecoder.decode(body))
        {
            inboundQueue.push(std::move(*event));
        }
        sendHttpResponse(stream, request.version(), beast::http::status::no_content);
    }
    catch (const std::exception &)
    {
        sendHttpResponse(stream, request.version(), beast::http::status::bad_request);
    }
}
}

void OneBotHttpTransport::run(
    const TransportConfig &config,
    InboundMessageQueue &inboundQueue,
    OutboundMessageQueue &outboundQueue,
    const OneBotEventDecoder &eventDecoder,
    const OneBotMessageEncoder &messageEncoder,
    DeliveryReceiptSink *receiptSink,
    const std::atomic<bool> &running)
{
    std::atomic<bool> transportRunning{true};
    std::thread apiThread(
        runApiSender, std::cref(config), std::ref(outboundQueue),
        std::cref(messageEncoder), receiptSink, std::cref(transportRunning), std::cref(running));

    runEventServer(config, inboundQueue, eventDecoder, running);
    transportRunning.store(false);

    if (apiThread.joinable())
    {
        apiThread.join();
    }
    LOG_INFO("OneBot HTTP通信线程已退出");
}

void OneBotHttpTransport::runApiSender(
    const TransportConfig &config,
    OutboundMessageQueue &outboundQueue,
    const OneBotMessageEncoder &messageEncoder,
    DeliveryReceiptSink *receiptSink,
    const std::atomic<bool> &transportRunning,
    const std::atomic<bool> &running)
{
    HttpCancellationState cancellationState{transportRunning, running};
    while (transportRunning.load() && running.load())
    {
        auto delivery = outboundQueue.tryPop();
        if (!delivery)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        // 投递已离队：无论本轮请求成功与否（队列无重试），语音附件都在迭代结束时删除
        const VoiceAttachmentCleanup voiceCleanup{voiceAttachmentPath(delivery->message)};
        // 回执（R0.2）：HTTP 是同步请求-响应，响应体就是回执；未显式回报的路径兜底 unknown
        ReceiptOnce receipt{receiptSink, delivery->correlation_id};

        try
        {
            const OneBotAction action = messageEncoder.encode(*delivery);
            const std::string requestBody = action.params.dump();
            std::string responseBody;

            std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
            if (!curl)
            {
                LOG_ERROR("OneBot HTTP API初始化失败");
                continue;
            }

            curl_slist *rawHeaders = nullptr;
            rawHeaders = curl_slist_append(rawHeaders, "Content-Type: application/json");
            if (!config.http.apiAuthToken.empty())
            {
                const std::string authorization =
                    "Authorization: " + BearerAuth::buildAuthorizationValue(config.http.apiAuthToken);
                rawHeaders = curl_slist_append(rawHeaders, authorization.c_str());
            }
            std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
                rawHeaders, curl_slist_free_all);

            const std::string url = actionUrl(config.http.apiBaseUrl, action.action);
            curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
            CurlRequestControl::bypassProxy(curl.get()); // 本机协议端：不经任何代理
            curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
            curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
            curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, requestBody.c_str());
            curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, requestBody.size());
            // 停止信号不交给它：这里要同时看通信线程与程序两个标志，用下面自己的回调
            CurlRequestControl::configure(curl.get(), nullptr, config.connectTimeoutMs, config.requestTimeoutMs);
            curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L);
            curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, appendResponse);
            curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &responseBody);
            curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, cancelWhenStopped);
            curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &cancellationState);

            const CURLcode result = curl_easy_perform(curl.get());
            if (result != CURLE_OK)
            {
                if (running.load())
                {
                    LOG_ERROR("OneBot HTTP API请求失败：" + std::string(curl_easy_strerror(result)));
                }
                if (nothingWasSent(curl.get()))
                    receipt.emit("failed", "", 0, "没连上协议端，请求没有发出");
                continue;
            }

            long statusCode = 0;
            curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &statusCode);
            if (statusCode < 200 || statusCode >= 300)
            {
                LOG_ERROR("OneBot HTTP API返回状态码：" + std::to_string(statusCode));
                receipt.emit("failed", "", statusCode, "HTTP " + std::to_string(statusCode));
                continue;
            }

            if (!responseBody.empty())
            {
                const nlohmann::json response = nlohmann::json::parse(utils::toValidUtf8(responseBody));
                // 默认值等于“成功”的字段，写了却读不出，不能落到默认值上：这里有意用会抛的 value()，
                // 抛了就由 ReceiptOnce 兜底回 unknown（可能已送达，不能说成 sent 或 failed）
                const std::string status = response.value("status", "ok");
                const std::int64_t retcode = response.value("retcode", 0);
                if ((status != "ok" && status != "async") || retcode != 0)
                {
                    LOG_ERROR("OneBot HTTP API返回失败，retcode=" +
                              std::to_string(response.value("retcode", -1)));
                    receipt.emit("failed", "", retcode, "status=" + status);
                }
                else
                {
                    const nlohmann::json data = response.contains("data")
                                                    ? response["data"]
                                                    : nlohmann::json();
                    receipt.emit("sent", oneBotMessageIdRaw(data), retcode, "");
                }
            }
            else
            {
                // 2xx 但空响应体：协议端已受理但没给 message_id，按 sent（有明确受理）
                receipt.emit("sent", "", 0, "空响应体");
            }
        }
        catch (const std::exception &error)
        {
            LOG_ERROR("OneBot HTTP API处理失败：" + log_text::reasonOf(error));
        }
    }

    LOG_INFO("OneBot HTTP API发送线程已退出");
}

void OneBotHttpTransport::runEventServer(
    const TransportConfig &config,
    InboundMessageQueue &inboundQueue,
    const OneBotEventDecoder &eventDecoder,
    const std::atomic<bool> &running)
{
    const std::string endpoint =
        config.http.eventBindHost + ":" + std::to_string(config.http.eventBindPort);
    RetryLog retryLog;
    while (running.load())
    {
        std::string failure;
        try
        {
            EventServer server(config, inboundQueue, eventDecoder, running);
            retryLog.succeeded("OneBot HTTP事件服务已启动（监听 " + endpoint + "）");
            server.serve();
        }
        catch (const boost::system::system_error &error)
        {
            // 系统错误消息是本地 ANSI 编码（中文 Windows 为 GBK），转 UTF-8 后再进日志
            failure = utils::localToUtf8(error.what());
            if (error.code() == boost::asio::error::address_in_use)
            {
                failure = "监听地址已被占用（" + failure + "）";
            }
        }
        catch (const std::exception &error)
        {
            failure = log_text::reasonOf(error);
        }

        if (running.load())
        {
            retryLog.failed("OneBot HTTP事件服务异常（监听 " + endpoint + "）：" + failure +
                            "；稍后自动重新监听");
            waitBeforeRetry(running, config.http.timing.relistenDelay);
        }
    }

    LOG_INFO("OneBot HTTP事件服务线程已退出");
}
