#ifndef AFFECT_TURN_RECORD_H
#define AFFECT_TURN_RECORD_H

/*
 * 一次回应的记录：决定 → 执行 → 送到没有。落哪几行、什么顺序、与计划不符怎么写，只在这里定。
 * 一次回应一份；没开记录时每个方法都照样能调，只是什么都不写，调用方不用到处判断。
 *
 * 执行行总是先落、后投递（R0.2）：回执按执行编号回来改状态，那时行必须已经在。决定有两种先后：
 *   先判后发：decided… → aboutToSend → 投递。影子期要不要先判由调用方定，主动接话就是先判。
 *   先发后判：willDecideAfterSending → aboutToSend → sendThenDecide。被 @ 的影子期用，
 *             不让对方等判定器。
 */
#include "DecisionPolicy.h"
#include "DecisionRecord.h"
#include "../Port/RecallTrace.h"
#include "../Port/ToolUse.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace affect
{
class DecisionRecorder;

// 这次回应是在哪、为谁、因为哪条消息
struct TurnPlace
{
    std::string source; // 同 DecisionRecord::source
    std::uint64_t groupId = 0;
    std::uint64_t userId = 0;
    std::string triggerMessageId;
};

// 她这一轮实际做了什么
struct TurnOutcome
{
    std::string action;        // 与计划的 action 用同一套词，如 reply / no_reply
    bool sending = false;      // 有东西要发出去
    std::string text;          // 她说的话；不放群聊原文
    bool programError = false; // 程序出错或模型没给内容：她没有机会开口，不算与计划不符
    std::string checkDeviation; // 结构核对的偏差，可空
    RecallTrace given;          // 回应前放进请求的条目；没请求表达模型就留空
    RecallTrace lookedUp;       // 她自己用工具查到的
    std::vector<ToolUse> toolsUsed;
};

class TurnRecord
{
public:
    // recorder 可空 = 不记。开没开在构造时问一次，这一轮里不再变；开着时这一问会打开决策库
    TurnRecord(DecisionRecorder *recorder, TurnPlace place);

    bool recording() const { return isRecording; }
    // 已经写下的决定；没写就是空
    const std::string &decisionId() const { return writtenDecisionId; }

    // 没有策略参与，实际做了什么就记什么
    void decidedAsBaseline(const std::string &action);
    // 策略给了计划。inEffect = 计划约束了这一轮；假 = 影子期，计划只进记录
    void decidedByPolicy(const Decision &decision, const DecisionPolicy &policy, const SituationCard &card,
                         bool inEffect);
    // 影子期先发后判：决定等 sendThenDecide 时才有
    void willDecideAfterSending();

    // 落执行行，返回执行编号，投递时拿它作回执的关联键；这一轮没有决定可挂时为空。
    // 先发后判的，行由 sendThenDecide 在投递前落
    std::string aboutToSend(const TurnOutcome &outcome);
    // 投递，再请策略判定、写下决定。投递抛异常时也先写完决定再抛出去
    void sendThenDecide(DecisionPolicy &policy, const SituationCard &card, const std::string &material,
                        const std::vector<ReplyCandidate> &candidates, const std::function<void()> &deliver);
    // 什么都没发出去就出了错：行停在 queued 会被当成她说过这句，改记成没送到。没落过行就什么都不做
    void failedBeforeSending();

private:
    std::string deviationOf(const TurnOutcome &outcome) const;

    DecisionRecorder *const recorder;
    const TurnPlace place;
    const bool isRecording;
    std::string writtenDecisionId;
    std::string planInEffect; // 生效的计划要她做什么；空 = 没有计划管着这一轮
    bool inShadow = false;    // 已经判过，计划没有生效
    bool decidesLater = false;
    ExecutionRecord execution;
};
} // namespace affect

#endif // AFFECT_TURN_RECORD_H
