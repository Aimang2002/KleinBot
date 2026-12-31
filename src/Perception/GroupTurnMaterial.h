#ifndef GROUP_TURN_MATERIAL_H
#define GROUP_TURN_MATERIAL_H

/*
 * 群聊一轮的材料怎么从群缓冲里取：她主动接话（EngagementService）和被 @ 时（Message/ContinuousAtReply）
 * 共用。两条路接的是同一个连续上下文（ADR-056），取法不一样就会互相判成“资料变了”，反复重开。
 */
#include "../Application/ContextDigest.h"
#include "../Port/BotIdentity.h"
#include "GroupContextStore.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct PersonPresent;

constexpr std::size_t kTurnMaterialMessages = 30; // 轮次材料的原文窗口条数

// 最近一段群聊原文
struct RecentGroupWindow
{
    std::string text; // 有摘要时摘要在前
    std::vector<std::int64_t> shownSeqs;
    std::vector<std::string> peerTexts; // 群友说的（不含她自己），太长的已截短
};
RecentGroupWindow recentGroupWindow(const BotIdentity &bot, const std::vector<GroupMessageRecord> &records,
                                    const std::string &digest);

// 可回应消息的唯一挑选规则：缓冲里最近几条群友消息（不含她自己、没有 message_id 的），时间升序。
// 回复候选与取用的“现场的人”都从这里来
std::vector<const GroupMessageRecord *> candidateRecordsOf(const std::vector<GroupMessageRecord> &records);

// 取用的“现场的人”（ADR-029）：材料窗口里出现过的群友 + 回复候选的发言者（不含她自己），去重
std::vector<std::uint64_t> presentPeopleOf(const std::vector<GroupMessageRecord> &records,
                                           const std::vector<std::int64_t> &shownSeqs);
// 配上缓冲里最近一次的昵称，顺序照 ids
std::vector<PersonPresent> withNicknames(const std::vector<std::uint64_t> &ids,
                                         const std::vector<GroupMessageRecord> &records);
// 人物卡这一轮写了行的那几个人（有内容、没超过人数上限），顺序照 shown
std::vector<PersonPresent> onlyShown(const std::vector<PersonPresent> &people, const std::vector<std::uint64_t> &shown);

// 把一段群聊原文并进旧摘要；没做成返回空串
std::string foldGroupLines(const DigestWorker &worker, const std::string &conversationId,
                           const std::string &oldDigest, const std::string &lines);

#endif // GROUP_TURN_MATERIAL_H
