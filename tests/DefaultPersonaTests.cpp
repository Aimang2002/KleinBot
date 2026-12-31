// 默认人格：每次现读、只告警一次，以及改了之后谁跟着变、谁不变
#include <gtest/gtest.h>

#include "MessageFixture.h"
#include "UserSession/DefaultPersona.h"

#include <filesystem>
#include <fstream>
#include <functional>
#include <string>

namespace
{
constexpr std::uint64_t kUser = 4321;

void write(const std::string &path, const std::string &text)
{
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

std::string outputOf(const std::function<void()> &action)
{
    testing::internal::CaptureStdout();
    testing::internal::CaptureStderr();
    action();
    const std::string output = testing::internal::GetCapturedStdout();
    return output + testing::internal::GetCapturedStderr();
}

int countOf(const std::string &text, const std::string &part)
{
    int count = 0;
    for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size()))
        ++count;
    return count;
}

// 一个人格文件，加上用它的会话服务
struct PersonaWorld
{
    std::string writeRegistry()
    {
        const std::string path = directory.path() + "/models.json";
        std::ofstream(path) << R"({"Models":[{"ModelName":["test-model"],"api_key":"k",)"
                               R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
        return path;
    }
    static ChatOptions chatOptions()
    {
        ChatOptions options;
        options.defaultModel = "test-model";
        return options;
    }
    ChatRequest request(std::uint64_t user = kUser)
    {
        return session.buildChatRequest(user, true, false).value().request;
    }

    CoalesceTemporaryDirectory directory;
    const std::string soulPath = directory.path() + "/soul.md";
    ConversationStore store{directory.path() + "/conversation.db"};
    Live<BotIdentity> bot{BotIdentity{}};
    Live<ChatOptions> chat{chatOptions()};
    DefaultPersona persona{soulPath, bot};
    ModelRegistry registry{writeRegistry()};
    UserSessionService session{registry, store, bot, chat, persona};
};
} // namespace

TEST(DefaultPersonaTest, PeopleAlreadyTalkingGetTheNewOneAndKeepTheirHistory)
{
    PersonaWorld world;
    write(world.soulPath, "旧人格");
    world.session.appendMessage(kUser, "user", "在吗");
    world.session.appendMessage(kUser, "assistant", "在");
    EXPECT_EQ(world.request().system_prompt, "旧人格");

    ASSERT_EQ(world.persona.save("新人格").status, DefaultPersona::SaveStatus::Saved);
    const ChatRequest next = world.request();
    EXPECT_EQ(next.system_prompt, "新人格");
    ASSERT_EQ(next.history.size(), 2u);
    EXPECT_EQ(next.history[0].content, "在吗");
}

TEST(DefaultPersonaTest, PeopleWithTheirOwnPersonaAreUntouchedUntilTheyRestoreIt)
{
    PersonaWorld world;
    write(world.soulPath, "旧人格");
    world.session.setPersonality(kUser, "说话像船长");
    world.session.appendMessage(kUser, "user", "在吗");
    world.persona.save("新人格");
    EXPECT_EQ(world.request().system_prompt, "说话像船长");
    world.session.resetContext(kUser);
    EXPECT_EQ(world.request().system_prompt, "说话像船长");

    world.session.appendMessage(kUser, "user", "还在吗");
    world.session.resetPersonality(kUser);
    EXPECT_EQ(world.request().system_prompt, "新人格");
    EXPECT_TRUE(world.request().history.empty()) << "还原人格同时开始新话题";
    write(world.soulPath, "更新的人格");
    EXPECT_EQ(world.request().system_prompt, "更新的人格") << "还原之后一直跟随默认";
}

TEST(DefaultPersonaTest, FallsBackWhenMissingOrEmptyAndRepairsBrokenBytes)
{
    PersonaWorld world;
    EXPECT_TRUE(world.persona.read().builtIn);
    EXPECT_EQ(world.persona.read().text, "你是Klein，部署者的AI助手。");
    BotIdentity renamed;
    renamed.name = "小满";
    world.bot.set(renamed);
    write(world.soulPath, " \n ");
    EXPECT_TRUE(world.persona.read().builtIn);
    EXPECT_EQ(world.persona.read().text, "你是小满，部署者的AI助手。");
    write(world.soulPath, " 人格\xC4\xFF正文\n");
    EXPECT_FALSE(world.persona.read().builtIn);
    EXPECT_EQ(world.persona.read().text, "人格\xEF\xBF\xBD\xEF\xBF\xBD正文");
}

// 每次请求都读：同一个问题只说一次，好了又坏要再说
TEST(DefaultPersonaTest, EachProblemIsWarnedAboutOnceUntilItIsFixed)
{
    PersonaWorld world;
    const auto readTwice = [&world] { world.persona.read(); world.persona.read(); };
    const struct
    {
        const char *warning;
        std::function<void()> breakIt;
    } problems[] = {
        {"默认人格文件缺失", [&world] { std::filesystem::remove(world.soulPath); }},
        {"默认人格文件为空", [&world] { write(world.soulPath, "\n"); }},
        {"默认人格文件不是 UTF-8", [&world] { write(world.soulPath, "薄荷\xC4\xFF"); }},
    };
    for (const auto &problem : problems)
    {
        problem.breakIt();
        const std::string first = outputOf(readTwice);
        EXPECT_EQ(countOf(first, problem.warning), 1) << first;
        EXPECT_EQ(countOf(first, "薄荷"), 0) << first;

        write(world.soulPath, "好了");
        EXPECT_EQ(countOf(outputOf(readTwice), "默认人格"), 0);
        problem.breakIt();
        const std::string again = outputOf(readTwice);
        EXPECT_EQ(countOf(again, problem.warning), 1) << again;
        write(world.soulPath, "好了");
        readTwice();
    }
}

TEST(DefaultPersonaTest, SaveChecksTheEncodingItself)
{
    PersonaWorld world;
    write(world.soulPath, "原来的");
    const DefaultPersona::SaveResult result = world.persona.save("人格\xC4\xFF");
    EXPECT_EQ(result.status, DefaultPersona::SaveStatus::Rejected);
    EXPECT_NE(result.message.find("UTF-8"), std::string::npos);
    EXPECT_EQ(world.persona.read().text, "原来的");
}
