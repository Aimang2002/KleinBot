// 生图只有一份动作（#30）：#生成图片 命令与 generate_image 工具共用，结果都入库；
// 生图、看图失败时，聊天里只有固定说法，供应商原文只进日志（#61）
#include <gtest/gtest.h>

#include "Action/ImageGeneration.h"
#include "Command/GeneratePictureCommand.h"
#include "MessageFixture.h"
#include "Tool/GenerateImageTool.h"
#include "Tool/InspectImageTool.h"

#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace
{
constexpr std::uint64_t kUser = 7;
constexpr std::uint64_t kGroup = 8823;

// 供应商原文：虚构的账户名与密钥
const char *const kProviderMessage = "Account test-org is overdue, key sk-test0123456789abcdef";

class FixedImagePort final : public LLMPort
{
public:
    FixedImagePort(ImageResponse image, VisionResponse vision) : image(std::move(image)), vision(std::move(vision)) {}
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &) override { return {}; }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return vision;
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override
    {
        return image;
    }

private:
    ImageResponse image;
    VisionResponse vision;
};

ModelEndpointOptions fakeEndpoint()
{
    return {"some-model", "https://example.test/images", "k", "Fake"};
}

struct Drawing
{
    explicit Drawing(ImageResponse image, VisionResponse vision = {}, ModelEndpointOptions endpoint = fakeEndpoint())
        : images(dock, personal, fixedEndpoint(endpoint), &shared), inspect(dock, personal, endpoint, &shared)
    {
        dock.registerStandard("Fake", std::make_unique<FixedImagePort>(std::move(image), std::move(vision)));
    }

    OutboundMessage command(const std::string &messageType, const std::string &text = "#生成图片:一只猫")
    {
        InboundMessage message;
        message.plain_text = text;
        return drawCommand.execute({kUser, kGroup, messageType, message}).payload;
    }
    ToolResult callTool(std::uint64_t sharedScope) { return tool.execute(R"({"prompt":"一只猫"})", ToolContext{kUser, 0, "", sharedScope}); }

    CoalesceTemporaryDirectory directory;
    ImageAssetStore personal{directory.path() + "/assets.db", directory.path() + "/personal"};
    ImageAssetStore shared{directory.path() + "/assets.db", directory.path() + "/shared", "group_image_assets", "gimg_"};
    Live<DockOptions> network{DockOptions{}};
    Dock dock{network};
    ImageGeneration images;
    GeneratePictureCommand drawCommand{images};
    GenerateImageTool tool{images};
    InspectImageTool inspect;
};

ImageResponse imageWith(const std::string &base64, const std::string &url = {})
{
    ImageResponse response;
    response.code = 200;
    response.image_base64 = base64;
    response.image_url = url;
    return response;
}

ImageResponse failedImage(int code, const std::string &message = {})
{
    ImageResponse response;
    response.code = code;
    response.error_message = message;
    return response;
}

VisionResponse visionWith(int code, const std::string &content, const std::string &message = {})
{
    VisionResponse response;
    response.code = code;
    response.content = content;
    response.error_message = message;
    return response;
}

std::string textOf(const OutboundMessage &message)
{
    const auto *text = std::get_if<TextMessage>(&message);
    return text != nullptr ? text->content : "（不是文字）";
}

std::string imagePathOf(const OutboundMessage &message)
{
    const auto *image = std::get_if<ImageMessage>(&message);
    return image != nullptr && image->source == ImageMessage::Source::LocalPath ? image->data : "（不是本地图片）";
}

std::string outputOf(const std::function<void()> &action)
{
    testing::internal::CaptureStdout();
    testing::internal::CaptureStderr();
    action();
    const std::string output = testing::internal::GetCapturedStdout();
    return output + testing::internal::GetCapturedStderr();
}

bool has(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}
} // namespace

// 命令生成的图入库，规则与工具相同：私聊进个人库，群里进共享库
TEST(ImageGenerationTest, CommandAndToolSaveTheImageInTheSameLibrary)
{
    for (const bool isGroup : {false, true})
    {
        SCOPED_TRACE(isGroup ? "群里" : "私聊");
        Drawing drawing(imageWith("aGk="));
        ImageAssetStore &expected = isGroup ? drawing.shared : drawing.personal;
        ImageAssetStore &other = isGroup ? drawing.personal : drawing.shared;
        const std::uint64_t owner = isGroup ? kGroup : kUser;

        const std::string sentByCommand = imagePathOf(drawing.command(isGroup ? "group" : "private"));
        auto saved = expected.list(owner, "generated", 10);
        ASSERT_EQ(saved.size(), 1U);
        EXPECT_EQ(sentByCommand, saved[0].local_path);
        EXPECT_EQ(saved[0].prompt, "一只猫");

        const ToolResult result = drawing.callTool(isGroup ? kGroup : 0);
        EXPECT_TRUE(result.terminal);
        ASSERT_EQ(result.outbound_messages.size(), 1U);
        saved = expected.list(owner, "generated", 10);
        ASSERT_EQ(saved.size(), 2U);
        EXPECT_TRUE(has(result.context_content, "source=generated")) << result.context_content;
        for (const std::uint64_t someone : {kUser, kGroup})
            EXPECT_TRUE(other.list(someone, "generated", 10).empty());
    }
}

// 接口只回图片地址：下载后再发，不发空图
TEST(ImageGenerationTest, CommandDownloadsTheImageWhenOnlyAnUrlComesBack)
{
    CoalesceTemporaryDirectory source;
    const std::string path = source.path() + "/picture";
    std::ofstream(path) << "hi";
    Drawing drawing(imageWith("", "file://" + path));

    const std::string sent = imagePathOf(drawing.command("private"));
    const auto saved = drawing.personal.list(kUser, "generated", 10);
    ASSERT_EQ(saved.size(), 1U);
    EXPECT_EQ(sent, saved[0].local_path);
    EXPECT_EQ(drawing.personal.readBase64(saved[0]), "aGk=");
}

// 失败时命令给用户一句原因，工具给模型同一个原因；都不带供应商原文，原文抹掉密钥后只进日志
TEST(ImageGenerationTest, FailuresAreFixedSentencesForUserAndModel)
{
    const std::vector<std::pair<ImageResponse, std::string>> cases{
        {failedImage(402, kProviderMessage), "图片生成失败：服务没配好或账户不可用，需要管理员处理。"},
        {failedImage(400, kProviderMessage), "图片生成失败：请求被拒绝，可能是内容或参数不被接受。"},
        {failedImage(503, kProviderMessage), "图片生成失败：服务暂时出错。"},
        {failedImage(504), "图片生成失败：服务响应超时。"},
        {failedImage(-1, kProviderMessage), "图片生成失败：当前配置的接口不支持这项功能。"},
        {failedImage(200, kProviderMessage), "图片生成失败：服务没有给出结果。"},
        {imageWith("", "file:///no/such/picture"), "图片已生成，但保存失败。"},
    };
    for (const auto &[response, expected] : cases)
    {
        SCOPED_TRACE(expected);
        Drawing drawing(response);
        std::string toUser;
        ToolResult toModel;
        const std::string log = outputOf([&]
                                         {
                                             toUser = textOf(drawing.command("private"));
                                             toModel = drawing.callTool(0);
                                         });
        EXPECT_EQ(toUser, expected);
        EXPECT_EQ(toModel.model_content, "错误：" + expected);
        EXPECT_FALSE(toModel.terminal);
        EXPECT_TRUE(toModel.outbound_messages.empty());
        EXPECT_FALSE(has(log, "sk-test")) << log;
        if (!response.error_message.empty())
        {
            EXPECT_TRUE(has(log, "Account test-org is overdue")) << log;
        }
    }
}

TEST(ImageGenerationTest, CommandSaysWhenDrawingIsNotConfiguredOrStopping)
{
    Drawing unconfigured(imageWith("aGk="), {}, ModelEndpointOptions{});
    EXPECT_EQ(textOf(unconfigured.command("private")), "生图功能还没有配置好，请联系管理员。");
    EXPECT_TRUE(has(unconfigured.callTool(0).model_content, "models.drawing"));

    ImageResponse cancelled;
    cancelled.cancelled = true;
    Drawing stopping(cancelled);
    EXPECT_EQ(textOf(stopping.command("private")), "正在停止运行，这张图没有生成。");
    EXPECT_TRUE(stopping.callTool(0).cancelled);

    Drawing noPrompt(imageWith("aGk="));
    EXPECT_EQ(textOf(noPrompt.command("private", "#生成图片")), "提示词为空！");
}

TEST(InspectImageFailureTest, ModelSeesAFixedReasonAndTheLogKeepsTheOriginal)
{
    VisionResponse refused = visionWith(200, "");
    refused.refusal = "I cannot help";
    const std::vector<std::pair<VisionResponse, std::string>> cases{
        {visionWith(401, "", kProviderMessage), "错误：看图失败：服务没配好或账户不可用，需要管理员处理。"},
        {visionWith(504, ""), "错误：看图失败：服务响应超时。"},
        {visionWith(429, "", kProviderMessage), "错误：看图失败：服务正忙，请求太多。"},
        {visionWith(200, "", kProviderMessage), "错误：看图失败：服务没有给出结果。"},
        {refused, "错误：看图失败：模型拒绝了这次请求。"},
    };
    for (const auto &[response, expected] : cases)
    {
        SCOPED_TRACE(expected);
        Drawing drawing({}, response);
        ASSERT_TRUE(drawing.personal.saveBase64(kUser, "aGk=", "inbound", "", 0).has_value());
        ToolResult result;
        const std::string log =
            outputOf([&] { result = drawing.inspect.execute(R"({"question":"图里有什么"})", ToolContext{kUser}); });
        EXPECT_EQ(result.model_content, expected);
        EXPECT_TRUE(result.failed);
        EXPECT_FALSE(has(log, "sk-test")) << log;
        if (!response.error_message.empty())
        {
            EXPECT_TRUE(has(log, "Account test-org is overdue")) << log;
        }
    }

    Drawing working({}, visionWith(200, "一只猫"));
    ASSERT_TRUE(working.personal.saveBase64(kUser, "aGk=", "inbound", "", 0).has_value());
    const ToolResult seen = working.inspect.execute(R"({"question":"图里有什么"})", ToolContext{kUser});
    EXPECT_EQ(seen.model_content, "图片视觉分析结果：\n一只猫");
    EXPECT_FALSE(seen.failed);
}
