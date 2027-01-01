#ifndef GROUP_TURN_H
#define GROUP_TURN_H

/*
 * 她主动接话的一轮怎么做：准备材料 → 先问判定器 → 请求主模型、跑工具 → 记录、发出去、更新情绪。
 * 什么时候看一眼、会话现在怎样，归 EngagementService：它领走一轮、把结果写回会话，中间的都在这里。
 *
 * 这里不持锁，也不拿会话本身。中途非得回头碰会话的几处经 TurnSession。每一步的结果做成一个值交给下一步，
 * 交出去之后不再改。
 *
 * 材料：
 *   - 每一行经 Perception/GroupLineFormat（唯一的行格式化点），画出回复的是谁的哪句。
 *   - 事实卡（经历层 E0，ADR-026）：affect.enabled 为真且接了部署者事实时，契约最前是部署者事实段
 *     （进 system），现场事实（日期、星期、时刻）作为一行放在材料之后（本轮 user 侧）。
 *   - 单独拼和连续上下文（ADR-056）两种写法在 prepare 里分开，出来是同一种东西。
 * 先定、再说、后核（经历层 E1，ADR-027）：affect.enforce 为真且判定器给出计划 v2 时，契约只留机制
 *（怎么说、怎么沉默、怎么离场），不追加服务契约，提问语换成中性的“以上是群聊现场。”加本轮任务句；
 * 她要说出口的那句经 affect::checkReply 结构核对，不合格重说一次。影子期、回退基线、affect 关着时
 * 请求与没有判定器时逐字相同。
 * 动作三选一：group_say（说话）/ 不调用工具（沉默）/ leave_topic（离场，可带最后一句）。不调工具、直接
 * 写出的文字按沉默处理，不发出（L3 护栏，判定见 Perception/EngagementTurn）。定案前可以走几趟工具
 *（Application/ToolLoop，与一对一对话共用同一实现），工具产出的图当场投递并入群缓冲。
 */
#include "../Affect/AffectOptions.h"
#include "../Affect/DecisionPolicy.h"
#include "../Affect/KnowledgeRecall.h"
#include "../Affect/SituationCard.h"
#include "../Application/ToolLoop.h"
#include "../Port/BotIdentity.h"
#include "../Port/CardNoteReach.h"
#include "../Port/ChatRequest.h"
#include "../Port/ChatResponse.h"
#include "../Port/Conversation.h"
#include "../Port/MessageSenderPort.h"
#include "../Port/RecallTrace.h"
#include "../Port/ToolUse.h"
#include "../utils/Live.h"
#include "EngagementTurn.h"
#include "GroupContextStore.h"
#include "GroupContinuity.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace affect
{
class DecisionRecorder;
class DeployerFacts;
class KnowledgeLedger;
class TurnRecord;
}
class ToolRegistry;
class PersonCards;
class GroupCards;
struct PersonPresent;

// 一轮为什么开始。越靠后越要紧：同时有几个原因时取最后面的，有人叫她排最前
enum class TurnReason
{
    Lull,           // 攒够了新消息、静下来了
    FollowUpWindow, // 她开口后有人接话
    NameEntry,      // 提名字开的会话，第一轮
    ColdEntry,      // 群里忽然热闹开的会话，第一轮
    Address,        // 会话里有人叫她的名字或回复了她
};

// 一轮要用到的各样东西，由组合根经 EngagementService 接上（各项的含义见那里的 set…）
struct GroupTurnParts
{
    using MainAgent = std::function<ChatResponse(const std::string &systemNote,
                                                 const std::vector<ChatMessage> &history,
                                                 const std::vector<std::string> &toolSchemas,
                                                 const std::string &conversationId)>;
    using Worker = std::function<std::string(const std::string &systemPrompt,
                                             const std::string &userPrompt,
                                             const std::string &conversationId)>;
    using OutboundRecorder = std::function<void(std::uint64_t groupId,
                                                const OutboundMessage &message,
                                                const std::string &correlationId)>;
    using CardNotesOf = std::function<CardNoteReach(std::uint64_t groupId)>;

    const Live<BotIdentity> &bot;
    GroupContextStore *store;
    const Live<AffectOptions> &affectOptions;
    MessageSenderPort *sender;
    std::function<std::int64_t()> clock;
    GroupContinuity *continuity;

    MainAgent mainAgent{};
    MainAgent plannedAgent{};
    Worker worker{};
    ConversationIdOf conversationIdOf = noConversationId;
    OutboundRecorder outboundRecorder{};
    affect::DecisionRecorder *decisionRecorder = nullptr;
    affect::DecisionPolicy *policy = nullptr;
    const affect::DeployerFacts *deployerFacts = nullptr;
    affect::KnowledgeLedger *knowledgeLedger = nullptr;
    PersonCards *personCards = nullptr;
    CardNotesOf cardNotesOf{};
    GroupCards *groupCards = nullptr;
    const ToolRegistry *tools = nullptr;
    std::vector<std::string> toolNames{}; // 会话轮可用的注册表工具，已去掉未注册的和管理员的
};

// 一轮里不变的配置，开头取一次：中途改了配置，下一轮才用新的
struct TurnSettings
{
    Live<AffectOptions>::Snapshot affect;
    Live<BotIdentity>::Snapshot bot;
    affect::DecisionPolicy *policy = nullptr;
    bool recording = false;     // 记录器开着
    bool policyDecides = false; // 这一轮先问策略。没设策略、是基线、没开记录时都不问
    bool continuous = false;    // 接着连续上下文写，不单独拼
    ContinuousContext::Mark contextMark = 0; // 先于一切材料取：之后被要求忘掉，这份材料就作废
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

// 群聊原文那一段
struct TurnWindow
{
    std::string text;
    std::string digest;
    std::int64_t compressedUpToSeq = 0;
    bool digestUpdated = false;
    std::vector<std::int64_t> shownSeqs; // 出现过的消息（召回排除用）
    // 出现过的群友消息（不含她自己），与 text 里同一份（超长的已截断）：说话方式按现场信号取用的统计对象
    //（ADR-044）。压缩失败退化为尾巴原文时 shownSeqs 与它都为空，这一轮不带说话方式
    std::vector<std::string> peerTexts;
};

// 这一轮开放的一个注册表工具
struct OfferedTool
{
    std::string name;
    std::string schema;
};

struct TurnMaterial
{
    TurnWindow window;                // 判定器看的那一段
    std::vector<ChatMessage> history; // 照常提问的请求
    std::string beforeAsk;            // 单独拼时提问语之前的全部；计划生效时换一句提问，要从这里接
    std::vector<std::int64_t> shownSeqs; // 她在请求里看得到原文的消息
    std::int64_t requestUpToSeq = 0;     // 连续上下文：请求接到哪一条消息
    std::string deployerFacts;           // 进 system，排在契约最前
    std::string peopleLines;
    std::string groupCardLines;
    affect::KnowledgeCard knowledge;
    CardNoteReach cardNotes;
    RecallTrace recalled; // 放进请求的条目（可追溯，ADR-039）
    std::vector<OfferedTool> tools;
};

// 判定器的计划和它对这一轮的约束。没有策略时是空计划，不约束
struct TurnPlan
{
    affect::SituationCard card;
    affect::Decision decision;
    bool enforced = false; // 计划约束这一轮（affect.enforce）；否则只进记录
    bool silent = false;   // 照计划不开口，不请求主模型
    bool setsTask = false; // 计划 v2 生效：机制契约、任务句、结构核对
    std::string task;
    std::vector<std::string> toolNames; // 留给她的注册表工具
};

struct TurnRequest
{
    std::string contract;
    std::vector<std::string> schemas;
    std::vector<ChatMessage> history;
};

struct TurnOutcome
{
    bool failed = false;   // 模型出错或停机：什么也不做
    EngagementTurn turn;   // 说 / 沉默 / 离场
    std::string deviation; // 结构核对的偏差，并入执行记录
    RecallTrace lookedUp;  // 她在工具里查到的，重说那一趟的也算
    std::vector<ToolUse> toolsUsed; // 用过的工具，同上；没走完的那一轮也有
};

// 写回会话之后还要在锁外做的
struct TurnEffects
{
    bool speak = false;     // 把 TurnOutcome::turn.text 发出去
    std::string moodSpeech; // 非空 = 照这一句更新情绪基调
};

// 一轮中途要回头碰会话的几处。实现的一方各自加锁，并核对还是不是同一段会话
class TurnSession
{
public:
    virtual ~TurnSession() = default;
    virtual bool spendRecall() = 0; // 用掉一次召回；没有次数了返回假
    virtual void noteSpeechDecision(const std::string &decisionId) = 0;
    virtual void keepMood(const std::string &mood) = 0;
};

class GroupTurn
{
public:
    // parts 须比本对象活得久；启动期接完线之后不再变
    explicit GroupTurn(const GroupTurnParts &parts) : parts(parts) {}

    TurnSettings settingsFor(std::uint64_t groupId) const;
    // 群缓冲里现在能用的消息：接了连续上下文时，去掉被要求忘掉之前的
    std::vector<GroupMessageRecord> recordsOf(std::uint64_t groupId) const;
    // 可能调杂务模型压缩旧消息
    TurnWindow readWindow(const TurnSettings &settings, const TurnStart &start) const;
    // 空 = 读完材料之后被要求忘掉了，要从头来
    std::optional<TurnMaterial> prepare(const TurnSettings &settings, const TurnStart &start,
                                        TurnWindow window) const;
    TurnPlan plan(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material) const;
    TurnOutcome ask(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                    const TurnPlan &plan, TurnSession &session) const;
    // 先落执行记录，再投递，最后更新情绪
    void carryOut(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                  const TurnPlan &plan, const TurnOutcome &outcome, const TurnEffects &effects,
                  TurnSession &session) const;
    // 没走完的一轮什么也不做，只在用过工具时留下记录
    void recordFailure(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                       const TurnPlan &plan, const TurnOutcome &outcome) const;

private:
    struct ContextRecall
    {
        std::string text;               // 回灌给模型的
        std::vector<std::int64_t> seqs; // 召回到的消息（可追溯，ADR-039）
        std::int64_t oldestAt = 0;      // 其中最早一条的时刻；0 = 一条也没有
        bool failed = false;            // 没法查；查了没查到不算
    };

    // 原文窗口（超长保头截断）+ 预算内直灌；超预算把最旧一段并进滚动摘要，只留原文尾巴
    TurnWindow packedWindow(const BotIdentity &bot, const TurnStart &start) const;
    // 连续上下文用的：最近 30 条，只用来定谁在场、统计说话方式、给判定器看，不进摘要
    TurnWindow recentWindow(const BotIdentity &bot, const std::vector<GroupMessageRecord> &records,
                            const std::string &digest, const std::string &moodLine) const;
    std::string foldIntoDigest(std::uint64_t groupId, const std::string &digest, const std::string &lines) const;
    // 群卡、在场的人、认识拼成一段；放进去的条目记在 material.recalled
    std::string cardsSection(std::uint64_t groupId, TurnMaterial &material) const;
    // 接着连续上下文写这一轮；返回假 = 要从头来
    bool continueContext(const TurnSettings &settings, const TurnStart &start,
                         const std::vector<PersonPresent> &people, const std::string &sceneLine,
                         const std::string &ask, TurnMaterial &material) const;
    std::vector<OfferedTool> offeredTools() const;
    affect::SituationCard situationOf(const TurnSettings &settings, const TurnStart &start,
                                      const TurnMaterial &material) const;
    TurnRequest requestOf(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                          const TurnPlan &plan) const;
    ToolResult recallContext(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                             const ResponseToolCall &call, TurnSession &session,
                             std::vector<GroupLookup> &lookups) const;
    ContextRecall searchEarlier(const BotIdentity &bot, const std::vector<std::string> &keywords,
                                std::uint64_t groupId, const std::vector<std::int64_t> &shownSeqs) const;
    void sendToolOutput(std::uint64_t groupId, const std::string &toolName,
                        const std::vector<OutboundMessage> &messages) const;
    // 结构核对（经历层 E1“后核”）：她要说出口的那句不合格就重说一次。say = 照给定的历史再请求一趟
    void checkSpoken(std::uint64_t groupId, const affect::BehaviorPlan &plan,
                     const std::vector<ChatMessage> &history,
                     const std::function<ToolLoopResult(std::vector<ChatMessage> &)> &say,
                     TurnOutcome &outcome) const;
    // 决定与执行的记录（落哪几行归 affect::TurnRecord）；返回执行 id，没开记录时为空
    std::string record(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                       const TurnPlan &plan, const TurnOutcome &outcome, bool speak, TurnSession &session) const;
    affect::TurnRecord newRecord(const TurnSettings &settings, const TurnStart &start) const;
    void fileReaction(const std::string &previousDecision, const std::string &thisDecision,
                      const affect::BehaviorPlan &plan) const;
    void speak(std::uint64_t groupId, const EngagementTurn &turn, const std::string &correlationId) const;
    void updateMood(std::uint64_t groupId, const std::string &speech, TurnSession &session) const;
    // 她的一条出站：先入群缓冲，再投递（会话轮唯一出站路径）。correlationId 是回执关联键（R0.2），两边
    // 共用同一个：回执到达后执行记录推进 sent/failed/unknown、自消息补上真实 message_id
    void emitOutbound(std::uint64_t groupId, const OutboundMessage &message, const std::string &correlationId) const;

    const GroupTurnParts &parts;
};

#endif // GROUP_TURN_H
