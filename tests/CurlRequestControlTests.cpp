#include <gtest/gtest.h>

#include "utils/CurlRequestControl.h"
#include "Network/HttpApiChannel.h"
#include "Network/OneBotHttpTransport.h"
#include "../Library/httplib/httplib.h"
#include "Action/WebFetchAction.h"
#include "Asset/ImageAssetStore.h"
#include "ComputerStatus/ComputerStatus.h"
#include "ModelApiCaller/AnthropicStandard/AnthropicStandard.h"
#include "ModelApiCaller/Dock.hpp"
#include "ModelApiCaller/ModelHttp.h"
#include "ModelApiCaller/OpenAIStandard/OpenAIStandard.h"
#include "WebSearch/TavilySearchProvider.h"
#include "submodules/CloudMusicID/CloudMusicID.h"
#include "utils/Live.h"

#include <boost/asio.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <curl/curl.h>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cstdlib>
#include <optional>

namespace
{
size_t discardResponse(char *, size_t size, size_t count, void *)
{
    return size * count;
}
}

TEST(CurlRequestControlTest, CancelsConnectedRequestWhenApplicationStops)
{
    using boost::asio::ip::tcp;

    boost::asio::io_context ioContext;
    tcp::acceptor acceptor(ioContext, tcp::endpoint(tcp::v4(), 0));
    const unsigned short port = acceptor.local_endpoint().port();
    std::promise<void> requestReceived;
    std::mutex serverMutex;
    std::condition_variable serverChanged;
    bool releaseServer = false;

    std::thread server([&]() {
        tcp::socket socket(ioContext);
        acceptor.accept(socket);
        boost::asio::streambuf request;
        boost::asio::read_until(socket, request, "\r\n\r\n");
        requestReceived.set_value();

        std::unique_lock<std::mutex> lock(serverMutex);
        serverChanged.wait(lock, [&]() { return releaseServer; });
    });

    std::atomic<bool> running{true};
    auto request = std::async(std::launch::async, [&]() {
        CURL *curl = curl_easy_init();
        if (curl == nullptr)
            return CURLE_FAILED_INIT;

        const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/blocked";
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discardResponse);
        CurlRequestControl::configure(curl, &running, 1000, 10000);
        const CURLcode result = curl_easy_perform(curl);
        curl_easy_cleanup(curl);
        return result;
    });

    const auto received = requestReceived.get_future().wait_for(std::chrono::seconds(2));
    if (received == std::future_status::ready)
        running.store(false);

    const bool cancelledPromptly =
        request.wait_for(std::chrono::seconds(3)) == std::future_status::ready;

    {
        std::lock_guard<std::mutex> lock(serverMutex);
        releaseServer = true;
    }
    serverChanged.notify_all();
    server.join();

    ASSERT_EQ(received, std::future_status::ready);
    ASSERT_TRUE(cancelledPromptly);
    EXPECT_EQ(request.get(), CURLE_ABORTED_BY_CALLBACK);
}

namespace
{
// 本机假服务：接受连接、收下请求，然后一直不回数据，直到析构
class SilentServer
{
public:
    SilentServer()
    {
        server.Get(".*", [this](const httplib::Request &, httplib::Response &)
                   {
                       received = true;
                       std::unique_lock<std::mutex> lock(mutex);
                       changed.wait(lock, [this] { return released; });
                   });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~SilentServer()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
        }
        changed.notify_all();
        server.stop();
        thread.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
    bool waitForRequest() const
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!received && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return received;
    }

private:
    httplib::Server server;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> received{false};
    bool released = false;
    int port = 0;
};

// 本机假服务：任何 GET 都回同一段内容，并记下最近一次的查询参数
class FixedPageServer
{
public:
    explicit FixedPageServer(const std::string &body)
    {
        server.Get(".*", [this, body](const httplib::Request &request, httplib::Response &response)
                   {
                       {
                           std::lock_guard<std::mutex> lock(mutex);
                           params = request.params;
                       }
                       response.set_content(body, "text/plain");
                   });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~FixedPageServer()
    {
        server.stop();
        thread.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
    httplib::Params lastParams() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return params;
    }

private:
    httplib::Server server;
    std::thread thread;
    mutable std::mutex mutex;
    httplib::Params params;
    int port = 0;
};

constexpr long kShortTimeoutMs = 300;
// 到点或收到停止信号后应当很快返回；放宽到 10 秒是给负载高的机器留余地
constexpr std::chrono::seconds kPromptly{10};
// 只有停止信号能在 kPromptly 之内结束的请求用它
constexpr long kLongTimeoutMs = 60000;

CloudMusicOptions musicOptions(const std::string &url, long timeoutMs)
{
    CloudMusicOptions options;
    options.searchUrl = url;
    options.requestTimeoutMs = timeoutMs;
    return options;
}

PublicIpOptions ipOptions(std::vector<PublicIpService> services, long timeoutMs)
{
    PublicIpOptions options;
    options.services = std::move(services);
    options.requestTimeoutMs = timeoutMs;
    return options;
}
}

// Issue #41：对方接受连接后不回数据时，以前一直等下去
TEST(LowFrequencyRequestTest, SilentServerTimesOut)
{
    SilentServer server;
    const auto started = std::chrono::steady_clock::now();
    CloudMusicID music(nullptr, musicOptions(server.url(), kShortTimeoutMs));
    EXPECT_TRUE(music.searchSong("歌").is_null());
    ComputerStatus status(nullptr, ipOptions({{server.url(), "v4: "}}, kShortTimeoutMs));
    EXPECT_TRUE(status.getPublicIP().empty());
    EXPECT_LT(std::chrono::steady_clock::now() - started, kPromptly);
}

// Issue #41：程序停止时进行中的请求立即取消，不必等到时限
TEST(LowFrequencyRequestTest, StopSignalCancelsTheRequest)
{
    const auto returnsAfterStop = [](const std::function<void(const std::string &, std::atomic<bool> &)> &request)
    {
        SilentServer server;
        std::atomic<bool> running{true};
        auto finished = std::async(std::launch::async, [&] { request(server.url(), running); });
        EXPECT_TRUE(server.waitForRequest());
        running = false;
        return finished.wait_for(kPromptly) == std::future_status::ready;
    };
    EXPECT_TRUE(returnsAfterStop([](const std::string &url, std::atomic<bool> &running)
        { CloudMusicID(&running, musicOptions(url, kLongTimeoutMs)).searchSong("歌"); }));
    EXPECT_TRUE(returnsAfterStop([](const std::string &url, std::atomic<bool> &running)
        { ComputerStatus(&running, ipOptions({{url, "v4: "}}, kLongTimeoutMs)).getPublicIP(); }));
}

// Issue #41：歌名里的 &、=、换行只属于歌名，不会变成别的查询参数
TEST(LowFrequencyRequestTest, SongNameStaysOneParameter)
{
    FixedPageServer server(R"({"result":{"songs":[{"id":42}]}})");
    CloudMusicID music(nullptr, musicOptions(server.url(), kLongTimeoutMs));
    const std::string name = "爱&limit=50?a=b 100%\n+#";
    EXPECT_EQ(music.searchSong(name)["result"]["songs"][0]["id"], 42);
    EXPECT_EQ(server.lastParams(), (httplib::Params{{"s", name}, {"type", "1"}, {"limit", "1"}}));
}

// Issue #41：响应大小有上限，超过的当作失败；正常大小的照旧
TEST(LowFrequencyRequestTest, OversizedResponsesAreRejected)
{
    FixedPageServer hugeSong(R"({"padding":")" + std::string(2 * 1024 * 1024, 'x') + R"("})");
    EXPECT_TRUE(CloudMusicID(nullptr, musicOptions(hugeSong.url(), kLongTimeoutMs)).searchSong("歌").is_null());

    FixedPageServer hugePage(std::string(64 * 1024, 'x'));
    FixedPageServer address("192.0.2.1");
    ComputerStatus status(nullptr, ipOptions({{hugePage.url(), "v4: "}, {address.url(), "v6: "}}, kLongTimeoutMs));
    EXPECT_EQ(status.getPublicIP(), "v6: 192.0.2.1\n") << "一个没查到不影响另一个";
}

// 下载图片：超过 20MB 就停下，不会先把整个响应收进内存
TEST(LowFrequencyRequestTest, OversizedImageDownloadIsRejected)
{
    char directory[] = "/tmp/kleinbot-image-limit-XXXXXX";
    ASSERT_NE(mkdtemp(directory), nullptr);
    {
        FixedPageServer server(std::string(20 * 1024 * 1024 + 1, 'x'));
        ImageAssetStore store(std::string(directory) + "/assets.db", std::string(directory) + "/images");
        EXPECT_FALSE(store.importFromUrl(10, server.url(), 1).has_value());
        EXPECT_FALSE(store.findLatest(10).has_value());
    }
    std::filesystem::remove_all(directory);
}

TEST(ModelCancellationTest, SkipsAllAdapterRequestsAfterApplicationStops)
{
    std::atomic<bool> running{false};
    ChatModel model;
    ChatRequest request;
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network, &running);
    AnthropicStandard anthropic(network, &running);

    EXPECT_TRUE(openAI.request_chat(model, "model", request).cancelled);
    EXPECT_TRUE(openAI.request_vision(model, "model", "question", "base64").cancelled);
    EXPECT_TRUE(openAI.request_image(model, "model", "prompt").cancelled);
    EXPECT_TRUE(anthropic.request_chat(model, "model", request).cancelled);
    EXPECT_TRUE(anthropic.request_vision(model, "model", "question", "base64").cancelled);
    EXPECT_TRUE(anthropic.request_image(model, "model", "prompt").cancelled);
}

TEST(CurlRequestControlTest, MapsTransportFailuresToUserFacingErrors)
{
    EXPECT_EQ(CurlRequestControl::failureStatusCode(CURLE_OPERATION_TIMEDOUT), 504);
    EXPECT_STREQ(CurlRequestControl::failureMessage(CURLE_OPERATION_TIMEDOUT),
                 "模型请求超时，请稍后重试。");
    EXPECT_EQ(CurlRequestControl::failureStatusCode(CURLE_COULDNT_CONNECT), 503);
    EXPECT_STREQ(CurlRequestControl::failureMessage(CURLE_COULDNT_CONNECT),
                 "无法连接模型服务，请稍后重试。");
}

TEST(ModelFailureTest, ReturnsConfigurationErrorInsteadOfParsingEmptyResponse)
{
    std::atomic<bool> running{true};
    ChatModel model;
    ChatRequest request;
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network, &running);
    AnthropicStandard anthropic(network, &running);

    const ChatResponse openAIResponse = openAI.request_chat(model, "model", request);
    EXPECT_EQ(openAIResponse.code, 500);
    EXPECT_EQ(openAIResponse.error_message, "模型服务配置不完整，请联系管理员。");

    const ChatResponse anthropicResponse = anthropic.request_chat(model, "model", request);
    EXPECT_EQ(anthropicResponse.code, 500);
    EXPECT_EQ(anthropicResponse.error_message, "模型服务配置不完整，请联系管理员。");
}

// R1.b 前置：ChatRequest.timeout_ms 一路透传到适配器的 curl 超时。本地服务器只收请求
// 不应答：带 300ms 超时的 chat 请求应在秒级内以"超时"失败（默认 300 秒则会一直挂着）
TEST(ModelTimeoutTest, ChatRequestTimeoutReachesBothAdapters)
{
    using boost::asio::ip::tcp;

    boost::asio::io_context ioContext;
    tcp::acceptor acceptor(ioContext, tcp::endpoint(tcp::v4(), 0));
    const unsigned short port = acceptor.local_endpoint().port();
    std::mutex serverMutex;
    std::condition_variable serverChanged;
    bool releaseServer = false;

    std::thread server([&]() {
        std::vector<tcp::socket> held;
        for (int index = 0; index < 2; ++index)
        {
            tcp::socket socket(ioContext);
            acceptor.accept(socket);
            held.push_back(std::move(socket));
        }
        std::unique_lock<std::mutex> lock(serverMutex);
        serverChanged.wait(lock, [&]() { return releaseServer; });
    });

    std::atomic<bool> running{true};
    ChatModel model;
    model.endpoint = "http://127.0.0.1:" + std::to_string(port) + "/v1/chat";
    model.api_key = "test-key";
    ChatRequest request;
    request.history.push_back({"user", "hi"});
    request.timeout_ms = 300;
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network, &running);
    AnthropicStandard anthropic(network, &running);

    const auto started = std::chrono::steady_clock::now();
    const ChatResponse openAIResponse = openAI.request_chat(model, "model", request);
    const ChatResponse anthropicResponse = anthropic.request_chat(model, "model", request);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    {
        std::lock_guard<std::mutex> lock(serverMutex);
        releaseServer = true;
    }
    serverChanged.notify_all();
    server.join();

    EXPECT_LT(elapsed, std::chrono::seconds(5));
    EXPECT_EQ(openAIResponse.code, 504);
    EXPECT_EQ(anthropicResponse.code, 504);
    EXPECT_EQ(openAIResponse.error_message, "模型请求超时，请稍后重试。");
}

namespace
{
// 本地假服务：记下每个请求的请求行，回一个最小的 200 响应。经 HTTP 代理发出的请求，
// 请求行里是完整网址（"POST http://目标/路径 HTTP/1.1"），据此判断请求经过了哪一个代理
class RequestLineRecorder
{
public:
    enum class Start
    {
        Listening,
        PortOnly // 只占住端口，连过来会被拒绝，直到调用 listen()
    };

    // missingBytes：声明的长度比实际发出的多这么多字节，对端看到的就是“发到一半断开”
    explicit RequestLineRecorder(std::string responseBody, std::size_t missingBytes = 0,
                                 Start start = Start::Listening)
        : acceptor(ioContext), responseBody(std::move(responseBody)), missingBytes(missingBytes)
    {
        acceptor.open(boost::asio::ip::tcp::v4());
        acceptor.bind({boost::asio::ip::address_v4::loopback(), 0});
        port = acceptor.local_endpoint().port();
        if (start == Start::Listening)
            listen();
    }

    void listen()
    {
        acceptor.listen();
        server = std::thread([this]() { serve(); });
    }

    ~RequestLineRecorder()
    {
        stopping = true;
        // 连自己一次，叫醒阻塞的 accept
        boost::system::error_code ignored;
        boost::asio::ip::tcp::socket waker(ioContext);
        waker.connect(acceptor.local_endpoint(), ignored);
        server.join();
    }

    std::vector<std::string> lines() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return requestLines;
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }

private:
    void serve()
    {
        while (true)
        {
            boost::asio::ip::tcp::socket socket(ioContext);
            boost::system::error_code error;
            acceptor.accept(socket, error);
            if (stopping.load() || error)
                return;
            boost::asio::streambuf buffer;
            const std::size_t headerBytes = boost::asio::read_until(socket, buffer, "\r\n\r\n", error);
            if (error)
                continue;
            const std::string received(boost::asio::buffers_begin(buffer.data()),
                                       boost::asio::buffers_end(buffer.data()));
            const std::string header = received.substr(0, headerBytes);
            {
                std::lock_guard<std::mutex> lock(mutex);
                requestLines.push_back(header.substr(0, header.find("\r\n")));
            }
            // 读完请求体再回应，免得对端写到一半被重置
            std::string lowered = header;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
            const std::string marker = "content-length:";
            const std::size_t at = lowered.find(marker);
            const std::size_t contentLength =
                at == std::string::npos ? 0 : std::stoul(header.substr(at + marker.size()));
            const std::size_t bodyBytes = received.size() - headerBytes;
            if (bodyBytes < contentLength)
                boost::asio::read(socket, buffer, boost::asio::transfer_exactly(contentLength - bodyBytes), error);
            const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                                         std::to_string(responseBody.size() + missingBytes) +
                                         "\r\nConnection: close\r\n\r\n" + responseBody;
            boost::asio::write(socket, boost::asio::buffer(response), error);
        }
    }

    boost::asio::io_context ioContext;
    boost::asio::ip::tcp::acceptor acceptor;
    std::string responseBody;
    std::size_t missingBytes;
    unsigned short port = 0;
    std::atomic<bool> stopping{false};
    std::thread server;
    mutable std::mutex mutex;
    std::vector<std::string> requestLines;
};
}

// 重试规则（Issue #24）：只有请求还没送到对方的失败才重试，送出之后的失败重发会重复计费
TEST(ModelRetryTest, OnlyFailuresBeforeSendingMayBeRetried)
{
    for (const CURLcode beforeSending : {CURLE_COULDNT_RESOLVE_PROXY, CURLE_COULDNT_RESOLVE_HOST,
                                         CURLE_COULDNT_CONNECT, CURLE_SSL_CONNECT_ERROR, CURLE_PROXY})
        EXPECT_TRUE(model_http::failedBeforeSending(beforeSending)) << curl_easy_strerror(beforeSending);
    for (const CURLcode maybeProcessed : {CURLE_SEND_ERROR, CURLE_RECV_ERROR, CURLE_GOT_NOTHING, CURLE_PARTIAL_FILE,
                                          CURLE_OPERATION_TIMEDOUT, CURLE_ABORTED_BY_CALLBACK, CURLE_WRITE_ERROR})
        EXPECT_FALSE(model_http::failedBeforeSending(maybeProcessed)) << curl_easy_strerror(maybeProcessed);
}

TEST(ModelRetryTest, RefusedConnectionIsRetriedUntilTheServiceIsUp)
{
    std::atomic<bool> running{true};
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network, &running);
    RequestLineRecorder server(R"({"choices":[{"message":{"content":"ok"}}]})", 0,
                               RequestLineRecorder::Start::PortOnly);
    ChatModel model;
    model.endpoint = server.url() + "/v1/chat";
    model.api_key = "test-key";
    ChatRequest request;
    request.history.push_back({"user", "hi"});

    auto pending = std::async(std::launch::async, [&]() { return openAI.request_chat(model, "model", request); });
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // 第一次已被拒绝，下一次在 1 秒后
    server.listen();
    const ChatResponse response = pending.get();

    EXPECT_EQ(response.code, 200);
    EXPECT_EQ(response.content, "ok");
    EXPECT_EQ(server.lines().size(), 1u);
}

// 半截里恰好有一份完整的 JSON：它也不能当成回复交出去
TEST(ModelRetryTest, TruncatedResponseIsNeitherRetriedNorHandedOver)
{
    const std::string body = R"({"choices":[{"message":{"content":"半截"}}],"content":[{"type":"text","text":"半截"}]})";
    std::atomic<bool> running{true};
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network, &running);
    AnthropicStandard anthropic(network, &running);
    ChatModel model;
    model.api_key = "test-key";
    ChatRequest request;
    request.history.push_back({"user", "hi"});

    for (LLMPort *port : {static_cast<LLMPort *>(&openAI), static_cast<LLMPort *>(&anthropic)})
    {
        RequestLineRecorder truncated(body, 10);
        model.endpoint = truncated.url() + "/v1/chat";
        const ChatResponse failed = port->request_chat(model, "model", request);
        EXPECT_EQ(failed.code, 503);
        EXPECT_EQ(failed.error_message, "无法连接模型服务，请稍后重试。");
        EXPECT_TRUE(failed.content.empty());
        EXPECT_EQ(truncated.lines().size(), 1u) << "对方可能已经计费，不重发";

        RequestLineRecorder healthy(body);
        model.endpoint = healthy.url() + "/v1/chat";
        const ChatResponse ok = port->request_chat(model, "model", request);
        EXPECT_EQ(ok.code, 200);
        EXPECT_EQ(ok.content, "半截");
        EXPECT_EQ(healthy.lines().size(), 1u);
    }
}

// 配置实时生效（L1.e）：两个模型适配器、搜索、抓取都在每次请求开头取代理。代理从 A 换成 B
// 之后，四者的下一次请求都经 B 发出。目标地址用 .invalid 域名：只有经代理才发得出去
TEST(ProxyLiveConfigTest, ModelSearchAndFetchUseReplacedProxyOnNextRequest)
{
    const std::string body = R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}],)"
                             R"("content":[{"type":"text","text":"ok"}],"stop_reason":"end_turn",)"
                             R"("results":[]})";
    RequestLineRecorder proxyA(body);
    RequestLineRecorder proxyB(body);
    std::atomic<bool> running{true};

    Live<DockOptions> network{DockOptions{proxyA.url()}};
    OpenAIStandard openAI(network, &running);
    AnthropicStandard anthropic(network, &running);
    ChatModel model;
    model.endpoint = "http://model.invalid/v1/chat";
    model.api_key = "test-key";
    ChatRequest request;
    request.history.push_back({"user", "hi"});

    WebSearchOptions searchOptions;
    searchOptions.endpoint = "http://search.invalid/search";
    searchOptions.apiKey = "search-key";
    searchOptions.proxy = proxyA.url();
    Live<WebSearchOptions> liveSearch(searchOptions);
    TavilySearchProvider search(liveSearch, &running);
    SearchRequest query;
    query.query = "query";
    query.maxResults = 1;

    WebFetchOptions fetchOptions;
    fetchOptions.cacheTtlSeconds = 0; // 不缓存：两轮抓取都真的发请求
    fetchOptions.proxy = proxyA.url();
    Live<WebFetchOptions> liveFetch(fetchOptions);
    WebFetchAction fetch(liveFetch, &running);
    const nlohmann::json page = {{"url", "http://fetch.invalid/page"}};

    const auto sendAll = [&]() {
        EXPECT_EQ(openAI.request_chat(model, "model", request).code, 200);
        EXPECT_EQ(anthropic.request_chat(model, "model", request).code, 200);
        EXPECT_NO_THROW(search.search(query));
        const nlohmann::json fetched = nlohmann::json::parse(fetch.execute(page, {}).content);
        EXPECT_FALSE(fetched.contains("error")) << fetched.dump();
    };
    const std::vector<std::string> expected = {
        "POST http://model.invalid/v1/chat HTTP/1.1", "POST http://model.invalid/v1/chat HTTP/1.1",
        "POST http://search.invalid/search HTTP/1.1", "GET http://fetch.invalid/page HTTP/1.1"};

    sendAll();
    EXPECT_EQ(proxyA.lines(), expected);
    EXPECT_TRUE(proxyB.lines().empty());

    network.set(DockOptions{proxyB.url()});
    searchOptions.proxy = proxyB.url();
    liveSearch.set(searchOptions);
    fetchOptions.proxy = proxyB.url();
    liveFetch.set(fetchOptions);
    sendAll();
    EXPECT_EQ(proxyA.lines(), expected) << "换代理之后不再经过旧代理";
    EXPECT_EQ(proxyB.lines(), expected);
}

namespace
{
// 把代理相关的环境变量临时指向一个没人监听的端口，析构时恢复原值
class DeadProxyEnvironment
{
public:
    DeadProxyEnvironment()
    {
        for (const char *name : kNames)
        {
            const char *value = std::getenv(name);
            saved.emplace_back(name, value ? std::optional<std::string>(value) : std::nullopt);
            if (std::string(name).find("no_proxy") != std::string::npos ||
                std::string(name).find("NO_PROXY") != std::string::npos)
                setenv(name, "localhost,127.0.0.0/8,::1", 1); // libcurl 7.81 不认的网段写法，与真机一致
            else
                setenv(name, "http://127.0.0.1:9", 1); // discard 端口，本机没人监听
        }
    }
    ~DeadProxyEnvironment()
    {
        for (const auto &[name, value] : saved)
        {
            if (value)
                setenv(name.c_str(), value->c_str(), 1);
            else
                unsetenv(name.c_str());
        }
    }

private:
    static constexpr const char *kNames[] = {"http_proxy", "HTTP_PROXY", "https_proxy", "HTTPS_PROXY",
                                             "all_proxy", "ALL_PROXY", "no_proxy", "NO_PROXY"};
    std::vector<std::pair<std::string, std::optional<std::string>>> saved;
};

// 本机假协议端：POST /get_status 回一个成功的 OneBot 响应
struct LocalOneBot
{
    httplib::Server server;
    std::thread thread;
    int port = 0;
    std::atomic<int> hits{0};

    LocalOneBot()
    {
        server.Post("/get_status", [this](const httplib::Request &, httplib::Response &response)
                    {
                        ++hits;
                        response.set_content(R"({"status":"ok","retcode":0,"data":{"online":true}})",
                                             "application/json");
                    });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~LocalOneBot()
    {
        server.stop();
        if (thread.joinable())
            thread.join();
    }
};
} // namespace

// 2026-11-23 真机：终端带着 http_proxy=127.0.0.1:10808、no_proxy=…127.0.0.0/8，代理没开，
// 机器人调 127.0.0.1:4000 一直“Couldn't connect to server”。协议端通道必须无视环境代理
TEST(OneBotChannelProxyTest, HttpApiChannelIgnoresEnvironmentProxy)
{
    LocalOneBot onebot;
    ASSERT_GT(onebot.port, 0);
    DeadProxyEnvironment environment;
    HttpApiChannel channel("http://127.0.0.1:" + std::to_string(onebot.port), "", 2000, 2000);
    const OneBotApiResult result = channel.call("get_status", nlohmann::json::object(),
                                                std::chrono::milliseconds(2000));
    EXPECT_FALSE(result.networkError);
    EXPECT_EQ(result.status, "ok");
    EXPECT_EQ(onebot.hits.load(), 1);
}

// 对照：同样的环境下不加 bypassProxy 的普通请求会被交给死代理（证明测试环境确实复现了问题）
TEST(OneBotChannelProxyTest, PlainCurlWouldFollowTheDeadProxy)
{
    LocalOneBot onebot;
    ASSERT_GT(onebot.port, 0);
    DeadProxyEnvironment environment;
    const std::string url = "http://127.0.0.1:" + std::to_string(onebot.port) + "/get_status";
    const auto perform = [&url](bool bypass)
    {
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
        curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, "{}");
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, 2000L);
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, 2000L);
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, discardResponse);
        if (bypass)
            CurlRequestControl::bypassProxy(curl.get());
        return curl_easy_perform(curl.get());
    };
    const CURLcode plain = perform(false);
    const int hitsAfterPlain = onebot.hits.load();
    EXPECT_EQ(perform(true), CURLE_OK);
    EXPECT_EQ(onebot.hits.load(), hitsAfterPlain + 1);
    // libcurl 认得 127.0.0.0/8 的版本会直连成功，那时这条对照不成立，不算失败
    if (plain != CURLE_OK)
    {
        EXPECT_EQ(hitsAfterPlain, 0);
    }
}

namespace
{
// 本机假服务：任何 POST 都回同一个状态码与响应体，并记下最近一次收到的请求体
struct FixedReplyServer
{
    httplib::Server server;
    std::thread thread;
    int port = 0;

    FixedReplyServer(int status, const std::string &body)
    {
        server.Post(".*", [this, status, body](const httplib::Request &request, httplib::Response &response)
                    {
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            requestBody = request.body;
                        }
                        response.status = status;
                        response.set_content(body, "text/html");
                    });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~FixedReplyServer()
    {
        server.stop();
        if (thread.joinable())
            thread.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
    std::string lastRequestBody() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return requestBody;
    }

private:
    mutable std::mutex mutex;
    std::string requestBody;
};
}

// Issue #42：看图请求按图片自己的文件头标格式；JPEG 与认不出的图片，请求与以前逐字节相同
TEST(ModelVisionRequestTest, LabelsTheImageByItsOwnHeader)
{
    std::atomic<bool> running{true};
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network, &running);
    AnthropicStandard anthropic(network, &running);
    FixedReplyServer server(200, R"({"choices":[{"message":{"content":"ok"}}],"content":[{"type":"text","text":"ok"}]})");
    ASSERT_GT(server.port, 0);
    ChatModel model;
    model.endpoint = server.url() + "/v1/chat";
    model.api_key = "test-key";

    struct Image
    {
        std::string base64;
        std::string mimeType;
    };
    for (const Image &image : {Image{"/9j/4AAQSkZJRgABAQ==", "image/jpeg"},       // FF D8 FF E0 .. "JFIF"
                               Image{"iVBORw0KGgoAAAANSUhEUg==", "image/png"},    // 89 "PNG" 0D 0A 1A 0A .. "IHDR"
                               Image{"R0lGODdhAQABAA==", "image/gif"},            // "GIF87a"
                               Image{"R0lGODlhAQABAA==", "image/gif"},            // "GIF89a"
                               Image{"UklGRiQAAABXRUJQVlA4IA==", "image/webp"},   // "RIFF" 长度 "WEBP" "VP8 "
                               Image{"UklGRiQAAABXQVZFZm10IA==", "image/jpeg"},   // "RIFF" 长度 "WAVE"：不是图片
                               Image{"aGVsbG8=", "image/jpeg"},
                               Image{"", "image/jpeg"}})
    {
        EXPECT_EQ(openAI.request_vision(model, "m", "q", image.base64).code, 200);
        EXPECT_EQ(server.lastRequestBody(),
                  R"({"messages":[{"content":[{"text":"q","type":"text"},{"image_url":{"url":"data:)" + image.mimeType +
                      ";base64," + image.base64 + R"("},"type":"image_url"}],"role":"user"}],"model":"m"})");

        EXPECT_EQ(anthropic.request_vision(model, "m", "q", image.base64).code, 200);
        EXPECT_EQ(server.lastRequestBody(),
                  R"({"max_tokens":4096,"messages":[{"content":[{"source":{"data":")" + image.base64 +
                      R"(","media_type":")" + image.mimeType +
                      R"(","type":"base64"},"type":"image"},{"text":"q","type":"text"}],"role":"user"}],"model":"m"})");
    }
}

// 用途标签与会话标识只给自己统计用：对方收到的请求体，带不带它们逐字节相同
TEST(ModelUsageLabelTest, LabelAndConversationNeverReachTheProvider)
{
    const std::string label = "用途标签";
    const std::string conversation = "会话标识";
    std::atomic<bool> running{true};
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network, &running);
    FixedReplyServer server(200, R"({"choices":[{"message":{"content":"ok"}}],"content":[{"type":"text","text":"ok"}]})");
    ASSERT_GT(server.port, 0);

    ChatRequest plain;
    plain.system_prompt = "系统";
    plain.history.push_back({"user", "在吗"});
    plain.tools = {R"({"type":"function","function":{"name":"get_time","description":"现在几点","parameters":{}}})"};
    ChatRequest labelled = plain;
    labelled.usage_label = label;
    labelled.conversation_id = conversation;

    for (const char *standard : {"OpenAI", "Anthropic"})
    {
        ChatModel model;
        model.api_standard = standard;
        model.endpoint = server.url() + "/v1/chat";
        model.api_key = "test-key";
        const auto expectSameBody = [&](const std::function<int()> &withoutLabel, const std::function<int()> &withLabel)
        {
            EXPECT_EQ(withoutLabel(), 200) << standard;
            const std::string expected = server.lastRequestBody();
            EXPECT_FALSE(expected.empty()) << standard;
            EXPECT_EQ(withLabel(), 200) << standard;
            EXPECT_EQ(server.lastRequestBody(), expected) << standard;
            EXPECT_EQ(server.lastRequestBody().find(label), std::string::npos) << standard;
            EXPECT_EQ(server.lastRequestBody().find(conversation), std::string::npos) << standard;
        };

        expectSameBody([&] { return dock.RequestChat(model, "m", plain).code; },
                       [&] { return dock.RequestChat(model, "m", labelled).code; });
        expectSameBody([&] { return dock.RequestVision(model, "m", "看图", "aGVsbG8=").code; },
                       [&] { return dock.RequestVision(model, "m", "看图", "aGVsbG8=", label, conversation).code; });
        if (std::string(standard) == "OpenAI") // Anthropic 不能生图，不发请求
            expectSameBody([&] { return dock.RequestDraw(model, "m", "画图").code; },
                           [&] { return dock.RequestDraw(model, "m", "画图", label, conversation).code; });
    }
}

// Issue #21：HTTP 200 但响应体不是 JSON（网关的登录页、错误页）是失败，调用方只认返回码，所以要换成 502；
// 供应商自己给的失败码更具体，不盖掉
TEST(ModelFailureTest, MalformedBodyIsAFailureButKeepsTheProvidersOwnErrorCode)
{
    std::atomic<bool> running{true};
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network, &running);
    AnthropicStandard anthropic(network, &running);
    ChatRequest request;
    request.history.push_back({"user", "hi"});
    ChatModel model;
    model.api_key = "k";

    for (const auto &[status, expected] : {std::pair<int, int>{200, 502}, std::pair<int, int>{404, 404}})
    {
        FixedReplyServer server(status, "<html>网关页面</html>");
        ASSERT_GT(server.port, 0);
        model.endpoint = server.url() + "/v1/chat";
        for (LLMPort *port : {static_cast<LLMPort *>(&openAI), static_cast<LLMPort *>(&anthropic)})
        {
            const ChatResponse chat = port->request_chat(model, "model", request);
            EXPECT_EQ(chat.code, expected);
            EXPECT_FALSE(chat.error_message.empty());
            const VisionResponse vision = port->request_vision(model, "model", "question", "aGVsbG8=");
            EXPECT_EQ(vision.code, expected);
            EXPECT_FALSE(vision.error_message.empty());
        }
        EXPECT_EQ(openAI.request_image(model, "model", "prompt").code, expected);
    }

    FixedReplyServer healthy(200, R"({"choices":[{"finish_reason":"stop","message":{"content":"你好"}}]})");
    model.endpoint = healthy.url() + "/v1/chat";
    const ChatResponse ok = openAI.request_chat(model, "model", request);
    EXPECT_EQ(ok.code, 200);
    EXPECT_EQ(ok.content, "你好");
}

// Issue #25：HTTP 200 的合法 JSON 里没有回复，也是失败；供应商自己的失败码不盖掉，它报错的原话照旧交出去
TEST(ModelFailureTest, MissingReplyIsAFailureButKeepsTheProvidersOwnError)
{
    std::atomic<bool> running{true};
    Live<DockOptions> network{DockOptions{}};
    OpenAIStandard openAI(network, &running);
    AnthropicStandard anthropic(network, &running);
    ChatRequest request;
    request.history.push_back({"user", "hi"});
    ChatModel model;
    model.api_key = "k";

    const std::string noReply = "模型服务的返回里没有回复内容，请稍后重试。";
    struct Case
    {
        int status;
        std::string body;
        int expectedCode;
        std::string expectedMessage;
    };
    for (const Case &item : {Case{200, R"({"message":"rate limited"})", 502, noReply},
                             Case{429, R"({"message":"rate limited"})", 429, noReply},
                             Case{429, R"({"error":{"message":"rate limited"}})", 429, "rate limited"}})
    {
        FixedReplyServer server(item.status, item.body);
        ASSERT_GT(server.port, 0);
        model.endpoint = server.url() + "/v1/chat";
        for (LLMPort *port : {static_cast<LLMPort *>(&openAI), static_cast<LLMPort *>(&anthropic)})
        {
            const ChatResponse chat = port->request_chat(model, "model", request);
            EXPECT_EQ(chat.code, item.expectedCode) << item.body;
            EXPECT_EQ(chat.error_message, item.expectedMessage) << item.body;
            EXPECT_TRUE(chat.content.empty()) << item.body;
        }
    }
}

// 协议端响应里的 null 按默认值；retcode 例外：它的默认值等于成功，写了却读不出、或整份不是对象，都算没调通
TEST(OneBotHttpApiParseTest, NullFieldsFallBackButNonObjectBodyIsAFailure)
{
    const auto call = [](const std::string &body)
    {
        FixedReplyServer server(200, body);
        HttpApiChannel channel(server.url(), "", 2000, 2000);
        return channel.call("get_group_list", nlohmann::json::object(), std::chrono::milliseconds(2000));
    };
    const OneBotApiResult tolerant = call(R"({"status":null,"retcode":0,"data":[{"group_id":1}],"echo":null})");
    EXPECT_FALSE(tolerant.networkError);
    EXPECT_TRUE(tolerant.status.empty());
    EXPECT_EQ(tolerant.retcode, 0);
    EXPECT_EQ(tolerant.data.size(), 1u);
    EXPECT_NE(tolerant.echo, 0) << "沿用请求自己的 echo";

    const OneBotApiResult omitted = call(R"({"status":"ok"})");
    EXPECT_FALSE(omitted.networkError) << "没写 retcode：照旧按 0";
    EXPECT_EQ(omitted.retcode, 0);
    EXPECT_TRUE(call(R"({"status":"ok","retcode":null})").networkError);
    EXPECT_TRUE(call(R"({"status":"failed","retcode":"1404"})").networkError);

    EXPECT_TRUE(call("[]").networkError);
    EXPECT_TRUE(call("null").networkError);
    EXPECT_TRUE(call("<html></html>").networkError);
}

namespace
{
// 收一条回执；传输线程写、测试线程等
class SingleReceiptSink final : public DeliveryReceiptSink
{
public:
    void onReceipt(DeliveryReceipt receipt) override { received.set_value(std::move(receipt)); }
    std::promise<DeliveryReceipt> received;
};

// 投递一条消息给 apiBaseUrl，返回回执的状态
std::string receiptStatusFrom(const std::string &apiBaseUrl, int requestTimeoutMs)
{
    TransportConfig config;
    config.http.apiBaseUrl = apiBaseUrl;
    config.requestTimeoutMs = requestTimeoutMs;
    InboundMessageQueue inbound;
    OutboundMessageQueue outbound;
    const OneBotEventDecoder decoder;
    const OneBotMessageEncoder encoder;
    SingleReceiptSink sink;
    std::future<DeliveryReceipt> receipt = sink.received.get_future();
    outbound.push({DirectMessageTarget{"10001"}, TextMessage{"你好"}, std::nullopt, "delivery-1"});
    std::atomic<bool> running{true};
    std::thread transport([&]
                          { OneBotHttpTransport::run(config, inbound, outbound, decoder, encoder, &sink, running); });
    const bool ready = receipt.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    running.store(false);
    transport.join();
    return ready ? receipt.get().status : std::string("没有回执");
}

// 占住一个本机端口：不监听时连接被拒，监听时连得上、但永远没人回话
class UnansweredPort
{
public:
    explicit UnansweredPort(bool listening) : descriptor(::socket(AF_INET, SOCK_STREAM, 0))
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(address);
        auto *generic = reinterpret_cast<sockaddr *>(&address);
        EXPECT_EQ(::bind(descriptor, generic, length), 0);
        EXPECT_EQ(::getsockname(descriptor, generic, &length), 0);
        if (listening)
        {
            EXPECT_EQ(::listen(descriptor, 1), 0);
        }
        port = ntohs(address.sin_port);
    }
    ~UnansweredPort() { ::close(descriptor); }
    UnansweredPort(const UnansweredPort &) = delete;
    UnansweredPort &operator=(const UnansweredPort &) = delete;

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
    unsigned short number() const { return static_cast<unsigned short>(port); }

private:
    const int descriptor;
    int port = 0;
};
}

// HTTP 投递的回执：status、retcode 的默认值等于“已受理”，写了却读不出时只能说不知道，
// 说成 sent 是伪造，说成 failed 可能引来重发
TEST(OneBotHttpReceiptTest, UnreadableStatusOrRetcodeIsUnknownNotSent)
{
    const auto receiptFor = [](const std::string &body)
    {
        FixedReplyServer server(200, body);
        return receiptStatusFrom(server.url(), 5000);
    };

    EXPECT_EQ(receiptFor(R"({"status":"ok","retcode":0,"data":{"message_id":7}})"), "sent");
    EXPECT_EQ(receiptFor("{}"), "sent") << "两个键都没写：照旧算已受理";
    EXPECT_EQ(receiptFor(R"({"status":"failed","retcode":1404})"), "failed");
    for (const char *unreadable : {R"({"status":"ok","retcode":null})", R"({"status":"ok","retcode":"1404"})",
                                   R"({"status":null,"retcode":0})", R"({"status":1,"retcode":0})", "[]", "null"})
        EXPECT_EQ(receiptFor(unreadable), "unknown") << unreadable;
}

// 没连上协议端时一个字节都没发出去，是确定没送到；连上了却等不到答复，可能已经送到
TEST(OneBotHttpReceiptTest, RefusedConnectionIsFailedButMissingReplyIsUnknown)
{
    const UnansweredPort closed(false);
    EXPECT_EQ(receiptStatusFrom(closed.url(), 2000), "failed");
    const UnansweredPort silent(true);
    EXPECT_EQ(receiptStatusFrom(silent.url(), 300), "unknown");
}

// 群名里有坏字节：整份响应照常可用
TEST(OneBotHttpApiParseTest, BrokenBytesDoNotLoseTheResponse)
{
    FixedReplyServer server(200, "{\"status\":\"ok\",\"retcode\":0,\"data\":[{\"group_name\":\"群\xE5\x86\"}]}");
    HttpApiChannel channel(server.url(), "", 2000, 2000);
    const OneBotApiResult result =
        channel.call("get_group_list", nlohmann::json::object(), std::chrono::milliseconds(2000));
    ASSERT_FALSE(result.networkError);
    EXPECT_EQ(result.data[0]["group_name"], "群\xEF\xBF\xBD");
}

// 协议端推来的事件里有坏字节：照常收下，不回 400
TEST(OneBotHttpEventTest, BrokenBytesDoNotRejectTheEvent)
{
    TransportConfig config;
    config.http.apiBaseUrl = "http://127.0.0.1:9";
    config.http.eventBindPort = UnansweredPort(false).number();
    InboundMessageQueue inbound;
    OutboundMessageQueue outbound;
    const OneBotEventDecoder decoder;
    const OneBotMessageEncoder encoder;
    std::atomic<bool> running{true};
    std::thread transport([&]
                          { OneBotHttpTransport::run(config, inbound, outbound, decoder, encoder, nullptr, running); });

    const std::string event = "{\"post_type\":\"message\",\"message_type\":\"private\",\"user_id\":10001,"
                              "\"message\":[{\"type\":\"text\",\"data\":{\"text\":\"你好\xE5\x86\"}}]}";
    httplib::Client client("127.0.0.1", config.http.eventBindPort);
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (status == 0 && std::chrono::steady_clock::now() < deadline) // 等它开始监听
    {
        if (const auto response = client.Post(config.http.eventPath, event, "application/json"))
            status = response->status;
        else
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    running.store(false);
    transport.join();

    EXPECT_EQ(status, 204);
    const std::optional<InboundMessage> message = inbound.tryPop();
    ASSERT_TRUE(message.has_value());
    EXPECT_EQ(message->plain_text, "你好\xEF\xBF\xBD");
}
