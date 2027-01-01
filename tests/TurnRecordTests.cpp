// 一次回应的记录（TurnRecord）：两种先后各落哪几行、与计划不符怎么写。
// 被 @ 那条路整轮走下来的样子在 ReplyDecisionTests、ReplyDeliveryTests；先发后判的时序在 ShadowDecisionTests

#include <gtest/gtest.h>

#include "SplitWorld.h"

#include "Affect/DecisionRecorder.h"
#include "Affect/DecisionStore.h"
#include "Affect/TurnRecord.h"

namespace
{
using split_tests::Lines;
using split_tests::runSql;

// 总是给同一个计划，记下被请过几次
class FixedPolicy final : public affect::DecisionPolicy
{
public:
    explicit FixedPolicy(std::string action) : action(std::move(action)) {}
    affect::Decision decide(const affect::SituationCard &, const std::string &) override
    {
        ++asked;
        affect::Decision decision;
        decision.plan.action = action;
        return decision;
    }
    std::string version() const override { return "test_v1"; }
    std::string planVersion() const override { return "test_plan_v1"; }

    int asked = 0;

private:
    const std::string action;
};

struct Records
{
    // 决定：来源|群|人|哪条消息|动作|哪种策略
    Lines decisions() const
    {
        return runSql(path, "SELECT source, group_id, user_id, trigger_message_id,"
                            " json_extract(plan_json,'$.action'), policy_version FROM affect_decisions;");
    }
    // 执行：状态|她说的话|偏差|用到的条目；只列挂得上决定的
    Lines executions() const
    {
        return runSql(path, "SELECT status, actual_text, deviation_reason, recall_json FROM affect_executions"
                            " JOIN affect_decisions USING (decision_id);");
    }

    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/affect.db";
    affect::DecisionStore store{path};
    Live<AffectOptions> options{AffectOptions{true}};
    affect::DecisionRecorder recorder{store, options, [] { return std::int64_t{1000}; }};
    affect::SituationCard card;
};

// 主动接话的样子：没有说话对象，也没有触发的那条消息
const affect::TurnPlace kJoiningIn{"engagement_turn", 8823, 0, ""};

affect::TurnOutcome said(const std::string &action, const std::string &text)
{
    affect::TurnOutcome outcome;
    outcome.action = action;
    outcome.sending = !text.empty();
    outcome.text = text;
    return outcome;
}
} // namespace

// 基线在做完之后才记决定，动作就是实际做的那个
TEST(TurnRecordTest, BaselineRecordsWhatWasDone)
{
    Records records;
    affect::TurnRecord record(&records.recorder, kJoiningIn);
    record.decidedAsBaseline("group_say");
    affect::TurnOutcome outcome = said("group_say", "来了");
    outcome.given.knowledge = {3};
    outcome.lookedUp.groupMessages = {5};
    const std::string key = record.aboutToSend(outcome);

    EXPECT_EQ(records.decisions(), Lines{"engagement_turn|8823|0||group_say|baseline_v2.4.1"});
    EXPECT_EQ(records.executions(),
              Lines{R"(queued|来了||{"before":{"knowledge":[3]},"tools":{"group_messages":[5]}})"});
    EXPECT_EQ(records.store.findExecution(key)->decisionId, record.decisionId());
}

// 先判后发：影子期只标一下；计划生效了，没照做才写实际做了什么；核对的偏差跟在后面
TEST(TurnRecordTest, DecidingFirstMarksWhatDiffersFromThePlan)
{
    struct Case
    {
        bool inEffect;
        std::string done;
        std::string check;
        std::string marks;
    };
    for (const Case &item : {Case{false, "no_reply", "", "shadow"}, Case{false, "group_say", "超长", "shadow;超长"},
                             Case{true, "group_say", "", ""}, Case{true, "group_say", "超长", "超长"},
                             Case{true, "no_reply", "", "model_override:no_reply"},
                             Case{true, "no_reply", "超长", "model_override:no_reply;超长"}})
    {
        SCOPED_TRACE(item.marks);
        Records records;
        FixedPolicy policy("group_say");
        affect::TurnRecord record(&records.recorder, kJoiningIn);
        record.decidedByPolicy(policy.decide(records.card, ""), policy, records.card, item.inEffect);
        affect::TurnOutcome outcome = said(item.done, "");
        outcome.checkDeviation = item.check;
        record.aboutToSend(outcome);
        EXPECT_EQ(records.executions(), Lines{"skipped||" + item.marks + "|{}"});
        EXPECT_EQ(records.decisions(), Lines{"engagement_turn|8823|0||group_say|test_v1"});
    }
}

// 程序出错时她没有机会开口，不算没照计划做
TEST(TurnRecordTest, ProgramErrorIsNotAgainstThePlan)
{
    Records records;
    FixedPolicy policy("reply");
    affect::TurnRecord record(&records.recorder, {"at_reply", 8823, 7, "1"});
    record.decidedByPolicy(policy.decide(records.card, ""), policy, records.card, true);
    affect::TurnOutcome outcome = said("no_reply", "");
    outcome.programError = true;
    record.aboutToSend(outcome);
    EXPECT_EQ(records.executions(), Lines{"skipped||program_error|{}"});
}

// 投递前出了错：改记成没送到。还没落行时什么都不做
TEST(TurnRecordTest, FailureBeforeSendingMarksTheRow)
{
    Records records;
    affect::TurnRecord record(&records.recorder, {"private_reply", 0, 7, "1"});
    record.decidedAsBaseline("reply");
    record.failedBeforeSending();
    EXPECT_EQ(records.executions(), Lines{});
    record.aboutToSend(said("reply", "好"));
    record.failedBeforeSending();
    EXPECT_EQ(records.executions(), Lines{"failed|好||{}"});
}

// 没接记录器、或开关关着：照样能走完，什么都不写，也不请判定器，只管投递
TEST(TurnRecordTest, WithoutRecordingItOnlyDelivers)
{
    for (const bool wired : {false, true})
    {
        SCOPED_TRACE(wired ? "开关关着" : "没接记录器");
        Records records;
        records.options.set(AffectOptions{});
        FixedPolicy policy("reply");
        affect::TurnRecord record(wired ? &records.recorder : nullptr, {"at_reply", 8823, 7, "1"});
        EXPECT_FALSE(record.recording());
        record.decidedAsBaseline("reply");
        record.decidedByPolicy({}, policy, records.card, true);
        record.willDecideAfterSending();
        EXPECT_EQ(record.aboutToSend(said("reply", "好")), "");
        int delivered = 0;
        record.sendThenDecide(policy, records.card, "", {}, [&delivered] { ++delivered; });
        record.failedBeforeSending();
        EXPECT_EQ(delivered, 1);
        EXPECT_EQ(policy.asked, 0);
        EXPECT_EQ(record.decisionId(), "");
        EXPECT_FALSE(std::filesystem::exists(records.path)) << "没开过就不建决策库";
    }
}
