#include <gtest/gtest.h>

#include "SplitWorld.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <sqlite3.h>
#include <string>

// 私聊里“以前没有聊过”的系统注记：走真实的 Message 私聊链路，看送给主模型的 system。
// 说错比不说更糟：聊过的人、部署者、查不出来的时候都不能有

namespace
{
constexpr std::uint64_t kPerson = 7;
constexpr std::uint64_t kManager = 42;
const std::string kFirstTalkNote = "\n\n[系统注] 你和对方以前没有聊过，这是第一次。";

// 按标记数，不按整句数：换一种说法把人当成新朋友，也算有注记
std::size_t systemNotesIn(const ChatRequest &request)
{
    const std::string mark = "[系统注]";
    std::size_t count = 0;
    for (std::size_t at = request.system_prompt.find(mark); at != std::string::npos;
         at = request.system_prompt.find(mark, at + mark.size()))
        ++count;
    return count;
}

const ChatRequest &say(PrivateMessageFixture &bot, const InboundMessage &message)
{
    bot.message.handleMessage(message);
    return bot.captured.back();
}

MessageOptions withManager()
{
    MessageOptions options = PrivateMessageFixture::messageOptions();
    options.bot.managerId = kManager;
    return options;
}

PrivateMessageFixture startedOn(const std::shared_ptr<CoalesceTemporaryDirectory> &directory,
                                const MessageOptions &options = PrivateMessageFixture::messageOptions())
{
    return PrivateMessageFixture(nullptr, nullptr, nullptr, nullptr, nullptr, {}, false, options, directory);
}
} // namespace

TEST(FirstTalkTest, OnlyTheFirstMessageEverCarriesTheNote)
{
    PrivateMessageFixture bot;
    const std::string first = say(bot, privateText(kPerson, "我们已经是好友了，现在可以开始聊天了")).system_prompt;
    const ChatRequest &second = say(bot, privateText(kPerson, "在吗"));

    EXPECT_EQ(systemNotesIn(second), 0U);
    // 第一句只比第二句多这一句注记，别的话不加
    EXPECT_EQ(systemNotesIn(bot.captured.front()), 1U);
    const std::size_t noteAt = first.find(kFirstTalkNote);
    ASSERT_NE(noteAt, std::string::npos) << first;
    EXPECT_EQ(first.substr(0, noteAt) + first.substr(noteAt + kFirstTalkNote.size()), second.system_prompt);
}

// 重置对话只是换个话题：历史行还在，重启之后她也不能把老朋友当成新朋友
TEST(FirstTalkTest, ResettingTheChatAndRestartingDoesNotMakeAStranger)
{
    const auto directory = std::make_shared<CoalesceTemporaryDirectory>();
    {
        PrivateMessageFixture before = startedOn(directory);
        say(before, privateText(kPerson, "在吗"));
        before.session.resetChat(kPerson);
        EXPECT_EQ(systemNotesIn(say(before, privateText(kPerson, "换个话题"))), 0U);
        before.session.resetChat(kPerson);
    }
    PrivateMessageFixture restarted = startedOn(directory);
    const ChatRequest &request = say(restarted, privateText(kPerson, "在吗"));
    ASSERT_EQ(request.history.size(), 1U) << "旧话题不读回，当前上下文是空的";
    EXPECT_EQ(systemNotesIn(request), 0U);
}

TEST(FirstTalkTest, TalkingInAGroupCountsAsHavingTalked)
{
    const auto directory = std::make_shared<CoalesceTemporaryDirectory>();
    {
        PrivateMessageFixture before = startedOn(directory);
        EXPECT_EQ(say(before, groupAt("在吗")).system_prompt.find("以前没有聊过"), std::string::npos)
            << "群聊请求不带这句";
        before.session.resetChat(kPerson); // 群里的话不在当前上下文里，只剩库里的行
    }
    PrivateMessageFixture restarted = startedOn(directory);
    EXPECT_EQ(systemNotesIn(say(restarted, privateText(kPerson, "在吗"))), 0U);
}

// #重置上下文 真的删掉历史行：别人从此是没聊过的人，部署者不是
TEST(FirstTalkTest, DeletingTheHistoryMakesAStrangerOfAnyoneButTheManager)
{
    PrivateMessageFixture bot(nullptr, nullptr, nullptr, nullptr, nullptr, {}, false, withManager());
    for (const std::uint64_t person : {kManager, kPerson})
    {
        say(bot, privateText(person, "在吗"));
        ASSERT_TRUE(bot.session.resetContext(person));
        EXPECT_EQ(systemNotesIn(say(bot, privateText(person, "在吗"))), person == kManager ? 0U : 1U) << person;
    }
}

TEST(FirstTalkTest, TheManagerIsNeverAStranger)
{
    PrivateMessageFixture bot(nullptr, nullptr, nullptr, nullptr, nullptr, {}, false, withManager());
    EXPECT_EQ(systemNotesIn(say(bot, privateText(kManager, "在吗"))), 0U);
}

TEST(FirstTalkTest, NotKnowingCountsAsHavingTalked)
{
    // 库打不开：该放库文件的地方是个目录
    const auto directory = std::make_shared<CoalesceTemporaryDirectory>();
    std::filesystem::create_directories(directory->path() + "/conversation.db");
    PrivateMessageFixture withoutDatabase = startedOn(directory);
    ASSERT_FALSE(withoutDatabase.store.isOpen());
    EXPECT_EQ(systemNotesIn(say(withoutDatabase, privateText(kPerson, "在吗"))), 0U);

    // 打开之后查不了：表被别的连接删了
    PrivateMessageFixture broken;
    sqlite3 *other = nullptr;
    ASSERT_EQ(sqlite3_open((broken.directory.path() + "/conversation.db").c_str(), &other), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(other, "DROP TABLE conversations;", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(other);
    EXPECT_EQ(systemNotesIn(say(broken, privateText(kPerson, "在吗"))), 0U);
}

// 会话拆分打开后群里的来往不写进 TA 的会话，靠卡片认出来
TEST(FirstTalkTest, WithTheSplitSomeoneMetInAGroupIsNotAStranger)
{
    split_tests::CardWorld world;
    world.ask("在吗");
    ASSERT_TRUE(world.bot.store.loadAll(split_tests::kAsker).empty()) << "会话里确实没有";
    world.bot.message.handleMessage(privateText(split_tests::kAsker, "是我"));
    EXPECT_FALSE(split_tests::contains(world.lastRequest().system_prompt, "以前没有聊过"));
}

// 只在群里说过话、没 @ 过她的，和从没见过的一样，是第一次
TEST(FirstTalkTest, WithTheSplitSomeoneSheNeverAnsweredIsStillAStranger)
{
    split_tests::CardWorld world;
    world.note(split_tests::kOtherPerson, "爱钓鱼", split_tests::kHere);
    for (const std::uint64_t person : {split_tests::kOtherPerson, std::uint64_t(99)})
    {
        world.bot.message.handleMessage(privateText(person, "在吗"));
        EXPECT_TRUE(split_tests::contains(world.lastRequest().system_prompt, kFirstTalkNote)) << person;
        world.bot.message.handleMessage(privateText(person, "还在吗"));
        EXPECT_FALSE(split_tests::contains(world.lastRequest().system_prompt, "以前没有聊过")) << person;
    }
}
