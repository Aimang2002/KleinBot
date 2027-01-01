#include "TurnRecord.h"

#include "DecisionRecorder.h"
#include "ShadowDecision.h"

#include <utility>

namespace affect
{
TurnRecord::TurnRecord(DecisionRecorder *recorder, TurnPlace place)
    : recorder(recorder), place(std::move(place)), isRecording(recorder != nullptr && recorder->enabled())
{
}

void TurnRecord::decidedAsBaseline(const std::string &action)
{
    if (!isRecording)
        return;
    writtenDecisionId = recorder->recordDecision(
        makeBaselineDecision(place.source, place.groupId, place.userId, place.triggerMessageId, action));
}

void TurnRecord::decidedByPolicy(const Decision &decision, const DecisionPolicy &policy, const SituationCard &card,
                                 bool inEffect)
{
    if (!isRecording)
        return;
    writtenDecisionId = recorder->recordDecision(makePolicyDecision(
        place.source, place.groupId, place.userId, place.triggerMessageId, decision, policy, card));
    if (inEffect)
        planInEffect = decision.plan.action;
    inShadow = !inEffect;
}

void TurnRecord::willDecideAfterSending()
{
    decidesLater = isRecording;
}

std::string TurnRecord::aboutToSend(const TurnOutcome &outcome)
{
    if (writtenDecisionId.empty() && !decidesLater)
        return {};
    execution.executionId = DecisionRecorder::newExecutionId();
    execution.decisionId = writtenDecisionId;
    execution.status = outcome.sending ? "queued" : "skipped";
    execution.actualText = outcome.text;
    execution.recallJson = recallJson(outcome.given, outcome.lookedUp);
    execution.toolsUsed = outcome.toolsUsed;
    execution.deviationReason = deviationOf(outcome);
    if (!decidesLater)
        recorder->recordExecution(execution);
    return execution.executionId;
}

void TurnRecord::sendThenDecide(DecisionPolicy &policy, const SituationCard &card, const std::string &material,
                                const std::vector<ReplyCandidate> &candidates, const std::function<void()> &deliver)
{
    if (!decidesLater)
    {
        deliver();
        return;
    }
    // 影子期的标记由它加
    writtenDecisionId = recordShadowAroundDelivery(*recorder, policy, card, material, place.triggerMessageId,
                                                   execution, deliver, candidates);
}

void TurnRecord::failedBeforeSending()
{
    if (!execution.executionId.empty())
        recorder->onReceipt({execution.executionId, "failed", {}, 0, "投递前出异常"});
}

std::string TurnRecord::deviationOf(const TurnOutcome &outcome) const
{
    std::string marks;
    const auto add = [&marks](const std::string &mark)
    {
        if (!mark.empty())
            marks += (marks.empty() ? "" : ";") + mark;
    };
    if (inShadow)
        add(kShadowMark);
    if (outcome.programError)
        add(kProgramErrorMark);
    else if (!planInEffect.empty() && planInEffect != outcome.action)
        add("model_override:" + outcome.action);
    add(outcome.checkDeviation);
    return marks;
}
} // namespace affect
