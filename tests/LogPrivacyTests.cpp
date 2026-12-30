// 日志与标准输出里没有原文（#46）：截获输出，只该看到号码、编号、字数。
// 话题会话那几条在 EngagementTests 的 EngagementLogTest 里（夹具在那边）
#include <gtest/gtest.h>

#include "Affect/BehaviorPlan.h"
#include "Affect/KnowledgeGuard.h"
#include "ConversationScopeFixture.h"
#include "Library/nlohmann/json.hpp"
#include "Log/LogText.h"
#include "MessageFixture.h"

#include <functional>
#include <stdexcept>
#include <string>

namespace
{
std::string outputOf(const std::function<void()> &action)
{
    testing::internal::CaptureStdout();
    testing::internal::CaptureStderr();
    action();
    const std::string output = testing::internal::GetCapturedStdout();
    return output + testing::internal::GetCapturedStderr();
}

bool has(const std::string &output, const std::string &part)
{
    return output.find(part) != std::string::npos;
}

std::string reasonOfParsing(const std::string &input)
{
    try
    {
        const nlohmann::json document = nlohmann::json::parse(input);
    }
    catch (const std::exception &error)
    {
        return log_text::reasonOf(error);
    }
    return "没有抛异常";
}
} // namespace

TEST(LogPrivacyTest, CharCountCountsCharactersNotBytes)
{
    EXPECT_EQ(log_text::charCount(""), "0 字");
    EXPECT_EQ(log_text::charCount("薄荷 ok\n"), "6 字");
}

TEST(LogPrivacyTest, JsonErrorsKeepThePositionButNotTheInput)
{
    const std::string reason = reasonOfParsing("{\"say\":\n\"薄荷\n\"}");
    EXPECT_FALSE(has(reason, "薄荷")) << reason;
    EXPECT_TRUE(has(reason, "line 3")) << reason;
    EXPECT_TRUE(has(reason, "invalid string")) << reason;

    const std::string overflow = reasonOfParsing("[12345e9999]");
    EXPECT_FALSE(has(overflow, "12345")) << overflow;
    EXPECT_TRUE(has(overflow, "number overflow")) << overflow;

    EXPECT_EQ(log_text::reasonOf(std::runtime_error("连接被拒绝")), "连接被拒绝");
}

TEST(LogPrivacyTest, PrivateMessageAndReplyLeaveOnlyNumbersAndLengths)
{
    PrivateMessageFixture fixture;
    fixture.script = {"多晒太阳"};
    InboundMessage message = privateText(4321, "阳台的薄荷");
    message.message_id = 99;
    const std::string output = outputOf([&] { fixture.message.handleMessage(message); });

    ASSERT_EQ(fixture.sender.texts, std::vector<std::string>{"多晒太阳"});
    EXPECT_FALSE(has(output, "薄荷")) << output;
    EXPECT_FALSE(has(output, "太阳")) << output;
    EXPECT_TRUE(has(output, "入站消息：私聊，用户 4321，消息 99，5 字")) << output;
    EXPECT_TRUE(has(output, "模型回复：用户 4321，4 字")) << output;
}

TEST(LogPrivacyTest, GroupMessageNamesTheGroupAndTheSender)
{
    PrivateMessageFixture fixture;
    fixture.script = {"多晒太阳"};
    const std::string output = outputOf([&] { fixture.message.handleMessage(groupAt("阳台的薄荷")); });

    ASSERT_EQ(fixture.sender.texts.size(), 1u);
    EXPECT_FALSE(has(output, "薄荷")) << output;
    EXPECT_FALSE(has(output, "太阳")) << output;
    EXPECT_TRUE(has(output, "入站消息：群 8823，用户 7，消息 1，5 字")) << output;
}

TEST(LogPrivacyTest, ReplyNamesTheConversationWhenItIsKnown)
{
    PrivateMessageFixture fixture;
    ConversationScope scope = scopeOf(4321);
    scope.id = "test:dm:4321";
    const std::string output = outputOf([&] { fixture.chat.reply(scope, "阳台的薄荷"); });
    EXPECT_TRUE(has(output, "模型回复：用户 4321，会话 test:dm:4321，3 字")) << output;
}

// 没收说话方式时，原因里引着群里的原话：她和部署者看得到，日志里没有
TEST(LogPrivacyTest, RejectedStyleMarkerIsNotLogged)
{
    std::string reason;
    ASSERT_FALSE(affect::KnowledgeGuard::markersHeard({"薄荷"}, std::vector<affect::KnowledgeUtterance>{}, reason));
    ASSERT_TRUE(has(reason, "薄荷"));
    const std::string logged = affect::KnowledgeGuard::reasonForLog(reason);
    EXPECT_FALSE(has(logged, "薄荷")) << logged;
    EXPECT_TRUE(has(logged, "不算群里的说话方式")) << logged;
    EXPECT_EQ(affect::KnowledgeGuard::reasonForLog("正文不能为空"), "正文不能为空");
}

TEST(LogPrivacyTest, PlanErrorsDropTheValueTheModelWrote)
{
    std::string error;
    const nlohmann::json plan = {{"schema_version", 2}, {"action", "薄荷"}};
    ASSERT_FALSE(affect::BehaviorPlan::fromJson(plan, error).has_value());
    ASSERT_TRUE(has(error, "薄荷")) << error;
    EXPECT_EQ(affect::BehaviorPlan::errorForLog(error), "未知 behavior plan action");
    EXPECT_EQ(affect::BehaviorPlan::errorForLog("speech_act 不能为空"), "speech_act 不能为空");
}
