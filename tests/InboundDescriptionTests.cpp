// 收到的消息怎么写给模型（#29）：有什么、哪部分没取到、私聊还是被 @，如实写
#include <gtest/gtest.h>

#include "Application/InboundDescription.h"
#include "MessageFixture.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace
{
const char *const kUnreachableImage = "file:///nonexistent/kleinbot-test.png"; // 不联网，立刻失败
const char *const kPlaceholder = "[image asset_id=img_1 source=inbound]";
const char *const kBareAt = "（对方只是@了你，没有附带任何文字）";

InboundMessage withImage(InboundMessage message, const std::string &url = kUnreachableImage)
{
    message.message_data_url = url;
    return message;
}

InboundMessage withFaces(InboundMessage message)
{
    message.face_summaries = {"[狗头]", "face:14"};
    return message;
}

// 模型这一轮看到的那句
std::string questionFor(const InboundMessage &message)
{
    PrivateMessageFixture bot;
    bot.message.handleMessage(message);
    return bot.captured.empty() ? std::string("没有请求模型") : bot.captured.back().history.back().content;
}

std::string groupLineFor(const InboundMessage &message)
{
    ObservedGroup group;
    group.service.observe(message);
    const auto records = group.store.snapshot(8823);
    return records.empty() ? std::string("没有入库") : records.back().text;
}
} // namespace

// ---------- 对话路径 ----------

TEST(InboundDescriptionTest, PrivateImageThatFailedToDownloadIsReported)
{
    EXPECT_EQ(questionFor(withImage(privateText(7, ""))),
              "（对方没有发文字，发来的是：[图片，没取到内容]）");
    EXPECT_EQ(questionFor(withImage(privateText(7, "这是什么花"))), "这是什么花 [图片，没取到内容]");
}

TEST(InboundDescriptionTest, GroupImageThatFailedToDownloadIsReported)
{
    EXPECT_EQ(questionFor(withImage(groupAt(""))),
              "（对方@了你，没有文字，附带了：[图片，没取到内容]）");
    EXPECT_EQ(questionFor(withImage(groupAt("这是什么花"))), "这是什么花 [图片，没取到内容]");
}

// 这句会写进会话历史：下一轮的请求里还在，且不带网址
TEST(InboundDescriptionTest, MissingImageStaysInHistoryWithoutTheAddress)
{
    PrivateMessageFixture bot;
    bot.message.handleMessage(withImage(privateText(7, "")));
    bot.message.handleMessage(privateText(7, "看到了吗"));

    ASSERT_EQ(bot.captured.size(), 2U);
    std::string history;
    for (const ChatMessage &message : bot.captured[1].history)
        history += message.content + "\n";
    EXPECT_NE(history.find("[图片，没取到内容]"), std::string::npos) << history;
    EXPECT_EQ(history.find("nonexistent"), std::string::npos) << history;
}

TEST(InboundDescriptionTest, FacesAloneSayWhichFaces)
{
    EXPECT_EQ(questionFor(withFaces(privateText(7, ""))),
              "（对方没有发文字，发来的是：[表情 狗头] [表情 face:14]）");
    EXPECT_EQ(questionFor(withFaces(groupAt(""))),
              "（对方@了你，没有文字，附带了：[表情 狗头] [表情 face:14]）");
}

TEST(InboundDescriptionTest, PrivateMessagesAreNeverDescribedAsMentions)
{
    InboundMessage video = privateText(7, "");
    video.attachment_labels = {"[视频]"};
    EXPECT_EQ(questionFor(video), "（对方没有发文字，发来的是：[视频]）");
    EXPECT_EQ(questionFor(privateText(7, "")), "（对方发来一条消息，里面没有能读出来的内容）");
}

// 这几种群聊请求一个字都不能变
TEST(InboundDescriptionTest, OrdinaryGroupQuestionsKeepTheirExactText)
{
    EXPECT_EQ(questionFor(groupAt("")), kBareAt);
    EXPECT_EQ(questionFor(groupAt("明天见")), "明天见");
    EXPECT_EQ(questionFor(withFaces(groupAt("明天见"))), "明天见") << "有文字时照旧不提表情";

    InboundMessage video = groupAt("");
    video.attachment_labels = {"[视频]"};
    EXPECT_EQ(questionFor(video), "（对方@了你，没有文字，附带了：[视频]）");
    video.plain_text = "看这个";
    EXPECT_EQ(questionFor(video), "看这个 [视频]");
}

TEST(InboundDescriptionTest, FetchedImageKeepsItsPlaceholderText)
{
    PrivateMessageFixture bot;
    const std::string path = bot.directory.path() + "/a.png";
    std::ofstream(path, std::ios::binary) << "\x89PNG\r\n\x1a\nxxxx";
    bot.message.handleMessage(withImage(groupAt("看这个"), "file://" + path));

    ASSERT_EQ(bot.captured.size(), 1U);
    const std::string question = bot.captured[0].history.back().content;
    EXPECT_EQ(question.rfind("看这个\n[image asset_id=", 0), 0U) << question;
    EXPECT_EQ(question.find("没取到"), std::string::npos) << question;
}

// ---------- 群缓冲 ----------

TEST(InboundDescriptionTest, GroupBufferUsesTheSameWordsForAMissingImage)
{
    EXPECT_EQ(groupLineFor(withImage(groupAt("这是什么花"))), "这是什么花 [图片，没取到内容]");
    EXPECT_EQ(groupLineFor(withImage(withFaces(groupAt("")))),
              "[表情 狗头] [表情 face:14] [图片，没取到内容]");
}

// ---------- 规则本身 ----------

TEST(InboundDescriptionTest, ImageSegmentWithoutAddressCountsAsMissing)
{
    InboundMessage message = privateText(7, "");
    message.image_url_missing = true;
    EXPECT_TRUE(carriesImage(message));
    EXPECT_EQ(describeForReply(message, ""), "（对方没有发文字，发来的是：[图片，没取到内容]）");
    EXPECT_EQ(describeForGroupBuffer(message, ""), "[图片，没取到内容]");
    EXPECT_FALSE(carriesImage(privateText(7, "")));
}

TEST(InboundDescriptionTest, MissingStickerIsNotCalledAPhoto)
{
    InboundMessage message = withImage(privateText(7, ""));
    message.image_is_sticker = true;
    EXPECT_EQ(describeForGroupBuffer(message, ""), "[表情包，没取到内容]");
}

TEST(InboundDescriptionTest, FetchedImageTextIsUnchangedOnBothPaths)
{
    InboundMessage message = withImage(withFaces(groupAt("看")));
    message.attachment_labels = {"[文件 a.txt]"};
    EXPECT_EQ(describeForReply(message, kPlaceholder), std::string("看\n") + kPlaceholder + " [文件 a.txt]");
    EXPECT_EQ(describeForGroupBuffer(message, kPlaceholder),
              std::string("看 [表情 狗头] [表情 face:14] [文件 a.txt] ") + kPlaceholder);

    message.plain_text.clear();
    EXPECT_EQ(describeForReply(message, kPlaceholder), std::string(kPlaceholder) + " [文件 a.txt]");
}

// 写进历史的说明要认得出来，别当成对方自己打的字；有文字时不算
TEST(InboundDescriptionTest, OurOwnWordingIsRecognizedLater)
{
    for (const InboundMessage &empty : {privateText(7, ""), groupAt("")})
    {
        InboundMessage voice = empty;
        voice.attachment_labels = {"[语音]"};
        EXPECT_TRUE(describesNoWords(describeForReply(empty, "")));
        EXPECT_TRUE(describesNoWords(describeForReply(voice, "")));
        voice.plain_text = "听这个（";
        EXPECT_FALSE(describesNoWords(describeForReply(voice, "")));
    }
}

TEST(InboundDescriptionTest, GroupBufferLeavesEmptyMessagesToTheCaller)
{
    EXPECT_EQ(describeForGroupBuffer(groupAt(""), ""), "");
}
