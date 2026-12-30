// 模型请求体的最后一道兜底（#23）：遇到不合法的 UTF-8 换成替换符，照常发出去
#include <gtest/gtest.h>

#include "ModelApiCaller/AnthropicStandard/AnthropicStandard.h"
#include "ModelApiCaller/OpenAIStandard/OpenAIStandard.h"
#include "../Library/httplib/httplib.h"
#include "../Library/nlohmann/json.hpp"
#include "utils/Live.h"

#include <string>
#include <thread>

namespace
{
const std::string kBrokenText = "半个字\xE4\xBD";
const std::string kRepairedText = "半个字\xEF\xBF\xBD";

// 本机假模型服务：记下收到的请求体，回一句固定的话
class FakeModelServer
{
public:
    explicit FakeModelServer(const std::string &answer)
    {
        server.Post(".*", [this, answer](const httplib::Request &request, httplib::Response &response)
                    {
                        body = request.body;
                        response.set_content(answer, "application/json");
                    });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~FakeModelServer()
    {
        server.stop();
        thread.join();
    }
    ChatModel model() const
    {
        ChatModel model;
        model.endpoint = "http://127.0.0.1:" + std::to_string(port) + "/chat";
        model.api_key = "k";
        return model;
    }

    std::string body;

private:
    httplib::Server server;
    std::thread thread;
    int port = 0;
};

ChatRequest brokenRequest()
{
    ChatRequest request;
    request.system_prompt = "你是测试";
    request.history.push_back({"user", kBrokenText});
    return request;
}

const char *const kOpenAIAnswer =
    R"({"choices":[{"message":{"role":"assistant","content":"好"},"finish_reason":"stop"}]})";
const char *const kAnthropicAnswer =
    R"({"content":[{"type":"text","text":"好"}],"stop_reason":"end_turn"})";
} // namespace

TEST(RequestBodyTest, OpenAIRequestWithBrokenTextIsStillSent)
{
    FakeModelServer server(kOpenAIAnswer);
    const Live<DockOptions> network{DockOptions{}};
    OpenAIStandard adapter(network);

    testing::internal::CaptureStdout();
    const ChatResponse response = adapter.request_chat(server.model(), "m", brokenRequest());
    const std::string output = testing::internal::GetCapturedStdout();

    EXPECT_EQ(response.content, "好");
    const nlohmann::json sent = nlohmann::json::parse(server.body);
    EXPECT_EQ(sent["messages"][1]["content"], kRepairedText);
    EXPECT_NE(output.find("user 消息 1 处"), std::string::npos) << output;
    EXPECT_EQ(output.find("半个字"), std::string::npos) << "日志不写原文：" << output;
}

TEST(RequestBodyTest, AnthropicRequestWithBrokenTextIsStillSent)
{
    FakeModelServer server(kAnthropicAnswer);
    const Live<DockOptions> network{DockOptions{}};
    AnthropicStandard adapter(network);

    EXPECT_EQ(adapter.request_chat(server.model(), "m", brokenRequest()).content, "好");
    EXPECT_NE(server.body.find(kRepairedText), std::string::npos) << server.body;
}

// 供应商的返回里混进坏字节：换掉坏的部分，整句回复不作废
TEST(RequestBodyTest, BrokenBytesInTheAnswerDoNotLoseTheReply)
{
    FakeModelServer server("{\"choices\":[{\"message\":{\"content\":\"" + kBrokenText +
                           "\"},\"finish_reason\":\"stop\"}]}");
    const Live<DockOptions> network{DockOptions{}};
    OpenAIStandard adapter(network);
    ChatRequest request;
    request.history.push_back({"user", "在吗"});

    const ChatResponse response = adapter.request_chat(server.model(), "m", request);
    EXPECT_EQ(response.code, 200);
    EXPECT_EQ(response.content, kRepairedText);
}
