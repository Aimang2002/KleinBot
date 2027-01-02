// 收到带图的消息：图存进谁的库、挂到哪条消息、请求里有什么。取不到时的各种写法在 InboundDescriptionTests

#include <gtest/gtest.h>

#include "ReplyTurnFixture.h"

namespace
{
using namespace reply_turn;

const std::string kUnreachable = "file:///nonexistent/kleinbot-test.png"; // 不联网，立刻失败
const std::string kPictureBase64 = "iVBORw0KGgp4eHh4";                    // savedPicture 的内容

// 本地的一张小图，返回它的地址
std::string savedPicture(ReplyWorld &world)
{
    const std::string path = world.directory.path() + "/a.png";
    std::ofstream(path, std::ios::binary) << "\x89PNG\r\n\x1a\nxxxx";
    return "file://" + path;
}

InboundMessage withImage(InboundMessage message, const std::string &url)
{
    message.message_data_url = url;
    return message;
}

// 换成看得懂图的主模型：图直接附在请求里
void letTheModelSee(ReplyWorld &world)
{
    std::ofstream(world.parts.directory.path() + "/models.json")
        << R"({"Models":[{"ModelName":["test-model"],"api_key":"k","Capabilities":{"vision":true},)"
           R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
    ASSERT_TRUE(world.parts.registry.reload());
}

// 个人库里的每一张：谁的|挂在哪一行会话上
Lines personalImages(ReplyWorld &world)
{
    return runSql(world.parts.directory.path() + "/assets.db",
                  "SELECT user_id, source_message_id FROM image_assets ORDER BY rowid;");
}

// 群库里的每一张：哪个群|哪条群消息
Lines groupImages(ReplyWorld &world)
{
    return runSql(world.dbPath(), "SELECT user_id, source_message_id FROM group_image_assets ORDER BY rowid;");
}

void expectPictureAttached(const ChatRequest &request)
{
    ASSERT_EQ(request.history.back().images.size(), 1U);
    EXPECT_EQ(*request.history.back().images[0].base64_data, kPictureBase64);
    EXPECT_EQ(request.history.back().images[0].mime_type, "image/png");
}
} // namespace

TEST(ReplyImageTest, PrivateImageIsKeptForTheSenderAndHungOnTheMessage)
{
    ReplyWorld world;
    letTheModelSee(world);
    world.parts.store.append(kOtherPerson, "user", "别人的一行", world.now); // 让行号不碰巧等于 1

    world.message.handleMessage(withImage(privateText(kAsker, "看看这张"), savedPicture(world)));

    const std::vector<TimestampedMessage> history = world.parts.store.loadAll(kAsker);
    ASSERT_EQ(history.size(), 2U);
    const std::string assetId = world.parts.assets.findLatest(kAsker, "inbound")->asset_id;
    EXPECT_EQ(history[0].content, "看看这张\n[image asset_id=" + assetId + " source=inbound]");
    const Lines row = runSql(world.dbPath(), "SELECT id FROM conversations WHERE user_id=7 AND role='user';");
    EXPECT_EQ(personalImages(world), Lines{"7|" + row.at(0)});
    EXPECT_EQ(groupImages(world), Lines{});
    expectPictureAttached(world.request());
}

TEST(ReplyImageTest, GroupImageGoesToTheGroupOnly)
{
    for (const Mode mode : {Mode::Together, Mode::Split})
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(withMode(mode));
        letTheModelSee(world);

        world.message.handleMessage(withImage(world.at("看看这张"), savedPicture(world)));

        EXPECT_EQ(groupImages(world), Lines{"8823|1"});
        EXPECT_EQ(personalImages(world), Lines{});
        const std::string assetId = world.groupImages.findLatest(kGroup)->asset_id;
        EXPECT_EQ(world.lastWords().rfind("看看这张\n[image asset_id=" + assetId + " source=inbound]", 0), 0U)
            << world.lastWords();
        expectPictureAttached(world.request());
    }
}

// 观察那一步已经存过：地址再也打不开也没关系
TEST(ReplyImageTest, GroupImageAlreadyKeptIsNotDownloadedAgain)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(withMode(mode));
        letTheModelSee(world);
        ASSERT_TRUE(world.groupImages.saveBase64(kGroup, kPictureBase64, "inbound", "", 1));

        world.receive(withImage(world.at("看看这张"), kUnreachable));

        EXPECT_EQ(groupImages(world), Lines{"8823|1"});
        expectPictureAttached(world.request());
    }
}

// 现状如此：复用只认数字编号。消息编号是字符串时，观察存一次、回复再存一次，群缓冲和提问里是两个图片编号
TEST(ReplyImageTest, GroupImageWithATextMessageIdIsKeptTwice)
{
    ReplyWorld world;
    world.group.service.setSharedAssets(&world.groupImages);
    InboundMessage asked = withImage(world.at("看看这张"), savedPicture(world));
    asked.message_id = 0;
    asked.message_id_raw = "m-1";

    world.receive(asked);

    EXPECT_EQ(groupImages(world), (Lines{"8823|0", "8823|0"}));
}

// 没接群库：退回存进发送者的个人库。拆分打开时这一轮不进会话，没有行可挂
TEST(ReplyImageTest, WithoutAGroupLibraryTheSenderKeepsIt)
{
    for (const Mode mode : {Mode::Together, Mode::Split})
    {
        SCOPED_TRACE(nameOf(mode));
        Wiring wiring = withMode(mode);
        wiring.groupLibrary = false;
        ReplyWorld world(wiring);

        world.message.handleMessage(withImage(world.at("看看这张"), savedPicture(world)));

        EXPECT_EQ(personalImages(world), Lines{mode == Mode::Together ? "7|1" : "7|0"});
        EXPECT_EQ(groupImages(world), Lines{});
    }
}

TEST(ReplyImageTest, ImageThatCannotBeFetchedIsDescribedAndNothingIsKept)
{
    for (const bool inGroup : {false, true})
    {
        SCOPED_TRACE(inGroup ? "群里" : "私聊");
        ReplyWorld world;
        letTheModelSee(world);
        const InboundMessage asked = inGroup ? world.at("看看这张") : privateText(kAsker, "看看这张");

        world.message.handleMessage(withImage(asked, kUnreachable));

        EXPECT_EQ(world.lastWords(), "看看这张 [图片，没取到内容]");
        EXPECT_TRUE(world.request().history.back().images.empty());
        EXPECT_EQ(world.parts.store.loadAll(kAsker).at(0).content, "看看这张 [图片，没取到内容]");
        EXPECT_EQ(personalImages(world), Lines{});
        EXPECT_EQ(groupImages(world), Lines{});
    }
}

// 图没附上、附上了、附上又被退回，当轮各说一句，只跟在那句话后面，一个字都不能变
TEST(ReplyImageTest, TheModelIsToldWhetherItCanSeeThePicture)
{
    const std::string attached = "\n[系统注] 如果当前请求直接附带用户刚发送的图片，你可以查看它并直接回答，"
                                 "不需要为了查看这张当前图片调用 inspect_image。";
    const std::string notAttached =
        "\n[系统注] 当前用户消息中的图片没有直接提供给你；涉及其内容时必须调用 inspect_image。";
    const std::string takenBack =
        "\n[系统注] 更正：上方提到的当前图片未能直接附上，涉及其内容时必须调用 inspect_image。";
    enum class Model { CannotSee, Sees, RefusesThePicture };
    for (const Model model : {Model::CannotSee, Model::Sees, Model::RefusesThePicture})
    {
        SCOPED_TRACE(static_cast<int>(model));
        ReplyWorld world;
        if (model != Model::CannotSee)
            letTheModelSee(world);
        if (model == Model::RefusesThePicture)
            world.chat = [](const ChatRequest &request)
            {
                ChatResponse response = answer("好");
                response.multimodal_unsupported = !request.history.back().images.empty();
                return response;
            };

        world.message.handleMessage(withImage(privateText(kAsker, "看看这张"), savedPicture(world)));

        const std::string words = world.parts.store.loadAll(kAsker).at(0).content;
        EXPECT_EQ(world.lastWords(), words + (model == Model::CannotSee ? notAttached : attached));
        ASSERT_EQ(world.seen.chats.size(), model == Model::RefusesThePicture ? 2U : 1U);
        if (model == Model::RefusesThePicture)
        {
            EXPECT_EQ(world.seen.chats[1].history.back().content, words + attached + takenBack);
            EXPECT_TRUE(world.seen.chats[1].history.back().images.empty());
        }
    }
}

// 没有图就一句都不说
TEST(ReplyImageTest, WithoutAPictureNothingIsSaidAboutIt)
{
    ReplyWorld world;
    world.message.handleMessage(privateText(kAsker, "在吗"));
    EXPECT_EQ(world.lastWords(), "在吗");
}
