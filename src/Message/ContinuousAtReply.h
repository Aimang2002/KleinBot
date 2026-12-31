#ifndef CONTINUOUS_AT_REPLY_H
#define CONTINUOUS_AT_REPLY_H

/*
 * 群里被 @ 的一轮接在这个群的连续上下文后面（ADR-056），和她主动接话用同一份、同一套写法。
 *
 * 一轮分两部分：
 *   - 留着的：新的群消息、没写过的资料、此刻、一句提问。以后每一轮都看得到，不管是谁 @ 她，
 *     所以只能写全群都能看的。她的回复进群缓冲，下一轮自然是群聊里的一行；
 *   - 尾巴：只这一轮用的，另起一条消息，用完就丢（ReplyMaterial 的 requestContext、tailNote，以及
 *     ChatService 自己加的召回证据和图片）。带尾巴的请求不会是后来请求的开头，所以没有内容就不带。
 */
#include "../Application/ContextDigest.h"
#include "../Application/ContinuousContext.h"
#include "../Port/BotIdentity.h"
#include "../Port/CardNoteReach.h"
#include "../Port/Conversation.h"
#include "../utils/Live.h"
#include "../utils/WallClock.h"
#include "ReplyMaterial.h"

#include <cstdint>
#include <optional>
#include <string>

class GroupCards;
class GroupContextService;
class GroupContinuity;
class PersonCards;
struct ChatReply;
namespace affect
{
class KnowledgeLedger;
}

// 被 @ 的这一句
struct AtQuestion
{
    std::uint64_t groupId = 0;
    std::uint64_t askerId = 0;
    std::string askerName;
    std::string messageId;
    std::string words;       // 对方打的字；只发了 @ 时为空
    std::string description; // 整条消息写成的文字（describeForReply）
    bool hasImage = false;
    std::string followUps; // 连发时后面还有哪几条
};

struct ContinuousTurn
{
    ReplyMaterial material;
    // 记下查到的东西时要用（keepLookups）
    ContinuousContext::Mark mark = 0;
    std::int64_t upToSeq = 0;
    bool questionInTail = false; // 那句话没有原文在留着的部分里
};

class ContinuousAtReply
{
public:
    // 除了 continuity 与 groupContext，指针都可空 = 不带那一样
    struct Sources
    {
        GroupContinuity *continuity = nullptr;
        const GroupContextService *groupContext = nullptr;
        const Live<BotIdentity> *bot = nullptr;
        PersonCards *personCards = nullptr;
        GroupCards *groupCards = nullptr;
        affect::KnowledgeLedger *knowledgeLedger = nullptr; // affect 关着时传空
        DigestWorker digestWorker;
        ConversationIdOf conversationIdOf;
        WallClock clock;
    };
    explicit ContinuousAtReply(Sources sources);

    // 这条路的 system 里固定的说明。canLookBack：她在群里有没有去翻以前对话的工具
    static std::string systemNote(bool canLookBack);

    // 接上这一轮。cardNotes 要和主动接话用的是同一份规则：留着的部分是全群看的，两边不一样还会反复重开。
    // sceneNote 是此刻的事实，可空
    ContinuousTurn begin(const AtQuestion &question, const CardNoteReach &cardNotes, const std::string &sceneNote) const;
    // 把这一轮查到的留给以后几轮。这一轮碰过只该给说话人自己看的，就一样都不留
    void keepLookups(const AtQuestion &question, const ContinuousTurn &turn, const ChatReply &reply,
                     const ConversationKindOf &kindOf) const;

private:
    // 空 = 读完材料之后被要求忘掉了
    std::optional<ContinuousTurn> tryBegin(const AtQuestion &question, const CardNoteReach &cardNotes,
                                           const std::string &sceneNote) const;

    const Sources sources;
};

#endif // CONTINUOUS_AT_REPLY_H
