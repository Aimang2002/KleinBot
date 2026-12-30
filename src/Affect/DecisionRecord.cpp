#include "DecisionRecord.h"

#include "JudgePolicy.h"
#include "../../Library/nlohmann/json.hpp"

namespace affect
{
bool hasDeviationMark(const ExecutionRecord &execution, const std::string &mark)
{
    return (";" + execution.deviationReason + ";").find(";" + mark + ";") != std::string::npos;
}

DecisionRecord makeBaselineDecision(const std::string &source,
                                    std::uint64_t groupId,
                                    std::uint64_t userId,
                                    const std::string &triggerMessageId,
                                    const std::string &action,
                                    const std::string &toolPolicy)
{
    DecisionRecord record;
    record.source = source;
    record.groupId = groupId;
    record.userId = userId;
    record.triggerMessageId = triggerMessageId;
    record.plan.action = action;
    record.plan.speechAct = "unspecified";
    record.plan.tone = "unspecified";
    record.plan.maxCodepoints = 0;
    record.plan.toolPolicy = action == "no_reply" ? "none" : toolPolicy;
    record.policyVersion = "baseline_v2.4.1";
    record.planVersion = "baseline_plan_v1";
    record.stateJson = "{}";
    return record;
}

DecisionRecord makePolicyDecision(const std::string &source,
                                  std::uint64_t groupId,
                                  std::uint64_t userId,
                                  const std::string &triggerMessageId,
                                  const Decision &decision,
                                  const DecisionPolicy &policy,
                                  const SituationCard &card)
{
    DecisionRecord record;
    record.source = source;
    record.groupId = groupId;
    record.userId = userId;
    record.triggerMessageId = triggerMessageId;
    record.plan = decision.plan;
    record.policyVersion = policy.version();
    record.planVersion = policy.planVersion();
    record.fallbackReason = decision.fallbackReason;
    nlohmann::json state = card.toJson();
    if (dynamic_cast<const JudgePolicy *>(&policy) != nullptr)
    {
        state["judge_latency_ms"] = decision.latencyMs;
        state["judge_model"] = decision.modelLabel;
    }
    // 取用（ADR-029）：这一轮交给 judge 的认识编号；没取用时不写，state_json 与此前逐字相同
    if (!card.knowledgeIds.empty())
        state["knowledge_ids"] = card.knowledgeIds;
    record.stateJson = state.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return record;
}
} // namespace affect
