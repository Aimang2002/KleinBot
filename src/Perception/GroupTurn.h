#ifndef GROUP_TURN_H
#define GROUP_TURN_H

/*
 * 她主动接话的一轮在各步之间交接的东西。什么时候看一眼、会话现在怎样，归 EngagementService。
 * 每一步的结果做成一个值交给下一步，交出去之后不再改。
 */
#include "../Affect/SituationCard.h"
#include "EngagementTurn.h"
#include "GroupContextStore.h"

#include <cstdint>
#include <string>
#include <vector>

// 一轮为什么开始。越靠后越要紧：同时有几个原因时取最后面的，有人叫她排最前
enum class TurnReason
{
    Lull,           // 攒够了新消息、静下来了
    FollowUpWindow, // 她开口后有人接话
    NameEntry,      // 提名字开的会话，第一轮
    ColdEntry,      // 群里忽然热闹开的会话，第一轮
    Address,        // 会话里有人叫她的名字或回复了她
};

// 领走的这一轮：开始那一刻会话的样子
struct TurnStart
{
    std::uint64_t groupId = 0;
    TurnReason reason = TurnReason::Lull;
    std::vector<GroupMessageRecord> records;
    std::string digest;
    std::int64_t compressedUpToSeq = 0;
    bool recallAvailable = false;
    std::string moodLine;
    std::string topicLine;              // 提名字入场轮：提到她的那句（激活时的触发句）
    std::string previousSpeechDecision; // 当场察觉：她上一句话的决策 id
    affect::SituationCard stats;        // 只填了会话统计
};

// 写回会话之后还要在锁外做的
struct TurnEffects
{
    bool speak = false;     // 把她这一轮的话发出去
    std::string moodSpeech; // 非空 = 照这一句更新情绪基调
};

#endif // GROUP_TURN_H
