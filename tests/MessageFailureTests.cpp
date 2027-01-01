#include <gtest/gtest.h>

#include "MessageFixture.h"

#include "Affect/DecisionPolicy.h"
#include "Affect/DecisionRecorder.h"
#include "Affect/DecisionStore.h"
#include <sqlite3.h>

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// 处理一条消息时抛异常（Issue #22）：什么都没发出去就回一句固定的出错提示，发过东西或她选择不回应就不补；
// 提示不带异常原文、不算她说的话；任何异常都不穿出 handleMessage

namespace
{
using Texts = std::vector<std::string>;

const std::string kErrorSentence = "系统提示：模型服务暂时不可用，请稍后再试。";
const char *const kReason = "内部原因：第三张表写坏了";

// 每次请求做什么由用例定：可以抛异常
class CallbackChatPort final : public LLMPort
{
public:
    using Answer = std::function<ChatResponse()>;
    explicit CallbackChatPort(Answer answer) : answer(std::move(answer)) {}
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &) override
    {
        return answer();
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    const Answer answer;
};

void answerWith(PrivateMessageFixture &fixture, CallbackChatPort::Answer answer)
{
    fixture.dock.registerStandard("Fake", std::make_unique<CallbackChatPort>(std::move(answer)));
}

ChatResponse spoken(const std::string &text)
{
    ChatResponse response;
    response.code = 200;
    response.content = text;
    response.finish_reason = "stop";
    return response;
}

ChatResponse throwsStandard() { throw std::runtime_error(kReason); }
ChatResponse throwsOther() { throw 42; }

class ThrowingCommand final : public Command
{
public:
    bool canHandle(const std::string &message) override { return message == "#坏掉的命令"; }
    CommandResult execute(const CommandContext &) override { throw std::runtime_error(kReason); }
    std::string help() const override { return {}; }
};

// 群里被 @ 的影子期：投递之后才轮到它，而它抛异常
class ThrowingPolicy final : public affect::DecisionPolicy
{
public:
    affect::Decision decide(const affect::SituationCard &, const std::string &) override
    {
        ++asked;
        throw std::runtime_error(kReason);
    }
    std::string version() const override { return "throwing"; }
    std::string planVersion() const override { return "throwing_plan"; }
    int asked = 0;
};

struct Decisions
{
    CoalesceTemporaryDirectory directory;
    Live<AffectOptions> enabled{AffectOptions{true}};
    affect::DecisionStore store{directory.path() + "/affect.db"};
    affect::DecisionRecorder recorder{store, enabled, [] { return std::int64_t(1000); }};

    // 唯一一条执行记录的状态；不是正好一条时为空
    std::string executionStatus()
    {
        std::string status;
        sqlite3 *db = nullptr;
        sqlite3_open((directory.path() + "/affect.db").c_str(), &db);
        sqlite3_stmt *statement = nullptr;
        sqlite3_prepare_v2(db,
                           "SELECT status FROM affect_executions WHERE (SELECT count(*) FROM affect_executions)=1;",
                           -1, &statement, nullptr);
        if (sqlite3_step(statement) == SQLITE_ROW)
            status = reinterpret_cast<const char *>(sqlite3_column_text(statement, 0));
        sqlite3_finalize(statement);
        sqlite3_close(db);
        return status;
    }
};
} // namespace

TEST(MessageFailureTest, NothingSentYetGetsOneFixedSentenceWithoutTheReason)
{
    for (const auto &failure : {throwsStandard, throwsOther})
    {
        PrivateMessageFixture fixture;
        answerWith(fixture, failure);
        fixture.message.handleMessage(privateText(7, "在吗"));

        EXPECT_EQ(fixture.sender.texts, Texts{kErrorSentence});
        const std::vector<TimestampedMessage> history = fixture.store.loadAll(7);
        ASSERT_EQ(history.size(), 1U) << "提示不进会话历史";
        EXPECT_EQ(history[0].content, "在吗");
    }
}

TEST(MessageFailureTest, InGroupTheSentenceQuotesTheMessageAndIsNotHerWords)
{
    ObservedGroup group;
    PrivateMessageFixture fixture(nullptr, nullptr, nullptr, nullptr, &group.service);
    answerWith(fixture, throwsStandard);
    fixture.message.handleMessage(groupAt("在吗"));

    EXPECT_EQ(fixture.sender.texts, Texts{kErrorSentence});
    EXPECT_EQ(fixture.sender.quotesTrigger, std::vector<bool>{true});
    EXPECT_TRUE(group.herWords().empty());
}

TEST(MessageFailureTest, FailingCommandIsAnsweredToo)
{
    for (const InboundMessage &data : {privateText(7, "#坏掉的命令"), groupAt("#坏掉的命令")})
    {
        PrivateMessageFixture fixture;
        fixture.commands.registryCommand(std::make_unique<ThrowingCommand>());
        fixture.message.handleMessage(data);
        EXPECT_EQ(fixture.sender.texts, Texts{kErrorSentence}) << data.message_type;
        EXPECT_TRUE(fixture.captured.empty());
    }
}

TEST(MessageFailureTest, SystemEventsNeverGetASentence)
{
    PrivateMessageFixture fixture;
    fixture.commands.registryCommand(std::make_unique<ThrowingCommand>());
    InboundMessage event = privateText(7, "#坏掉的命令");
    event.post_type = "notice";
    fixture.message.handleMessage(event);
    EXPECT_TRUE(fixture.sender.texts.empty());
}

// 执行记录先落行、后投递：没投出去的那一行不能停在 queued，回想会把它当成她说过的话
TEST(MessageFailureTest, ExecutionRowWrittenBeforeTheFailureIsMarkedFailed)
{
    Decisions decisions;
    PrivateMessageFixture fixture(&decisions.recorder);
    int deliveries = 0;
    fixture.sender.beforeDeliver = [&deliveries] {
        if (++deliveries == 1)
            throw std::runtime_error(kReason);
    };
    fixture.message.handleMessage(privateText(7, "在吗"));

    EXPECT_EQ(fixture.sender.texts, Texts{kErrorSentence});
    EXPECT_EQ(decisions.executionStatus(), "failed");
}

TEST(MessageFailureTest, NothingIsAddedOnceAPartOfTheReplyIsOut)
{
    Decisions decisions;
    PrivateMessageFixture fixture(&decisions.recorder);
    answerWith(fixture, [] { return spoken(std::string(5000, 'a')); }); // 超过一条的上限，分两段发
    int deliveries = 0;
    fixture.sender.beforeDeliver = [&deliveries] {
        if (++deliveries == 2)
            throw std::runtime_error(kReason);
    };
    fixture.message.handleMessage(privateText(7, "讲个故事"));

    EXPECT_EQ(deliveries, 2);
    EXPECT_EQ(fixture.sender.texts, Texts{std::string(4096, 'a')});
    EXPECT_EQ(decisions.executionStatus(), "queued") << "第一段已经发出，等它的回执";
}

// 投递之后的记录步骤才出错：她说过话的不补，她选择不回应、程序停止时取消的更不能冒出一句提示
TEST(MessageFailureTest, FailureAfterTheTurnIsSettledStaysSilent)
{
    ChatResponse cancelled;
    cancelled.cancelled = true;
    const std::vector<std::pair<ChatResponse, Texts>> cases{
        {spoken("在的"), {"在的"}}, {spoken("[不回应]"), {}}, {cancelled, {}}};
    for (const auto &[response, sent] : cases)
    {
        SCOPED_TRACE(response.content);
        Decisions decisions;
        ThrowingPolicy policy;
        PrivateMessageFixture fixture(&decisions.recorder, &policy);
        answerWith(fixture, [&response = response] { return response; });
        fixture.message.handleMessage(groupAt("在吗"));

        EXPECT_EQ(policy.asked, 1);
        EXPECT_EQ(fixture.sender.texts, sent);
    }
}

// 连执行记录都没写成：没有要发的，同样不冒出一句
TEST(MessageFailureTest, FailureWhileRecordingASilentTurnStaysSilent)
{
    ChatResponse cancelled;
    cancelled.cancelled = true;
    for (const ChatResponse &response : {spoken("[不回应]"), cancelled})
    {
        SCOPED_TRACE(response.content);
        Decisions decisions;
        bool asked = false;
        affect::DecisionRecorder breaksAfterAsking(decisions.store, decisions.enabled, [&asked]() -> std::int64_t {
            if (asked)
                throw std::runtime_error(kReason);
            return 1000;
        });
        PrivateMessageFixture fixture(&breaksAfterAsking);
        answerWith(fixture, [&] { asked = true; return response; });
        fixture.message.handleMessage(groupAt("在吗"));

        EXPECT_TRUE(asked);
        EXPECT_TRUE(fixture.sender.texts.empty());
        EXPECT_EQ(decisions.executionStatus(), "") << "确实没写成";
    }
}

TEST(MessageFailureTest, FailureWhileSendingTheSentenceDoesNotEscape)
{
    PrivateMessageFixture fixture;
    fixture.sender.beforeDeliver = [] { throw 42; };
    EXPECT_NO_THROW(fixture.message.handleMessage(privateText(7, "在吗")));
    EXPECT_TRUE(fixture.sender.texts.empty());

    fixture.sender.beforeDeliver = {};
    fixture.message.handleMessage(privateText(7, "还在吗"));
    EXPECT_EQ(fixture.sender.texts, Texts{"回复2"}) << "下一条照常";
}
