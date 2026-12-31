#ifndef GROUP_CONTINUITY_H
#define GROUP_CONTINUITY_H

/*
 * 群聊的连续上下文（ADR-056）：每个群一份 Application/ContinuousContext，由组合根持有的这一个对象管。
 * 群的事都在这里：取哪些消息、怎么写成一行、她查过的怎么写、带哪些资料、忘掉一个群或一个人时清哪些。
 */
#include "../Application/ContinuousContext.h"
#include "../Port/BotIdentity.h"
#include "../Port/CardNoteReach.h"
#include "../Port/RecallTrace.h"
#include "GroupContextStore.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class GroupCards;
class PersonCards;
struct PersonPresent;

// 总开关，临时的：打开并稳定之后和旧写法一起删掉。只由组合根读一次；关着就不构造 GroupContinuity
inline constexpr bool kContinuousContextEnabled = false;

class GroupContinuity
{
public:
    explicit GroupContinuity(const GroupContextStore &store, ContextLimits limits = {});

    // 引用一直有效
    ContinuousContext &contextOf(std::uint64_t groupId);
    // 群缓冲里的消息，去掉被要求忘掉之前的
    std::vector<GroupMessageRecord> recordsOf(std::uint64_t groupId) const;

    // 清掉这个群的上下文；此前的消息以后也不再进去
    void forgetGroup(std::uint64_t groupId);
    // 这个人可能出现在任何一个群的原文、资料或摘要里，所以每个群的都清；TA 此前说的话以后也不再进去
    void forgetPerson(std::uint64_t userId);
    void expire(std::int64_t now);

private:
    const GroupContextStore &store;
    const ContextLimits limits;
    mutable std::mutex mutex;
    std::map<std::uint64_t, std::unique_ptr<ContinuousContext>> contexts;
    // 忘掉的那一刻群缓冲里最新的编号：不大于它的都不再用
    std::map<std::uint64_t, std::int64_t> forgottenGroups;
    std::map<std::uint64_t, std::int64_t> forgottenPeople;
};

std::vector<ContextLine> groupContextLines(const BotIdentity &bot, const std::vector<GroupMessageRecord> &records);

// 她在一轮里查过的一次
struct GroupLookup
{
    std::int64_t at = 0;
    std::string what; // 查的是什么，如“上网搜了‘X’”
    std::string result;
};

// 写成留到以后几轮的说明，按先后。太长的按整行截短，一条与一轮合计都有上限
std::vector<ContextNote> groupLookupNotes(const std::vector<GroupLookup> &lookups);

// 群聊一轮带的资料：一条一个键。写的时候和核对的时候用同一个函数取现在的内容，所以不会对不上
class GroupFacts
{
public:
    // knowledge：现在取用得到的全部认识，编号 → 正文。两个卡片可空
    GroupFacts(std::uint64_t groupId, GroupCards *groupCards, PersonCards *personCards, CardNoteReach cardNotes,
               std::map<std::int64_t, std::string> knowledge);

    std::vector<ContextFact> present(const std::vector<PersonPresent> &people,
                                     const std::vector<std::int64_t> &knowledgeIds) const;
    bool stillTrue(const ContextFact &fact) const;
    // 写在请求里的是哪几张卡片、哪几条认识（ADR-039）
    RecallTrace traceOf(const std::vector<std::string> &factKeys) const;

private:
    std::string currentText(const std::string &key) const;
    std::string groupCardText(const std::string &attribute) const;
    std::string personText(const std::string &idAndNickname) const;
    std::string knowledgeText(const std::string &id) const;

    const std::uint64_t groupId;
    GroupCards *const groupCards;
    PersonCards *const personCards;
    const CardNoteReach cardNotes;
    const std::map<std::int64_t, std::string> knowledge;
};

#endif // GROUP_CONTINUITY_H
