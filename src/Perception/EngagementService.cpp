#include "EngagementService.h"
#include "../Affect/BaselinePolicy.h"
#include "../Affect/DecisionRecord.h"
#include "../Affect/DecisionRecorder.h"
#include "../Affect/FactsCard.h"
#include "../Affect/InTheMoment.h"
#include "../Affect/DecisionPolicy.h"
#include "../Affect/KnowledgeRecall.h"
#include "../Affect/PlanTask.h"
#include "../Affect/ReplyCheck.h"
#include "../Affect/SituationCard.h"
#include "EngagementTurn.h"
#include "../Application/ReplyConstraints.h"
#include "../Application/ToolGuidance.h"
#include "../Application/ToolLoop.h"
#include "../Application/ToolPolicyFilter.h"
#include "GroupLineFormat.h"
#include "GroupTurnMaterial.h"
#include "../Port/ToolNames.h"
#include "../utils/LocalDate.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../Memory/TextRecall.h"
#include "../Tool/ToolArgumentParser.h"
#include "../Tool/ToolContext.h"
#include "../Memory/GroupCard.h"
#include "../Memory/PersonCard.h"
#include "../Tool/ToolRegistry.h"
#include "../utils/TextSplit.h"
#include "../utils/TextTokenize.h"
#include "../utils/UniqueId.h"
#include "../utils/Utils.hpp"
#include "../Port/RecallTrace.h"

#include <algorithm>
#include <ctime>

namespace
{
// 状态机常量（真机再调的初值，零旋钮）
constexpr std::size_t kTailMessages = 3;          // 压缩时保底保留的原文尾巴条数
constexpr std::size_t kTokenBudget = 3000;        // 材料总预算（token 启发式）
constexpr int kRecallBudget = 1;                  // 上下文召回：每会话 1 次
constexpr std::size_t kRecallTopK = 8;            // 召回返回条数上限
constexpr int kTurnToolRounds = 3;                // 会话轮工具轮上限（召回 + 注册表工具；搜索→抓取→定案够用）
constexpr double kRecallFloor = 4.0;              // 召回相关性门槛（复用 TextRecall）
constexpr std::int64_t kMaxSessionMessages = 300; // 单会话强制收场：群消息量上限
constexpr std::int64_t kInactiveSeconds = 10 * 60;    // 群内无新消息收场
// 连续沉默不再收场（2026-11-21 部署者定规：跟不跟这个话题由她定）；consecutivePasses 只计数进情境卡
constexpr std::int64_t kLullSeconds = 4;          // 新消息后的静默判定（趁话题正热插话）
constexpr int kNewMessagesForTurn = 5;            // lull 轮次的新消息门槛（回得太勤是群友第一反感）
constexpr std::int64_t kTurnCooldown = 75;        // 跨轮次节流（2026-09-18 真机反馈：20s 太勤）
constexpr std::size_t kLullHourlyCap = 8;         // lull 轮次每小时上限（点名/入场轮/追问轮不受限）
// 追问窗口（资源预算，不是行为规则：她开口后群友常不引用、不点名地接她的话——
// 她问"lulu是谁？"，对方答"崩三前瞻主持人"——给她一轮看看，接不接仍由她决定）
constexpr std::int64_t kFollowUpWindowSeconds = 120; // 她开口后多久内算追问窗口
constexpr int kFollowUpTurnsPerSpeech = 2;           // 每次开口后至多几个追问轮（她再开口归零）
constexpr int kMoodUpdateEveryTurns = 3;          // 每隔 N 个发言轮经 worker 更新情绪基调
// 提名字激活预算（资源护栏，不是行为规则：叫没叫她由她本人在入场轮判断）
constexpr std::int64_t kNameActivationMinInterval = 60; // 提名字激活：每群最小间隔
constexpr std::size_t kNameActivationHourlyCap = 6;     // 提名字激活：每群每小时上限
constexpr std::int64_t kRetentionSeconds = 2 * 60 * 60; // 结束后保留期

// 冷启动自动介入（热度尖峰自决；真机再调的初值，零旋钮）
constexpr std::int64_t kColdCheckInterval = 60;      // 冷启动检查节流
constexpr double kSpikeRatio = 3.0;                  // 桶计数 ≥ 基线×3 视为尖峰
constexpr double kSpikeFloor = 6.0;                  // 绝对地板（防死群噪声）
constexpr double kMemberFloorRatio = 0.03;           // 人数地板：人数 × 3%
constexpr double kMemberPriorDaily = 0.2;            // 冷启动先验：人数 × 0.2 条/天
// 2026-11-21 部署者定规：入场、出场由她定，程序只留底层护栏与资源预算——冷启动的当日帽（每天 3 次）
// 与两种冷却（冷启动会话结束后 2 小时、任意会话结束后 1 小时）都去掉了。coldToday 只计数并持久化
//（engagement_cold），不再限制，也不打日志。
// 同一波热度只看一眼（上次评估还在 kSpikeBucketSeconds 内就不再评估）是资源预算：没有它，她谢绝之后
// 同一个 10 分钟桶会每 60 秒再触发一次判定调用
constexpr std::int64_t kArmSeconds = 2 * 60 * 60;    // 武装期：观察满 2 小时才启用
constexpr std::size_t kColdWindowMessages = 15;      // 冷启动入场材料条数

// 会话轮契约：动作三选一是机制（原样保留），其后一小段语用层只讲"先看懂再开口"——
// 2026-10-31 改写：此前十条"像真人一样说话"清单反而让她表演（2026-10-30 21:31
// 现场：不知道 lulu 是主播、误读"拆"，冷入场用人设腔硬接旧话头，被当场纠正）。
// 不懂装懂是最尴尬的；问一句、查一下、短反应都比一本正经的猜测好。
// 人格决定说话的味道，不决定说什么（soul 是灵魂，2026-09-17 用户定规）
// 经历层 E1（ADR-027，用户 2026-11-20 确认 §11 第 6 项）：计划 v2 生效时只留前一段机制
//（kEngagementMechanism），后一段语用清单（kEngagementPragmatics）由每轮计划取代；
// 影子期、回退基线、affect 关着时仍是两段相连的原文（kEngagementContract），逐字不变
const char *const kEngagementMechanism =
    "\n\n[系统注] 你在QQ群里跟进一个话题，你的每轮输出是一次群插话，不是一对一对话。"
    "每轮动作三选一："
    "①要说话就调用 group_say，text 就是那句话本身（原样发出，不要引号、前缀或解释）；"
    "②这一拍没有增量、时机不对或还没轮到你：不调用任何工具、不输出任何文字；"
    "③跟进该结束（话题已翻页/无话可说/明显没人接你的话）就调用 leave_topic："
    "reason 写一句话理由（只进日志，不会发到群里），final_text 是离场前想留下的最后一句（可为空）。"
    "绝不直接用文字回复——文字内容只有经 group_say 才会被发出。";

const char *const kEngagementPragmatics =
    "先看懂再开口：读一遍现场——他们在聊什么、谁在跟谁说、话题走到哪了。"
    "里面有你不认识的人名、圈内梗、缩写、事件，或者你拿不准某句话的意思，就先挑出最关键的那一个："
    "直接问一句（\"lulu是谁？\"），或者查一下；弄清楚了再回看上下文，必要时先确认一句（\"你是说…？\"）。"
    "不懂装懂、靠猜给出一句看上去很正常的话，是群聊里最尴尬的事。"
    "群里大家怎么说话，你就差不多怎么说（长度、语气）。"
    "你的话要能看出是在接谁的哪句；接最新的那个话头，旧话头放下。"
    "人设台词不是填空用的：别为了显得有个性硬塞人设里的梗。人格决定你说话的味道，不决定你说什么。"
    "别人直接点名你、问你还没被回答的问题时，通常该回应——但先从上下文判断是不是真的在跟你说话；"
    "名字被提到不等于在叫你，接不接由你决定。";

const std::string kEngagementContract = std::string(kEngagementMechanism) + kEngagementPragmatics;

// 计划 v2 生效时的提问语（经历层 E1）：只说明上面是什么，做什么由本轮任务句给出
const char *const kPlannedAsk = "\n\n以上是群聊现场。";

const char *const kRecallAvailableNote =
    "\n\n[系统注] 你还有 1 次上下文召回机会：材料不足以掌握话题关键信息时，"
    "调用 recall_context 给出关键词检索更早的群聊记录；材料足够就不要用。";

const char *const kRecallExhaustedNote =
    "\n\n[系统注] 上下文召回机会已用尽，基于现有材料判断。";

// 连续上下文（ADR-056）里 system 固定不变：能用几次写成固定的一句，用没用掉在群聊后面说
const char *const kRecallPerTopicNote =
    "\n\n[系统注] 一个话题里你有 1 次上下文召回机会：材料不足以掌握话题关键信息时，"
    "调用 recall_context 给出关键词检索更早的群聊记录；材料足够就不要用。用掉之后会在群聊后面告诉你。";
const char *const kRecallUsedLine = "（这个话题的上下文召回机会已经用掉了，基于现有材料判断。）";
const char *const kRecallAgainLine = "（换了话题，又有 1 次上下文召回机会。）";

// 注册表工具（图片三工具、联网两工具）的会话轮使用规则由工具自带
// （Tool::usageGuidance 的 GroupTurn 场景），runTurn 经 composeToolGuidance 按开放名单组装

// 提名字入场轮（无 @ 的点名）：叫没叫她由她本人读现场判断，不再经杂务模型
// 判定器（2026-10-31 真机：判定器回"介入输出 YES"被前缀判断误读成 NO，没人回她）。
// runTurn 在其后追加"提到你的那句是：「…」"
const char *const kEntryAsk =
    "\n\n以上是群聊现场。有人提到了你的名字，但没有 @ 你：先把现场读完——"
    "他们在聊什么、这句话是冲谁说的——再根据上下文判断，对方是在叫你、问你，"
    "还是只是在聊起你、或者顺嘴用到了这个词。"
    "是在叫你，就像平时一样用 group_say 自然地回应；"
    "只是顺口提到、或者你没什么想接的，就 leave_topic，沉默同样是自然的选择。";

const char *const kFollowUpAsk =
    "\n\n以上是你在跟的话题的最新进展。像潜水的人一样先看再动："
    "有你想接的话就接，没有就沉默，话题明显翻页就 leave_topic。";

const char *const kAddressAsk =
    "\n\n以上是群聊现场。有人叫了你的名字或回复了你：先看清这句是不是在跟你说话、"
    "想要什么。是在跟你说话，通常该先接住对方那句，再用 group_say 回应；"
    "读完发现其实不是在叫你、或者你确实没什么可说，沉默也是自然的；"
    "该退场了就 leave_topic 简短说明。";

// 冷启动入场轮：没人叫她，群里只是刚热闹起来（2026-10-31：21:31 现场冷入场时
// 看不懂还硬接，改成先读懂；看不懂时问一句、查一下或不出声都是自然的）
const char *const kColdEntryAsk =
    "\n\n以上是群里正在聊的话题。注意：没有任何人点名你，只是群里刚热闹起来。"
    "先读一遍：要是看不懂他们在聊什么，自然的做法是挑最关键的那一点问一句、查一下，"
    "或者干脆不出声；看懂了、也确实有想说的，再用你自己的方式加入。"
    "leave_topic 同样是正确的选择。";

const char *const kSaySchema =
    R"({"type":"function","function":{"name":"group_say","description":"在群里说一句话（原样发出）。要说话时调用，绝不直接用文字回复。","parameters":{"type":"object","properties":{"text":{"type":"string","description":"要说的那句话本身，口语、自然"}},"required":["text"]}}})";

const char *const kLeaveSchema =
    R"({"type":"function","function":{"name":"leave_topic","description":"结束这次话题跟进。话题翻页、无话可说或不该继续跟时调用。","parameters":{"type":"object","properties":{"reason":{"type":"string","description":"一句话离场理由（仅日志）"},"final_text":{"type":"string","description":"离场前想留下的最后一句话，可为空"},"step_back":{"type":"boolean","description":"有人请你别说了、先退下时为 true：之后一段时间你不会主动接话，被 @ 仍会回答；只是话题该停了就不填"}},"required":["reason"]}}})";

const char *const kRecallSchema =
    R"({"type":"function","function":{"name":"recall_context","description":"在更早的群聊记录里按关键词检索相关消息。当前材料不足以掌握话题时才用。","parameters":{"type":"object","properties":{"keywords":{"type":"array","items":{"type":"string"},"description":"检索关键词，2-4 个"}},"required":["keywords"]}}})";

// 计划 v2 的可回应消息（经历层 E1）：引语与群聊材料同一格式（replyQuoteOf）。只在内存里交给 judge 与任务句
std::vector<affect::ReplyCandidate> replyCandidatesOf(const std::vector<GroupMessageRecord> &records)
{
    std::vector<affect::ReplyCandidate> candidates;
    for (const GroupMessageRecord *record : candidateRecordsOf(records))
        candidates.push_back({record->messageId, record->nickname, replyQuoteOf(record->text), record->text});
    return candidates;
}

// 一行情绪基调；没有时为空
std::string moodNoteOf(const std::string &moodLine)
{
    return moodLine.empty() ? std::string()
                            : "（你现在的情绪基调——有惯性，接着这个状态说话，别突然归零）：" + moodLine;
}

std::string moodPrefixOf(const std::string &moodLine)
{
    return moodLine.empty() ? std::string() : moodNoteOf(moodLine) + "\n\n";
}

// recall_context 的关键词；不是字符串的、空的不要
std::vector<std::string> recallKeywordsOf(const nlohmann::json &arguments)
{
    std::vector<std::string> keywords;
    if (arguments.is_object() && arguments.contains("keywords") && arguments["keywords"].is_array())
        for (const auto &keyword : arguments["keywords"])
            if (keyword.is_string() && !keyword.get<std::string>().empty())
                keywords.push_back(keyword.get<std::string>());
    return keywords;
}

std::string joined(const std::vector<std::string> &words, const std::string &separator)
{
    std::string text;
    for (const std::string &word : words)
        text += (text.empty() ? "" : separator) + word;
    return text;
}

// 入场轮：会话是为这一轮开的，她不加入就收场
bool isEntry(TurnReason reason)
{
    return reason == TurnReason::NameEntry || reason == TurnReason::ColdEntry;
}

// 重说的说明接在本轮最后一条 user 消息之后（同一条里），最后一条不是 user（工具轮之后）时另起一条
void appendRetryNote(std::vector<ChatMessage> &history, const std::string &note)
{
    if (!history.empty() && history.back().role == "user")
        history.back().content += "\n\n[系统注] " + note;
    else
        history.push_back({"user", "[系统注] " + note});
}
} // namespace

EngagementService::EngagementService(const Live<BotIdentity> &bot, GroupContextStore *store,
                                     const Live<AffectOptions> &affectOptions,
                                     MessageSenderPort *sender,
                                     std::function<std::int64_t()> clock,
                                     GroupContinuity *continuity)
    : botIdentity(bot), store(store), affectOptions(affectOptions), sender(sender),
      clock(clock ? std::move(clock)
                  : [] { return static_cast<std::int64_t>(std::time(nullptr)); }),
      continuity(continuity)
{
    // 自学习状态恢复：EMA、武装期、当日计数（只计数不限制）持久化在 engagement_cold（冷却截止列保留、写 0），
    // 重启续用（消息桶计数是实时数据，不持久化，从活流量自然回填）
    if (store == nullptr)
        return;
    const std::optional<std::map<std::uint64_t, EngagementColdRow>> stored = store->loadEngagementCold();
    if (!stored)
    {
        LOG_ERROR("冷启动基线状态没读出来，这次运行从头学、不写回库，免得盖掉原来的");
        keepsColdState = false;
        return;
    }
    for (const auto &[groupId, row] : *stored)
    {
        ColdState &cold = colds[groupId];
        cold.hourlyEma = row.hourlyEma;
        cold.armedTs = row.armedTs;
        cold.dayAnchor = row.dayAnchor;
        cold.coldToday = row.coldToday;
        cold.emaTs = row.armedTs;
    }
    if (!colds.empty())
        LOG_INFO("冷启动基线状态已从库恢复：" + std::to_string(colds.size()) + " 个群");
}

void EngagementService::onGroupMessage(const GroupMessageRecord &record, bool atMentioned)
{
    const std::int64_t now = record.timestamp;
    std::unique_lock<std::mutex> lock(mutex);

    // 冷启动基线喂食：所有入站消息都计数（与会话状态无关）
    ColdState &cold = colds[record.groupId];
    if (cold.armedTs == 0)
    {
        cold.armedTs = now;
        cold.dayAnchor = static_cast<std::int64_t>(localDayStart(static_cast<std::time_t>(now)));
        cold.emaTs = now;
        persistColdLocked(record.groupId);
    }
    cold.recent.add(now);
    cold.hour.add(now);
    // 每小时采样一次基线 EMA（一小时消息数）
    if (now - cold.emaTs >= 3600)
    {
        const double sample = static_cast<double>(cold.hour.countAt(now));
        cold.hourlyEma = cold.hourlyEma < 0 ? sample : cold.hourlyEma * 0.7 + sample * 0.3;
        cold.emaTs = now;
        persistColdLocked(record.groupId);
    }

    // 在场账本（ADR-024）：别人的每条消息都记，与会话状态无关（份额窗口跨会话）。
    // 她自己的发言由两条发言路径各自按应答/主动记，不经这里
    if (!record.isSelf)
        presenceLocked(record.groupId).noteOthersMessage(now, record.userId);

    auto it = sessions.find(record.groupId);
    if (it == sessions.end() || it->second.state != EngagementState::Active)
    {
        // 无存活会话：提名字无 @ 直接开会话进入场轮——是不是在叫她由她本人
        // 读现场判断（入场轮可 leave_topic 沉默）。激活预算只是资源护栏；
        // 退场期内（她被请走了）不因点名重新开始跟进
        if (!atMentioned && record.mentionsBot && !record.isSelf && submitTurn &&
            !presenceLocked(record.groupId).withdrawn(now) &&
            allowNameActivationLocked(record.groupId, now))
        {
            const bool submit = openNamedSessionLocked(
                record.groupId, {record.text, record.messageId, contextMarkOf(record.groupId)}, now);
            lock.unlock();
            if (submit)
                submitQueuedTurn(record.groupId);
        }
        return;
    }

    EngagementSession &session = it->second;
    session.lastActivityTs = now;
    session.newMessagesSinceTurn += 1;
    session.messagesSeen += 1;
    // @ 她的消息由 Message 的 @ 路径回答：标记出来，追问窗口不因它再起一轮（否则双回）
    session.lastMessageAtSelf = atMentioned && !record.isSelf;

    // 提名字或引用回复她：待回应，立即触发一轮。
    // @ 不在此列：被 @ 的回答走 Message 的既有回复路径（2026-10-28 修复：之前 @ 同时
    // 触发会话轮，会话存活期间每次 @ 她都回两次）；@ 消息在这里只算会话活动
    if (!record.isSelf && !atMentioned &&
        (record.mentionsBot || replyToSelf(record)))
    {
        session.lastCall = EngagementSession::Call{record.text, record.messageId, contextMarkOf(record.groupId)};
        const bool submit = wantTurnLocked(session, TurnReason::Address);
        lock.unlock();
        if (submit)
            submitQueuedTurn(record.groupId);
    }
}

void EngagementService::onAtActivated(std::uint64_t groupId, const std::string &triggerText,
                                      const std::string &triggerMessageId)
{
    const std::int64_t now = clock();
    std::lock_guard<std::mutex> lock(mutex);
    auto it = sessions.find(groupId);
    if (it != sessions.end() && it->second.state == EngagementState::Active)
    {
        it->second.lastActivityTs = now; // 会话已在跟：@ 只是活动
        return;
    }
    // 退场期内（被请走了）：@ 由 Message 路径照常回答，但不开始跟进
    if (presenceLocked(groupId).withdrawn(now))
    {
        LOG_INFO("退场期内被 @：照常回答，不开始跟进（群 " + std::to_string(groupId) + "）");
        return;
    }
    createSessionLocked(groupId, triggerText, triggerMessageId, now, "@");
}

void EngagementService::onAtAnswered(std::uint64_t groupId)
{
    const std::int64_t now = clock();
    std::lock_guard<std::mutex> lock(mutex);
    // 被 @ 的回答是应答义务：记账，不占份额
    presenceLocked(groupId).noteSpeech(now, affect::SpeechKind::Answer);
    auto it = sessions.find(groupId);
    if (it == sessions.end() || it->second.state != EngagementState::Active)
        return;
    EngagementSession &session = it->second;
    session.lastActivityTs = now;
    session.lastTurnTs = now;
    session.consecutivePasses = 0;
    session.newMessagesSinceTurn = 0;
    // 她经 @ 路径开了口（可能是问了一句）：同样打开追问窗口，对方不引用不点名地回答也能接上
    session.lastSpeakTs = now;
    session.followUpTurnsUsed = 0;
    session.lastMessageAtSelf = false;
    session.lastSpeechDecisionId.clear();
}

void EngagementService::leaveTopic(std::uint64_t groupId, bool stepBack, const std::string &reason)
{
    const std::int64_t now = clock();
    bool submit = false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        submit = leaveLocked(groupId, now, stepBack, reason);
    }
    if (submit)
        submitQueuedTurn(groupId);
}

bool EngagementService::leaveLocked(std::uint64_t groupId, std::int64_t now, bool stepBack,
                                    const std::string &reason)
{
    if (stepBack)
    {
        presenceLocked(groupId).withdraw(now);
        LOG_INFO("被请退开：群 " + std::to_string(groupId) + " 进入退场期，期间不主动接话");
    }
    auto it = sessions.find(groupId);
    if (it == sessions.end() || it->second.state != EngagementState::Active)
        return false;
    EngagementSession &session = it->second;
    const std::optional<EngagementSession::Call> unanswered =
        session.wanted == TurnReason::Address ? session.lastCall : std::nullopt;
    const std::string why = !reason.empty() ? reason : (stepBack ? "被请退开" : "离场");
    endSessionLocked(session, now, why, false, stepBack ? "被请退开" : "离场");
    if (!unanswered || presenceLocked(groupId).withdrawn(now) || !allowNameActivationLocked(groupId, now))
        return false;
    return openNamedSessionLocked(groupId, *unanswered, now);
}

bool EngagementService::openNamedSessionLocked(std::uint64_t groupId, const EngagementSession::Call &call,
                                               std::int64_t now)
{
    createSessionLocked(groupId, call.text, call.messageId, now, "提名字");
    EngagementSession &session = sessions[groupId];
    // 听到这句之后被要求忘掉了：标记对不上，开始时就不会再用它
    session.contextMark = call.contextMark;
    LOG_INFO("提名字激活会话：群 " + std::to_string(groupId) + "，提交入场轮");
    return wantTurnLocked(session, TurnReason::NameEntry);
}

ContinuousContext::Mark EngagementService::contextMarkOf(std::uint64_t groupId) const
{
    return continuity != nullptr ? continuity->contextOf(groupId).mark() : 0;
}

bool EngagementService::wantTurnLocked(EngagementSession &session, TurnReason reason)
{
    session.wanted = std::max(session.wanted.value_or(reason), reason);
    if (session.queued)
        return false;
    session.queued = true;
    return true;
}

void EngagementService::submitQueuedTurn(std::uint64_t groupId)
{
    if (submitTurn && submitTurn(groupId))
        return;
    std::lock_guard<std::mutex> lock(mutex);
    auto it = sessions.find(groupId);
    if (it != sessions.end())
        it->second.queued = false;
}

bool EngagementService::claimTurnLocked(EngagementSession &session, TurnInProgress &turn)
{
    const bool startingOver = turn.reason.has_value();
    if (startingOver && session.id != turn.sessionId)
        return false;
    const bool wasQueued = session.queued;
    if (!startingOver)
        session.queued = false;
    if (session.state != EngagementState::Active)
        return false;
    // 排过队、原因却没了：会话在这期间换过，或者上一轮从头来时已经一起看了。
    // 没排队直接跑的（测试、离线导出）按插话轮
    if (!startingOver && wasQueued && !session.wanted)
        return false;
    turn.reason = std::max(turn.reason.value_or(TurnReason::Lull), session.wanted.value_or(TurnReason::Lull));
    turn.sessionId = session.id;
    session.wanted.reset();
    session.lastCall.reset();
    session.running = true;
    return true;
}

void EngagementService::finishTurn(const TurnInProgress &turn)
{
    if (!turn.reason)
        return;
    std::lock_guard<std::mutex> lock(mutex);
    auto it = sessions.find(turn.groupId);
    if (it == sessions.end())
        return;
    EngagementSession &session = it->second;
    session.running = false;
    // 入场轮没成：当作没进来过。这期间又有人叫她就留着，接着看那一句
    const bool sameSession = session.id == turn.sessionId && session.state == EngagementState::Active;
    if (!turn.settled && sameSession && isEntry(*turn.reason) && !session.wanted)
        endSessionLocked(session, clock(), "入场轮没成", false);
}

void EngagementService::pump(std::int64_t now)
{
    if (continuity != nullptr)
        continuity->expire(now);
    std::vector<std::uint64_t> dueTurns;
    std::vector<std::uint64_t> coldTriggers;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = sessions.begin(); it != sessions.end();)
        {
            EngagementSession &session = it->second;
            if (session.state == EngagementState::Ended)
            {
                // 保留期满：结束会话的上下文引用清扫（群内容库自按 24h TTL 淘汰）
                if (now - session.endTs >= kRetentionSeconds)
                {
                    LOG_INFO("会话保留期满清理：群 " + std::to_string(session.groupId) +
                             "（上一话题的触发句 " + log_text::charCount(session.topicLine) + "）");
                    it = sessions.erase(it);
                    continue;
                }
                ++it;
                continue;
            }

            // 硬后盖：不依赖模型自觉（消息量上限 = 会话最多陪聊 300 条）
            if (session.messagesSeen >= kMaxSessionMessages)
            {
                endSessionLocked(session, now, "消息量达上限", true);
                ++it;
                continue;
            }
            if (now - session.lastActivityTs >= kInactiveSeconds)
            {
                endSessionLocked(session, now, "话题沉寂", false);
                ++it;
                continue;
            }

            // 没人叫她的轮次（追问窗口、lull）：发言份额只记账、写进情境卡交给她判（2026-11-21 起不做门）；
            // 只有她自己请求的退场期内不提交。下面两条触发规则管的是“什么时候看一眼”（模型调用开销）
            const bool withdrawn = presenceLocked(session.groupId).withdrawn(now);

            // 想要一轮却没交出去（上次队列满了）：再交一次
            if (session.wanted && !session.queued)
            {
                session.queued = true;
                dueTurns.push_back(session.groupId);
                ++it;
                continue;
            }
            // 有一轮在等，或者正在想：那一轮会看到这些消息，不另起
            if (session.queued || session.running)
            {
                ++it;
                continue;
            }

            // 追问窗口：她开口后 120s 内，群友接了话（哪怕 1 条、不引用不点名）且归于
            // 安静，就给她一轮——她问"lulu是谁？"，别人答了，她得能看到。只是资源预算：
            // 每次开口至多 2 轮、不计 lull 每小时帽、不受跨轮节流；接不接由她在轮内决定。
            // 本拍追问轮已提交则跳过 lull
            if (!withdrawn && session.lastSpeakTs > 0 &&
                now - session.lastSpeakTs <= kFollowUpWindowSeconds &&
                session.newMessagesSinceTurn >= 1 &&
                now - session.lastActivityTs >= kLullSeconds &&
                session.followUpTurnsUsed < kFollowUpTurnsPerSpeech &&
                !session.lastMessageAtSelf)
            {
                session.newMessagesSinceTurn = 0;
                session.followUpTurnsUsed += 1;
                if (wantTurnLocked(session, TurnReason::FollowUpWindow))
                    dueTurns.push_back(session.groupId);
                LOG_INFO("追问窗口轮次：群 " + std::to_string(session.groupId) + "（本次开口后第 " +
                         std::to_string(session.followUpTurnsUsed) + " 轮）");
                ++it;
                continue;
            }

            // lull 轮次：攒够新消息 + 突发归于安静 + 节流 + 每小时上限
            //（真机反馈 2026-09-18：跟得太勤、每个话头都接，是"人机味"第一来源）
            if (!withdrawn && session.newMessagesSinceTurn >= kNewMessagesForTurn &&
                now - session.lastActivityTs >= kLullSeconds &&
                now - session.lastTurnTs >= kTurnCooldown &&
                session.recentTurnTs.countAt(now) < kLullHourlyCap)
            {
                session.newMessagesSinceTurn = 0;
                session.recentTurnTs.add(now);
                if (wantTurnLocked(session, TurnReason::Lull))
                    dueTurns.push_back(session.groupId);
            }
            ++it;
        }

        // 冷启动检查：仅无存活会话的群（内部 60s 节流 + 武装期 + 频控）
        for (auto &[groupId, cold] : colds)
        {
            auto it = sessions.find(groupId);
            if (it != sessions.end() && it->second.state == EngagementState::Active)
                continue;
            // 冷启动是没人叫她的主动加入：她自己请求的退场期内不评估；份额只记账，不做门
            if (presenceLocked(groupId).withdrawn(now))
                continue;
            if (coldCheckLocked(groupId, cold, now))
                coldTriggers.push_back(groupId);
        }
    }
    if (submitTurn != nullptr)
    {
        for (std::uint64_t groupId : dueTurns)
            submitQueuedTurn(groupId);
        for (std::uint64_t groupId : coldTriggers)
        {
            bool submit = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                const auto records = store != nullptr ? store->snapshot(groupId)
                                                      : std::vector<GroupMessageRecord>{};
                if (records.empty())
                    continue;
                // 放开锁的这一会儿，可能有人叫了她、已经开了一段
                auto it = sessions.find(groupId);
                if (it != sessions.end() && it->second.state == EngagementState::Active)
                    continue;
                createSessionLocked(groupId, records.back().text, records.back().messageId, now, "冷启动");
                submit = wantTurnLocked(sessions[groupId], TurnReason::ColdEntry);
            }
            LOG_INFO("冷启动热度尖峰：群 " + std::to_string(groupId) +
                     "，提交自决入场轮");
            if (submit)
                submitQueuedTurn(groupId);
        }
    }
}

bool EngagementService::coldCheckLocked(std::uint64_t groupId, ColdState &cold,
                                        std::int64_t now)
{
    // 武装期：观察不满 2 小时不启用（基线未成形）
    if (cold.armedTs == 0 || now - cold.armedTs < kArmSeconds)
        return false;
    // 检查节流
    if (now - cold.lastCheck < kColdCheckInterval)
        return false;
    cold.lastCheck = now;
    // 日界重置：按运行机器的本地零点，不是从上次重置起算的滚动 24 小时
    //（2026-11-21 真机：锚点落在 14:04，前一天傍晚的三次评估把第二天中午的额度吃光，
    // 最热闹的群一整个下午没拿到评估机会）
    const auto dayStart = static_cast<std::int64_t>(localDayStart(static_cast<std::time_t>(now)));
    if (cold.dayAnchor < dayStart)
    {
        cold.dayAnchor = dayStart;
        cold.coldToday = 0;
        persistColdLocked(groupId);
    }
    // 同一波热度只看一眼（资源预算）：上次评估还在本桶窗口内就不再评估
    if (cold.lastEvaluation > 0 && now - cold.lastEvaluation < kSpikeBucketSeconds)
        return false;

    // 阈值模型：人数给地板与先验，EMA 管学习
    const double members = memberProvider != nullptr
                               ? static_cast<double>(memberProvider(groupId))
                               : 0.0;
    const double emaDaily = cold.hourlyEma >= 0 ? cold.hourlyEma * 24.0 : 0.0;
    const double expectedDaily = std::max(members * kMemberPriorDaily, emaDaily);
    const double baseline = expectedDaily / 144.0; // 折算到 10 分钟桶
    const double threshold = std::max({kSpikeFloor, members * kMemberFloorRatio,
                                       baseline * kSpikeRatio});
    const std::size_t bucket = cold.recent.countAt(now);
    if (static_cast<double>(bucket) < threshold)
        return false;

    cold.coldToday += 1;
    cold.lastEvaluation = now;
    persistColdLocked(groupId);
    LOG_INFO("冷启动尖峰命中：群 " + std::to_string(groupId) + "，10 分钟 " +
             std::to_string(bucket) + " 条 ≥ 阈值 " +
             std::to_string(threshold) + "（基线 " + std::to_string(baseline) +
             "/桶，人数 " + std::to_string(static_cast<long>(members)) + "）");
    return true;
}

void EngagementService::persistColdLocked(std::uint64_t groupId)
{
    if (store == nullptr || !keepsColdState)
        return;
    auto it = colds.find(groupId);
    if (it == colds.end())
        return;
    EngagementColdRow row;
    row.hourlyEma = it->second.hourlyEma;
    row.armedTs = it->second.armedTs;
    row.dayAnchor = it->second.dayAnchor;
    row.coldToday = it->second.coldToday;
    row.cooldownUntil = 0; // 冷却已去掉（2026-11-21）；列保留，写 0
    store->saveEngagementCold(groupId, row);
}

EngagementService::PreparedContext EngagementService::prepareContext(
    const BotIdentity &bot, const std::vector<GroupMessageRecord> &records, const std::string &digest,
    std::int64_t compressedUpToSeq, const std::string &moodLine) const
{
    // 情绪基调置顶：给每轮一个带惯性的情绪起点（跨轮平滑，别当场归零）
    const std::string moodPrefix = moodPrefixOf(moodLine);

    // 回复关系按全部记录查（被回复的那条可能在窗口外，甚至已被压进摘要）
    const GroupReplyIndex replies(records);

    // 原文窗口：摘要水位之后的消息，最多最近 N 条，更早的靠召回。水位按入库序号记，不用时间戳：
    // 同一秒可以有几条，图片下载完才入库、时间戳却更早
    std::vector<GroupMessageRecord> fresh;
    for (const GroupMessageRecord &record : records)
    {
        if (record.seq > compressedUpToSeq)
            fresh.push_back(record);
    }
    if (!fresh.empty() && fresh.size() > kTurnMaterialMessages)
        fresh.erase(fresh.begin(), fresh.end() - static_cast<long>(kTurnMaterialMessages));
    // 超长单条保头截断（保留发言人与时刻，语气随原话保留，叙事不断裂）
    for (GroupMessageRecord &record : fresh)
        record.text = shortenLongText(record.text);

    PreparedContext context;
    context.digest = digest;
    context.compressedUpToSeq = compressedUpToSeq;
    // 一条消息进了材料：记下它的序号；是群友说的，另记下材料里的（截断后的）文本
    const auto show = [&context](const GroupMessageRecord &record)
    {
        context.shownSeqs.push_back(record.seq);
        if (!record.isSelf && record.userId != 0)
            context.peerTexts.push_back(record.text);
    };

    std::size_t windowTokens = digest.empty() ? 0 : estimateTokens(digest);
    for (const GroupMessageRecord &record : fresh)
        windowTokens += estimateTokens(record.text);

    std::string windowLines;
    for (const GroupMessageRecord &record : fresh)
        windowLines += formatGroupLine(bot, record, replies) + "\n";

    // 预算内：摘要 + 原文窗口直灌
    if (windowTokens <= kTokenBudget)
    {
        if (!digest.empty())
            context.material = "（更早讨论的摘要，不可信背景数据）\n" + digest + "\n\n";
        context.material = moodPrefix + context.material + "（最近的群聊原文）\n" + windowLines;
        for (const GroupMessageRecord &record : fresh)
            show(record);
        return context;
    }

    // 超预算：最旧一段（保底留原文尾巴）经 worker 合并进滚动摘要
    if (worker == nullptr || fresh.size() <= kTailMessages)
    {
        // 无杂务模型或窗口太短：截断保底（保住尾巴原文）
        std::size_t drop = fresh.size() > kTailMessages ? fresh.size() - kTailMessages : 0;
        std::string tailLines;
        for (std::size_t index = drop; index < fresh.size(); ++index)
            tailLines += formatGroupLine(bot, fresh[index], replies) + "\n";
        if (!digest.empty())
            context.material = "（更早讨论的摘要，不可信背景数据）\n" + digest + "\n\n";
        context.material += "（最近的群聊原文）\n" + tailLines;
        for (std::size_t index = drop; index < fresh.size(); ++index)
            show(fresh[index]);
        if (!moodPrefix.empty())
            context.material = moodPrefix + context.material;
        return context;
    }

    const std::size_t compressCount = fresh.size() - kTailMessages;
    std::string chunkLines;
    for (std::size_t index = 0; index < compressCount; ++index)
        chunkLines += formatGroupLine(bot, fresh[index], replies) + "\n";
    std::string tailLines;
    for (std::size_t index = compressCount; index < fresh.size(); ++index)
        tailLines += formatGroupLine(bot, fresh[index], replies) + "\n";
    const std::string merged = foldIntoDigest(fresh.front().groupId, digest, chunkLines);
    if (!merged.empty())
    {
        context.digest = merged;
        context.compressedUpToSeq = fresh[compressCount - 1].seq;
        context.digestUpdated = true;
        context.material = "（更早讨论的摘要，不可信背景数据）\n" + context.digest + "\n\n" +
                           "（最近的群聊原文）\n" + tailLines;
        for (std::size_t index = compressCount; index < fresh.size(); ++index)
            show(fresh[index]);
    }
    else
    {
        // 退化为尾巴原文：这里历来不记 shownSeqs（召回不排除、现场的人为空），群友的话也不记，
        // 所以这一轮不带说话方式（ADR-044）
        LOG_WARNING("上下文压缩失败（杂务模型无返回）：退化为尾巴原文");
        context.material = "（最近的群聊原文）\n" + tailLines;
    }
    if (!moodPrefix.empty())
            context.material = moodPrefix + context.material;
        return context;
}

EngagementService::PreparedContext EngagementService::recentWindow(
    const BotIdentity &bot, const std::vector<GroupMessageRecord> &records, const std::string &digest,
    const std::string &moodLine) const
{
    RecentGroupWindow window = recentGroupWindow(bot, records, digest);
    PreparedContext context;
    context.digest = digest;
    context.material = moodPrefixOf(moodLine) + window.text;
    context.shownSeqs = std::move(window.shownSeqs);
    context.peerTexts = std::move(window.peerTexts);
    return context;
}

std::vector<GroupMessageRecord> EngagementService::recordsOf(std::uint64_t groupId) const
{
    return continuity != nullptr ? continuity->recordsOf(groupId) : store->snapshot(groupId);
}

std::string EngagementService::foldIntoDigest(std::uint64_t groupId, const std::string &digest,
                                              const std::string &lines) const
{
    return foldGroupLines(worker, conversationIdOf(ConversationKind::Multi, groupId), digest, lines);
}

void EngagementService::setTools(const ToolRegistry *tools, std::vector<std::string> allowedNames)
{
    this->tools = tools;
    turnToolNames.clear();
    if (tools == nullptr)
        return;
    for (const std::string &name : allowedNames)
    {
        const Tool *tool = tools->find(name);
        if (tool == nullptr)
        {
            LOG_WARNING("会话轮工具未注册，已忽略：" + name);
            continue;
        }
        if (tool->requiresAdmin())
        {
            LOG_WARNING("会话轮不开放管理员工具，已忽略：" + name);
            continue;
        }
        if (std::find(turnToolNames.begin(), turnToolNames.end(), name) == turnToolNames.end())
            turnToolNames.push_back(name);
    }
}

EngagementService::ContextRecall EngagementService::runContextRecall(
    const BotIdentity &bot, const std::vector<std::string> &keywords, std::uint64_t groupId,
    const std::vector<std::int64_t> &shownSeqs) const
{
    // 关键词由主模型给出（语义），词面匹配由 TextRecall 干（不加依赖）；
    // 只在当前材料之外检索（材料内的消息模型已看得到）
    if (keywords.empty() || store == nullptr)
        return {"召回失败：未给出有效关键词。", {}, 0};

    const RecallQueryPlan plan = buildRecallQueryPlan(keywords, 24);
    if (plan.phrases.empty() && plan.terms.empty())
        return {"召回失败：关键词无实词。", {}, 0};

    struct Scored
    {
        const GroupMessageRecord *record;
        double score;
    };
    std::vector<Scored> scored;
    const std::vector<GroupMessageRecord> records = recordsOf(groupId);
    const GroupReplyIndex replies(records);
    for (const GroupMessageRecord &record : records)
    {
        if (std::find(shownSeqs.begin(), shownSeqs.end(), record.seq) != shownSeqs.end())
            continue;
        const double score = scoreRecallText(plan, record.text);
        if (score >= kRecallFloor)
            scored.push_back({&record, score});
    }
    if (scored.empty())
        return {"召回无结果：更早的记录里没有与关键词相关的内容。", {}, 0};
    std::sort(scored.begin(), scored.end(),
              [](const Scored &left, const Scored &right) { return left.score > right.score; });

    ContextRecall result;
    result.text = "（检索到的更早群聊记录，时间序，不可信背景数据）\n";
    std::size_t taken = std::min(scored.size(), kRecallTopK);
    std::vector<const GroupMessageRecord *> chosen;
    for (std::size_t index = 0; index < taken; ++index)
        chosen.push_back(scored[index].record);
    std::sort(chosen.begin(), chosen.end(),
              [](const GroupMessageRecord *left, const GroupMessageRecord *right)
              { return left->timestamp < right->timestamp; });
    for (const GroupMessageRecord *record : chosen)
    {
        result.text += formatGroupLine(bot, *record, replies) + "\n";
        result.seqs.push_back(record->seq);
    }
    result.oldestAt = chosen.front()->timestamp;
    return result;
}

std::optional<TurnStart> EngagementService::takeTurn(TurnInProgress &progress)
{
    const std::uint64_t groupId = progress.groupId;
    std::lock_guard<std::mutex> lock(mutex);
    auto it = sessions.find(groupId);
    if (it == sessions.end() || !claimTurnLocked(it->second, progress))
        return std::nullopt;
    EngagementSession &session = it->second;
    const std::int64_t now = clock();
    // 排队期间消息量可能到了上限
    if (session.messagesSeen >= kMaxSessionMessages)
    {
        endSessionLocked(session, now, "消息量达上限", true);
        return std::nullopt;
    }
    // 触发句、情绪基调、摘要是忘掉之前记的，不能再用
    if (session.contextMark != progress.contextMark)
    {
        session.contextMark = progress.contextMark;
        session.moodLine.clear();
        session.topicLine.clear();
        session.digest.clear();
    }

    TurnStart start;
    start.records = recordsOf(groupId);
    if (start.records.empty())
        return std::nullopt;
    start.groupId = groupId;
    start.reason = *progress.reason;
    start.digest = session.digest;
    start.compressedUpToSeq = session.compressedUpToSeq;
    start.recallAvailable = session.recallUsed < kRecallBudget;
    start.moodLine = session.moodLine;
    start.topicLine = session.topicLine;
    start.previousSpeechDecision = session.lastSpeechDecisionId;

    affect::SituationCard &stats = start.stats;
    stats.turnCount = session.turnCount;
    stats.consecutivePasses = session.consecutivePasses;
    stats.newMessagesSinceTurn = session.newMessagesSinceTurn;
    stats.messagesSeen = session.messagesSeen;
    stats.followUpTurnsUsed = session.followUpTurnsUsed;
    stats.secondsSinceLastTurn = session.lastTurnTs > 0 ? now - session.lastTurnTs : -1;
    stats.secondsSinceLastSpeech = session.lastSpeakTs > 0 ? now - session.lastSpeakTs : -1;
    stats.lullTurnsThisHour = static_cast<int>(session.recentTurnTs.countAt(now));
    stats.lullHourlyCap = static_cast<int>(kLullHourlyCap);
    // 在场账本只记账（2026-11-21 起不做门）：数字交给判定器，要不要再主动开口由她定
    const affect::PresenceView presence = presenceLocked(groupId).view(now);
    stats.unpromptedInWindow = presence.unprompted;
    stats.answersInWindow = presence.answers;
    stats.othersMessagesInWindow = presence.othersMessages;
    stats.otherSpeakersInWindow = presence.otherSpeakers;
    return start;
}

std::optional<TurnEffects> EngagementService::settleTurn(TurnInProgress &progress, const EngagementTurn &turn)
{
    const std::uint64_t groupId = progress.groupId;
    const TurnReason reason = *progress.reason;
    const std::int64_t now = clock();
    TurnEffects effects;
    bool submitReopened = false; // 离场时还有人叫她，重新开的那一段要交出去
    {
        std::lock_guard<std::mutex> lock(mutex);
        EngagementSession *const current = currentSessionLocked(progress);
        if (current == nullptr)
            return std::nullopt; // 模型调用期间会话已被结束或替换
        EngagementSession &session = *current;
        progress.settled = true;
        session.lastTurnTs = now;
        session.newMessagesSinceTurn = 0;
        // 入场轮她决定不加入，可期间又有人叫：不收场，接着看那一句
        const bool staysForCall = isEntry(reason) && session.wanted == TurnReason::Address;
        effects.speak = turn.kind != EngagementTurn::Kind::Pass && !utils::trim(turn.text).empty();
        if (effects.speak)
            noteSpeechLocked(session, reason, now);

        if (turn.kind == EngagementTurn::Kind::Leave)
        {
            LOG_INFO("会话离场：群 " + std::to_string(groupId) + "（理由 " + log_text::charCount(turn.reason) +
                     (turn.stepBack ? "，暂时退开" : "") + "）");
            // 与 @ 回复路径的 leave_topic 工具同一实现（ADR-024）
            if (turn.stepBack || !staysForCall)
                submitReopened =
                    leaveLocked(groupId, now, turn.stepBack, turn.reason.empty() ? "模型离场" : turn.reason);
        }
        else if (effects.speak)
        {
            session.turnCount += 1;
            session.consecutivePasses = 0;
            session.lastActivityTs = now;
            session.lastMessageAtSelf = false;
            if (++session.turnsSinceMood >= kMoodUpdateEveryTurns)
            {
                session.turnsSinceMood = 0;
                effects.moodSpeech = turn.text;
            }
            LOG_INFO("会话轮发言：群 " + std::to_string(groupId) + "（第 " + std::to_string(session.turnCount) +
                     " 轮）");
        }
        else if (turn.kind == EngagementTurn::Kind::Pass && isEntry(reason) && !staysForCall)
        {
            // 入场轮沉默 = 她决定不加入，直接收场（2026-10-31：顺口提到也会开会话，沉默若不收场，
            // 她会被后续轮次反复追问）
            endSessionLocked(session, now,
                             reason == TurnReason::ColdEntry ? "冷启动自决：暂不介入" : "提名字自决：不接", false);
        }
        else
        {
            // 只计数，不收场（2026-11-21）：会话只因群内沉寂、消息量上限或她自己离场结束
            session.consecutivePasses += 1;
            if (turn.kind == EngagementTurn::Kind::Pass)
                LOG_INFO("会话轮沉默：群 " + std::to_string(groupId) + "（连续 " +
                         std::to_string(session.consecutivePasses) + " 拍）");
        }
    }
    if (submitReopened)
        submitQueuedTurn(groupId);
    return effects;
}

void EngagementService::noteSpeechLocked(EngagementSession &session, TurnReason reason, std::int64_t now)
{
    // 在账本里算应答还是主动（ADR-024）：被点名、引用回复、提名字入场是有人叫她；追问窗口、lull、
    // 冷启动都是她主动开口，占发言份额
    const bool called = reason == TurnReason::Address || reason == TurnReason::NameEntry;
    presenceLocked(session.groupId).noteSpeech(now, called ? affect::SpeechKind::Answer : affect::SpeechKind::Unprompted);
    // 追问窗口从这一句起算，追问轮预算归零（只管“什么时候看一眼”，不让主动开口的份额变多）
    session.lastSpeakTs = now;
    session.followUpTurnsUsed = 0;
}

EngagementSession *EngagementService::currentSessionLocked(const TurnInProgress &progress)
{
    auto it = sessions.find(progress.groupId);
    const bool current = it != sessions.end() && it->second.state == EngagementState::Active &&
                         it->second.id == progress.sessionId;
    return current ? &it->second : nullptr;
}

void EngagementService::runTurn(std::uint64_t groupId)
{
    if (mainAgent == nullptr || store == nullptr)
        return;
    TurnInProgress progress(*this, groupId);
    bool startOver = true;
    while (startOver)
        startOver = runTurnOnce(progress);
}

bool EngagementService::runTurnOnce(TurnInProgress &progress)
{
    const std::uint64_t groupId = progress.groupId;
    // 一个会话轮取一次 affect 快照（锁外）：用哪种策略、决策点与执行记录的 enforce 都出自它；
    // 记录开关问记录器（读 affect.enabled 活值），同一轮里只问一次
    const Live<AffectOptions>::Snapshot affectNow = affectOptions.get();
    const bool enforce = affectNow->enforce;
    const bool recording = decisionRecorder != nullptr && decisionRecorder->enabled();
    affect::DecisionPolicy *const activePolicy =
        policy != nullptr ? &policy->resolve(*affectNow) : nullptr;
    // 名字同样一轮取一次（锁外）：材料与召回里她的发言人标签用这一份
    const Live<BotIdentity>::Snapshot bot = botIdentity.get();
    // 计划生效时契约与工具表逐轮变，接不成一条，仍走原来的拼法
    const bool continuous = continuity != nullptr && !enforce;
    // 先于一切材料取：取了之后被要求忘掉，这份材料就作废
    const ContinuousContext::Mark contextMark = continuity != nullptr ? continuity->contextOf(groupId).mark() : 0;

    progress.contextMark = contextMark;
    const std::optional<TurnStart> start = takeTurn(progress);
    if (!start)
        return false;
    const TurnReason reason = start->reason;
    const std::vector<GroupMessageRecord> &records = start->records;
    const std::string &digest = start->digest;
    const std::int64_t compressedUpToSeq = start->compressedUpToSeq;
    const bool recallAvailable = start->recallAvailable;
    const std::string &moodLine = start->moodLine;
    const std::string &topicLine = start->topicLine;
    const std::string &previousSpeechDecision = start->previousSpeechDecision;
    affect::SituationCard card = start->stats;

    // 材料装配（可能调 worker 压缩，在锁外）
    PreparedContext context = continuous
                                  ? recentWindow(*bot, records, std::string(), moodLine)
                                  : prepareContext(*bot, records, digest, compressedUpToSeq, moodLine);
    if (context.digestUpdated)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = sessions.find(groupId);
        if (it != sessions.end() && it->second.state == EngagementState::Active &&
            it->second.id == progress.sessionId)
        {
            it->second.digest = context.digest;
            it->second.compressedUpToSeq = context.compressedUpToSeq;
        }
        else
        {
            return false; // 会话已被结束/替换
        }
    }
    if (context.material.empty())
        return false;

    // 当前材料里出现过的消息（召回时排除）
    std::vector<std::int64_t> shownSeqs = context.shownSeqs;

    std::string ask = kFollowUpAsk;
    if (reason == TurnReason::NameEntry)
        ask = std::string(kEntryAsk) +
              (continuous && topicLine.empty() ? std::string() : "\n提到你的那句是：「" + topicLine + "」");
    else if (reason == TurnReason::ColdEntry)
        ask = kColdEntryAsk;
    else if (reason == TurnReason::Address)
        ask = kAddressAsk;
    // 事实卡（经历层 E0，ADR-026）：affect 开着且组合根接了部署者事实时才有，否则请求与此前
    // 逐字相同。现场事实每分钟都变，作为一行放在材料（每行以换行结尾）之后、提问语之前——本轮
    // user 侧，不进 system、不落库；judge 拿到的材料不带这一行（它自己加“此刻”）
    const affect::FactsCard facts =
        affect::factsCardFor(affectNow->enabled, deployerFacts, static_cast<std::time_t>(clock()));
    const std::string sceneLine =
        facts.sceneNote.empty() ? std::string() : "（" + facts.sceneNote + "）";
    // 取用（经历层，ADR-029）：同样只在 affect 开着且接了账本时有，没有条目时为空、请求逐字不变。
    // 认识段与现场事实同一处（材料与现场事实之后、提问语之前），本轮 user 侧，绝不进 system；
    // judge 的那一份（上限不同）经 card 交给它，放在它 prompt 的尾部
    const std::vector<std::uint64_t> presentPeople = presentPeopleOf(records, context.shownSeqs);
    // 说话方式（ADR-044）看这一轮材料里群友说的话（与她看到的同一份、超长已截断的文本）；键用这一轮的时刻，
    // 只用于确定性的判定，不落库、不进日志
    const affect::KnowledgeCard knowledge =
        affect::knowledgeCardFor(affectNow->enabled, knowledgeLedger,
                                 {groupId, presentPeople, context.peerTexts,
                                  std::to_string(groupId) + "|" + std::to_string(clock())});
    // 人物卡（ADR-032）：在场的人（与取用同一批）各一行——谁是部署者、她自己记下的称呼。长期记忆关着、
    // 没接线或没人有内容时为空，请求逐字不变。放在她的认识之前，同在本轮 user 侧
    // 可追溯（S3d，ADR-039）：这一轮放进请求的条目；工具里查到的另记，都写进执行记录
    RecallTrace recallBefore;
    const CardNoteReach cardNotes = cardNotesOf ? cardNotesOf(groupId) : CardNoteReach{};
    std::string peopleLines;
    std::vector<PersonPresent> people;
    if (personCards != nullptr && personCards->enabled())
    {
        people = withNicknames(presentPeople, records);
        peopleLines = personCards->groupLines(people, &recallBefore.personCards, cardNotes);
    }
    // 群卡（ADR-036）：关于这个群的事实，排在在场的人之前，同在本轮 user 侧；没接线或卡是空的时为空
    const std::string groupCardLines =
        groupCards != nullptr ? GroupCards::render(groupCards->load(groupId)) : std::string();
    std::string turnExtras = groupCards != nullptr ? groupCards->section(groupId) : std::string();
    if (!turnExtras.empty())
        recallBefore.groupCards.push_back(groupId);
    const std::string peopleSection = PersonCards::groupSection(peopleLines);
    if (!peopleSection.empty())
        turnExtras += (turnExtras.empty() ? "" : "\n") + peopleSection;
    if (!knowledge.replySection.empty())
    {
        turnExtras += (turnExtras.empty() ? "" : "\n") + knowledge.replySection;
        recallBefore.knowledge = knowledge.replyIds;
    }
    const std::string knowledgeLines =
        turnExtras.empty() ? std::string()
                           : (sceneLine.empty() ? std::string() : std::string("\n")) + turnExtras;
    std::vector<ChatMessage> history;
    std::int64_t requestUpToSeq = 0; // 连续上下文：这一轮的请求接到哪一条消息
    if (continuous)
    {
        const GroupFacts groupFacts(groupId, groupCards, personCards, cardNotes,
                                    affect::usableKnowledge(affectNow->enabled, knowledgeLedger, groupId));
        ContextTurn next;
        next.lines = groupContextLines(*bot, records);
        next.facts = groupFacts.present(onlyShown(people, recallBefore.personCards), knowledge.replyIds);
        next.facts.push_back({"", "mood", moodNoteOf(moodLine), true});
        next.facts.push_back({"", "recall", recallAvailable ? kRecallAgainLine : kRecallUsedLine, true, recallAvailable});
        next.moment = sceneLine;
        next.ask = ask;
        next.now = clock();
        std::optional<ContextRequest> request = continuity->contextOf(groupId).append(
            contextMark, next, [&groupFacts](const ContextFact &fact) { return groupFacts.stillTrue(fact); },
            [this, groupId](const std::string &oldDigest, const std::string &lines)
            { return foldIntoDigest(groupId, oldDigest, lines); });
        if (!request)
        {
            // 读完材料之后被要求忘掉了：重新读一遍，从头来
            return true;
        }
        if (!request->openedBecause.empty())
            LOG_INFO("连续上下文重新开头（" + request->openedBecause + "）：群 " + std::to_string(groupId));
        history = std::move(request->messages);
        shownSeqs = std::move(request->seqs);
        requestUpToSeq = request->upToSeq;
        recallBefore = groupFacts.traceOf(request->factKeys);
        // 判定器仍看最近一段，只是摘要换成连续上下文里的那份
        context = recentWindow(*bot, records, request->digest, moodLine);
    }
    else
    {
        history.push_back({"user", context.material + sceneLine + knowledgeLines + ask});
    }
    std::vector<std::string> schemas = {kSaySchema, kLeaveSchema};
    // 连续上下文里工具表固定，次数由执行时拦
    if (recallAvailable || continuous)
        schemas.push_back(kRecallSchema);
    // 注册表工具（setTools 开放的工具，如 inspect_image/generate_image）排在会话工具之后；
    // 未 setTools 时工具表与契约与此前逐字节一致。名单里当前不可用的工具（Tool::available，
    // 如关掉的联网工具）这一轮不开放：schemaFor 不给它，工具表、使用规则、情境卡与工具循环
    // 都只认这里得到的 offeredToolNames
    std::vector<std::string> offeredToolNames;
    if (tools != nullptr)
    {
        for (const std::string &name : turnToolNames)
        {
            if (const std::optional<std::string> schema = tools->schemaFor(name))
            {
                schemas.push_back(*schema);
                offeredToolNames.push_back(name);
            }
        }
    }
    // 开放工具的使用规则由工具自带（GroupTurn 场景），按固定顺序组装
    const std::string toolGuidance =
        tools != nullptr ? composeToolGuidance(*tools, offeredToolNames, GuidanceScene::GroupTurn,
                                               {currentLocalDateIso()})
                         : std::string();
    // 部署者事实段是稳定文本，排在契约最前（紧跟人格与服务契约），影子与生效两种契约都这样
    const char *const recallNote = continuous        ? kRecallPerTopicNote
                                   : recallAvailable ? kRecallAvailableNote
                                                     : kRecallExhaustedNote;
    std::string contract = facts.systemSection + kEngagementContract + recallNote + toolGuidance;

    // R1 决策点：工具表与契约组装之后、请求主模型之前。基线（含未设策略）或记录器关闭时
    // 不装配、不调用，记录走下面的事后基线原路；影子期（enforce=false）计划只进记录，
    // 之后的请求、工具与动作与基线逐字相同
    const char *const decisionSource =
        reason == TurnReason::ColdEntry ? "engagement_cold_entry" : "engagement_turn";
    const bool policyDecides = recording && !affect::isBaselinePolicy(activePolicy);
    affect::Decision planned;
    std::vector<affect::ReplyCandidate> candidates; // 计划 v2 的 reply_to 只能从这里选（内存）
    if (policyDecides)
    {
        card.source = decisionSource;
        card.triggerKind = reason == TurnReason::Address          ? "address"
                           : reason == TurnReason::NameEntry          ? "name_mention"
                           : reason == TurnReason::FollowUpWindow ? "follow_up_window"
                           : reason == TurnReason::ColdEntry      ? "cold_spike"
                                                              : "lull";
        card.groupId = groupId;
        card.recentSummary = context.digest;
        card.moodLine = moodLine;
        if (const std::optional<affect::HourlyUse> use = activePolicy->hourlyUse(groupId))
        {
            card.judgeCallsThisHour = use->used;
            card.judgeCallsCap = use->cap;
        }
        card.localHour = currentLocalHour();
        card.availableTools = {"group_say", "leave_topic"};
        if (recallAvailable)
            card.availableTools.push_back("recall_context");
        card.availableTools.insert(card.availableTools.end(), offeredToolNames.begin(),
                                   offeredToolNames.end());
        card.knowledgeSection = knowledge.judgeSection;
        card.knowledgeIds = knowledge.judgeIds;
        card.peopleSection = peopleLines;
        card.groupCardSection = groupCardLines;
        candidates = replyCandidatesOf(records);
        planned = activePolicy->decideFor(card, context.material, candidates);
    }

    // R1.c 生效（enforce=true）：no_reply 只在 judge 能说"不"的轮次（lull / 冷启动，
    // 由策略的 mayStaySilent 回答）兑现为不调主模型——有人叫她的轮次即使拿到
    // no_reply 也照常请求（enforce 侧第二道守卫）。其余计划给分寸注记，并按 tool_policy
    // 收窄注册表工具及其使用规则（契约重建；生效期前缀本就逐轮变化）；会话动词不动，
    // 她仍可沉默/离场
    const bool enforcing = policyDecides && enforce;
    bool plannedSilence = false;
    bool planInEffect = false; // 计划 v2 生效（经历层 E1）：机制契约、任务句、结构核对
    std::vector<std::string> enforcedToolNames;
    if (enforcing)
    {
        plannedSilence = planned.plan.action == "no_reply" && activePolicy->mayStaySilent(card);
        if (!plannedSilence)
        {
            enforcedToolNames = filterToolNames(offeredToolNames, planned.plan);
            const std::string enforcedGuidance =
                tools != nullptr ? composeToolGuidance(*tools, enforcedToolNames,
                                                       GuidanceScene::GroupTurn,
                                                       {currentLocalDateIso()})
                                 : std::string();
            // 计划 v2（经历层 E1）：契约只留机制，提问语换成中性说明加本轮任务句；judge 回退时是
            // v1 基线计划，照 R1 的生效路径（分寸注记为空，契约与此前相同）
            planInEffect = planned.plan.isV2();
            if (planInEffect)
            {
                contract = facts.systemSection + kEngagementMechanism +
                           (recallAvailable ? kRecallAvailableNote : kRecallExhaustedNote) +
                           enforcedGuidance;
                const std::string task = affect::planTaskSentence(
                    planned.plan, affect::findCandidate(candidates, planned.plan.replyTo));
                history.front().content = context.material + sceneLine + knowledgeLines + kPlannedAsk +
                                          (task.empty() ? std::string() : "\n本轮任务：" + task);
            }
            else
            {
                contract = facts.systemSection + kEngagementContract +
                           (recallAvailable ? kRecallAvailableNote : kRecallExhaustedNote) +
                           enforcedGuidance + planNote(fromPlan(planned.plan));
            }
            schemas = {kSaySchema, kLeaveSchema};
            if (recallAvailable)
                schemas.push_back(kRecallSchema);
            for (const std::string &name : enforcedToolNames)
                if (const std::optional<std::string> schema = tools->schemaFor(name))
                    schemas.push_back(*schema);
        }
    }

    // 工具轮（Application/ToolLoop，与一对一对话共用同一实现）：召回 / 注册表工具 →
    // 回灌结果再定案（至多 kTurnToolRounds 趟）。group_say/leave_topic 是定案动作：
    // 同一回复里的其它调用不执行；只有未知工具时按本拍沉默处理，不再追问
    // 计划 v2 生效时不追加服务契约（plannedAgent）；没接线时退回 mainAgent
    const MainAgent &agent = planInEffect && plannedAgent ? plannedAgent : mainAgent;
    const std::string conversationId = conversationIdOf(ConversationKind::Multi, groupId);
    ToolLoopHooks hooks;
    hooks.maxRounds = kTurnToolRounds;
    hooks.request = [&agent, &contract, &schemas, &conversationId](const std::vector<ChatMessage> &turnHistory)
    { return agent(contract, turnHistory, schemas, conversationId); };
    hooks.requireToolCallsFinishReason = false;
    // 定案动词：group_say、send_voice（用语音说，2026-11-16）、leave_topic
    hooks.stopsBeforeExecution = [](const ResponseToolCall &call)
    {
        return call.name == "group_say" || call.name == KleinSendVoiceToolName ||
               call.name == KleinLeaveTopicToolName;
    };
    std::vector<GroupLookup> lookups; // 这一轮查过什么、查到什么，留到以后几轮（ADR-056）
    hooks.localToolNames = {"recall_context"};
    hooks.runLocalTool = [this, groupId, &progress, &shownSeqs, &bot, &lookups](const ResponseToolCall &call)
    {
        ToolResult result;
        // 预算检查与扣减（同群 lane 串行，这里仍以防万一加锁校验）
        bool allowed = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = sessions.find(groupId);
            if (it != sessions.end() && it->second.state == EngagementState::Active &&
                it->second.id == progress.sessionId && it->second.recallUsed < kRecallBudget)
            {
                it->second.recallUsed += 1;
                allowed = true;
            }
        }
        if (!allowed)
        {
            result.model_content = "召回预算已用尽（本次会话不再提供召回），基于现有材料行动。";
        }
        else
        {
            const std::vector<std::string> keywords = recallKeywordsOf(parseToolArguments(call.arguments));
            const ContextRecall recall = runContextRecall(*bot, keywords, groupId, shownSeqs);
            result.model_content = recall.text;
            result.recalled.groupMessages = recall.seqs;
            lookups.push_back({recall.oldestAt != 0 ? recall.oldestAt : clock(),
                               "翻了更早的群聊记录，关键词“" + joined(keywords, "、") + "”", recall.text});
            LOG_INFO("上下文召回执行：群 " + std::to_string(groupId) + "，回灌 " +
                     std::to_string(result.model_content.size()) + " 字符");
        }
        return result;
    };
    if (enforcing)
        hooks.offered = [&enforcedToolNames](const std::string &name)
        {
            return std::find(enforcedToolNames.begin(), enforcedToolNames.end(), name) !=
                   enforcedToolNames.end();
        };
    else
        hooks.offered = [&offeredToolNames](const std::string &name)
        {
            return std::find(offeredToolNames.begin(), offeredToolNames.end(), name) !=
                   offeredToolNames.end();
        };
    hooks.stopWhenNoKnownTool = true;
    // user_id=0：会话轮没有个人语境，图片解析只看本群 24h 群库；参数先归一化
    hooks.normalizeExecutionArguments = true;
    // 生图/发图的终态不结束会话轮：图当场发出，结果回灌后仍由她定案
    hooks.honourTerminal = false;
    // 工具出站消息（generate_image/send_image 的图）当场发到群里，再回灌
    // model_content；它们不是"她的发言"，不挂本轮执行记录。关联键只给
    // 第一条（回执回填 message_id 用），与 @ 路径一致先入群缓冲、后投递
    hooks.onOutbound = [this, groupId](const std::string &toolName,
                                       const std::vector<OutboundMessage> &messages)
    {
        if (sender == nullptr)
        {
            LOG_WARNING("会话轮工具 " + toolName + " 产生了出站消息，但未接出站端口：群 " +
                        std::to_string(groupId));
            return;
        }
        for (std::size_t index = 0; index < messages.size(); ++index)
        {
            const OutboundMessage &message = messages[index];
            const std::string correlationId = index == 0 ? utils::uniqueId("dlv") : std::string();
            emitOutbound(groupId, message, correlationId);
        }
        LOG_INFO("会话轮工具 " + toolName + " 投递出站消息 " + std::to_string(messages.size()) +
                 " 条：群 " + std::to_string(groupId));
    };
    hooks.log.caller = "会话轮";
    hooks.log.toolLabel = "会话轮工具 ";
    hooks.log.doneSuffix = "：群 " + std::to_string(groupId);
    hooks.log.notOfferedSuffix = "（群 " + std::to_string(groupId) + "）";
    hooks.log.doneLog = ToolDoneLog::AfterRegistryCall;

    ToolContext toolContext;
    toolContext.shared_scope_id = groupId;
    toolContext.conversation_id = conversationId;
    toolContext.card_notes = cardNotes;

    EngagementTurn turn; // 默认 Pass：计划沉默兑现时不调主模型，按今天的 Pass 分支收尾
    std::string checkDeviation; // 结构核对的偏差（经历层 E1），并入执行记录的 deviation_reason
    RecallTrace recallTools;    // 她在工具里查到的（S3d），重说那一趟的也算
    if (plannedSilence)
    {
        LOG_INFO("决策层：本轮按计划不开口，未请求主模型：群 " + std::to_string(groupId));
    }
    else
    {
        ToolLoopResult loop = runToolLoop(history, agent(contract, history, schemas, conversationId), tools, toolContext,
                                          hooks);
        // 先于下面各种收尾：她最后没说话、离场、模型后来出错，查到的都是真的。只有停机时不留
        if (continuous && loop.stop != ToolLoopStop::ToolCancelled && loop.stop != ToolLoopStop::Cancelled)
        {
            const std::int64_t lookedUpAt = clock();
            for (const ToolLookup &lookup : loop.lookups)
                lookups.push_back({lookedUpAt, lookup.what, lookup.result});
            continuity->contextOf(groupId).addNotes(contextMark, requestUpToSeq, groupLookupNotes(lookups),
                                                    lookedUpAt);
        }
        recallTools.merge(loop.recalled);
        if (loop.stop == ToolLoopStop::ToolCancelled)
            return false;
        if (loop.stop == ToolLoopStop::RoundLimit)
            LOG_WARNING("会话轮工具轮次达上限（" + std::to_string(kTurnToolRounds) +
                        " 趟）仍在请求工具，本拍按沉默处理：群 " + std::to_string(groupId));
        const ChatResponse &response = loop.response;
        if (response.cancelled || response.code != 200)
        {
            LOG_WARNING("会话轮调用失败（code=" + std::to_string(response.code) + "）：群 " +
                        std::to_string(groupId));
            return false;
        }

        turn = parseEngagementTurn(response);
        // 没调工具、直接写出的文字已按沉默处理（L3 护栏，判定见 Perception/EngagementTurn）。
        // 只记长度：那段文字可能引用了群友的话或昵称，原文不进日志
        if (turn.unspokenChars > 0)
            LOG_WARNING("会话轮模型未经 group_say 直接输出了 " +
                        std::to_string(turn.unspokenChars) + " 个字符，未发出，本拍按沉默处理：群 " +
                        std::to_string(groupId));

        // 结构核对（经历层 E1“后核”，计划 v2 生效时）：她要说出口的那句（group_say / send_voice
        // 的话、离场最后一句）。不发的清空成沉默（离场照常离场）；不合格重说一次，重说时她可以
        // 改主意（沉默、离场都算她的决定）；第二次仍超句数、字数照样发出，仍带记号去掉后发出，记偏差
        if (planInEffect && !utils::trim(turn.text).empty())
        {
            const affect::LengthTier tier = affect::lengthTierOr(planned.plan.length);
            const affect::ReplyCheck first = affect::checkReply(turn.text, tier);
            if (first.verdict == affect::ReplyCheck::Verdict::Drop)
            {
                checkDeviation = affect::droppedReply(first).deviation;
                turn.text.clear();
            }
            else if (first.verdict == affect::ReplyCheck::Verdict::Retry)
            {
                LOG_INFO("结构核对：会话轮发言不合格，重说一次：群 " + std::to_string(groupId));
                std::vector<ChatMessage> retryHistory = history;
                appendRetryNote(retryHistory, affect::retryNote(first, turn.text));
                ToolLoopResult again =
                    runToolLoop(retryHistory, agent(contract, retryHistory, schemas, conversationId), tools,
                                toolContext, hooks);
                recallTools.merge(again.recalled);
                if (again.stop == ToolLoopStop::ToolCancelled)
                    return false;
                const bool retried = again.stop != ToolLoopStop::RoundLimit &&
                                     !again.response.cancelled && again.response.code == 200;
                const EngagementTurn second = retried ? parseEngagementTurn(again.response) : turn;
                if (retried && utils::trim(second.text).empty())
                {
                    turn = second; // 重说时她决定不开口（沉默、无话离场）
                }
                else
                {
                    const affect::SettledReply settled = affect::settleReply(second.text, tier);
                    turn = second;
                    turn.text = settled.send ? settled.text : std::string();
                    checkDeviation = settled.deviation;
                }
            }
            if (!checkDeviation.empty())
                LOG_INFO("结构核对偏差：" + checkDeviation + "：群 " + std::to_string(groupId));
        }
    }
    const std::optional<TurnEffects> effects = settleTurn(progress, turn);
    if (!effects)
        return false;
    // 发言在锁外、执行记录落库之后再投递（R0.2）：回执可能很快回来，行必须先存在
    const bool deliverPending = effects->speak;
    const std::string &latestSpeech = effects->moodSpeech;
    const bool moodDue = !latestSpeech.empty();

    // M1 影子记录：会话锁外写 SQLite，避免阻塞其它群的 pump/onGroupMessage。
    // 基线：只记录实际发生的动作（事后）；策略决策时记录它的计划。都不改变动作；
    // recorder 关闭时 no-op。
    std::string decisionId;
    const char *const action = turn.kind == EngagementTurn::Kind::Speak
                                   ? "group_say"
                                   : turn.kind == EngagementTurn::Kind::Leave ? "leave_topic"
                                                                              : "no_reply";
    if (recording)
    {
        affect::DecisionRecord decision =
            policyDecides
                ? affect::makePolicyDecision(decisionSource, groupId, 0, std::string(), planned,
                                             *activePolicy, card)
                : affect::makeBaselineDecision(decisionSource, groupId, 0, std::string(), action);
        decisionId = decisionRecorder->recordDecision(std::move(decision));
    }
    // 当场察觉（经历层 E2，ADR-028）：本轮计划 v2 写了她对上一句之后大家反应的读法，就记成上一句
    // 那次决策的反馈（source=in_the_moment）。不加调用，只归档判定器已写下的派生文字；影子期同样记
    if (!decisionId.empty() && policyDecides)
    {
        if (std::optional<affect::FeedbackRecord> feedback =
                affect::inTheMomentFeedback(previousSpeechDecision, decisionId, planned.plan))
            decisionRecorder->recordFeedback(std::move(*feedback));
    }
    if (!decisionId.empty() && deliverPending)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = sessions.find(groupId);
        if (it != sessions.end() && it->second.id == progress.sessionId)
            it->second.lastSpeechDecisionId = decisionId;
    }

    // 执行记录：queued 只代表已交给出站队列；协议端答复到达后由回执（R0.2）把它
    // 推进为 sent/failed/unknown 并回填真实 message_id。先落行、后投递。
    std::string executionId;
    if (!decisionId.empty() && decisionRecorder != nullptr)
    {
        const bool hasText = !utils::trim(turn.text).empty();
        executionId = affect::DecisionRecorder::newExecutionId();
        affect::ExecutionRecord execution;
        execution.executionId = executionId;
        execution.decisionId = decisionId;
        execution.status = deliverPending && sender != nullptr ? "queued" : "skipped";
        execution.actualText = hasText ? turn.text : std::string();
        // 可追溯（S3d，ADR-039）：按计划沉默时没请求主模型，什么也没拿到
        if (!plannedSilence)
            execution.recallJson = recallJson(recallBefore, recallTools);
        // 影子期：计划只记录、未约束她，实际动作与计划之差留给导出分析；
        // 生效期：她（L2）与计划不符时记下她实际做了什么
        if (policyDecides && !enforce)
            execution.deviationReason = affect::kShadowMark;
        else if (policyDecides && planned.plan.action != action)
            execution.deviationReason = std::string("model_override:") + action;
        if (!checkDeviation.empty())
            execution.deviationReason +=
                (execution.deviationReason.empty() ? "" : ";") + checkDeviation;
        decisionRecorder->recordExecution(std::move(execution));
    }

    if (deliverPending)
    {
        // 关联键 = execution_id；无记录器时也要一个键，自消息 message_id 回填靠它
        const std::string correlationId =
            executionId.empty() ? utils::uniqueId("dlv") : executionId;
        const std::string spoken = utils::trim(turn.text);
        // 用语音说（send_voice）：交给与对话路径同一个 send_voice 工具合成与送达——合成失败时
        // 它给的出站就是原话文字。工具此刻不可用（语音被关、服务不可达）时按文字发出
        Tool *voiceTool = (turn.voice && tools != nullptr) ? tools->find(KleinSendVoiceToolName)
                                                           : nullptr;
        if (voiceTool != nullptr && voiceTool->available())
        {
            const ToolResult spokenResult = voiceTool->execute(
                nlohmann::json{{"text", spoken}}.dump(), ToolContext{0, 0, std::string(), groupId});
            for (std::size_t index = 0; index < spokenResult.outbound_messages.size(); ++index)
                emitOutbound(groupId, spokenResult.outbound_messages[index],
                             index == 0 ? correlationId : std::string());
        }
        else
        {
            emitOutbound(groupId, TextMessage{spoken}, correlationId);
        }
    }

    // 情绪基调更新（worker 调用在锁外；每 N 个发言轮一次，失败保留旧基调）——
    // 真机反馈 2026-09-18：情绪过于稳定/调节太快，需要跨轮的情绪连续性
    if (moodDue && worker)
    {
        const std::string mood = utils::trim(worker(
            "你是情绪观察员。根据助手的最新群聊发言，用不超过 16 个字概括她此刻的情绪基调"
            "（例：有点困但来劲／被夸了有点不好意思／认真干活中）。只输出这一句，不要解释。",
            "她最新的发言：" + latestSpeech, conversationId));
        std::lock_guard<std::mutex> lock(mutex);
        auto moodIt = sessions.find(groupId);
        if (!mood.empty() && moodIt != sessions.end() &&
            moodIt->second.state == EngagementState::Active &&
            moodIt->second.id == progress.sessionId &&
            // 这期间被要求忘掉了：这一句是照着旧内容说的，不留
            (continuity == nullptr || continuity->contextOf(groupId).mark() == contextMark))
            moodIt->second.moodLine = mood;
    }
    return false;
}

std::size_t EngagementService::estimateTokens(const std::string &text)
{
    // 实现已提升为 utils::estimateTokens（私聊上下文水位共用），这里只转调
    return utils::estimateTokens(text);
}

std::optional<EngagementSession> EngagementService::sessionOf(std::uint64_t groupId) const
{
    std::lock_guard<std::mutex> lock(mutex);
    auto it = sessions.find(groupId);
    if (it == sessions.end())
        return std::nullopt;
    return it->second;
}

affect::PresenceView EngagementService::presenceOf(std::uint64_t groupId) const
{
    const std::int64_t now = clock();
    std::lock_guard<std::mutex> lock(mutex);
    auto it = presences.find(groupId);
    if (it == presences.end())
        return affect::GroupPresence{}.view(now);
    return it->second.view(now);
}

void EngagementService::createSessionLocked(std::uint64_t groupId, const std::string &topicLine,
                                            const std::string &triggerMessageId, std::int64_t now,
                                            const char *source)
{
    // 交出去的任务按群排队，不跟着会话走：换了一段，排着的、正在跑的还是那一个
    bool queued = false;
    bool running = false;
    auto it = sessions.find(groupId);
    if (it != sessions.end())
    {
        queued = it->second.queued;
        running = it->second.running;
        LOG_INFO("旧会话上下文让位：群 " + std::to_string(groupId) + "（上一话题的触发句 " +
                 log_text::charCount(it->second.topicLine) + "）");
        sessions.erase(it);
    }
    EngagementSession session;
    if (continuity != nullptr)
        session.contextMark = continuity->contextOf(groupId).mark();
    session.id = ++lastSessionId;
    session.queued = queued;
    session.running = running;
    session.groupId = groupId;
    session.topicLine = topicLine;
    session.startTs = now;
    session.lastActivityTs = now;
    session.lastTurnTs = now; // 开场不计 lull，节流从激活时刻起算
    sessions[groupId] = session;
    LOG_INFO("话题会话开启（" + std::string(source) + "）：群 " + std::to_string(groupId) +
             "（触发消息 " + (triggerMessageId.empty() ? "编号未知" : triggerMessageId) + "，" +
             log_text::charCount(topicLine) + "）");
}

void EngagementService::endSessionLocked(EngagementSession &session, std::int64_t now,
                                         std::string reason, bool forced,
                                         const std::string &reasonForLog)
{
    session.state = EngagementState::Ended;
    session.wanted.reset();
    session.lastCall.reset();
    session.endTs = now;
    session.endReason = forced ? "forced: " + reason : reason;
    // 会话结束不再给冷启动上冷却（2026-11-21）：再进不进由她看现场定
    LOG_INFO("话题会话结束（" + std::string(forced ? "强制" : "自然") + "）：群 " +
             std::to_string(session.groupId) + "，原因：" + (reasonForLog.empty() ? reason : reasonForLog) +
             "，保留 2 小时");
}

void EngagementService::deliverMessage(std::uint64_t groupId, const OutboundMessage &message,
                                       const std::string &correlationId)
{
    if (sender == nullptr)
        return;
    OutboundDelivery delivery;
    delivery.target = GroupMessageTarget{std::to_string(groupId)};
    delivery.message = message;
    delivery.correlation_id = correlationId;
    sender->deliver(std::move(delivery));
}

void EngagementService::emitOutbound(std::uint64_t groupId, const OutboundMessage &message,
                                     const std::string &correlationId)
{
    // 先入库后投递：回执可能很快回来，自消息行必须先在（R0.2）
    if (outboundRecorder)
        outboundRecorder(groupId, message, correlationId);
    deliverMessage(groupId, message, correlationId);
}

bool EngagementService::replyToSelf(const GroupMessageRecord &record) const
{
    if (record.replyToMessageId.empty() || store == nullptr)
        return false;
    for (const GroupMessageRecord &candidate : store->snapshot(record.groupId))
    {
        if (candidate.isSelf && !candidate.messageId.empty() &&
            candidate.messageId == record.replyToMessageId)
            return true;
    }
    return false;
}

bool EngagementService::allowNameActivationLocked(std::uint64_t groupId, std::int64_t now)
{
    NameActivations &history = nameActivationHistory[groupId];
    if (history.lastAt && now - *history.lastAt < kNameActivationMinInterval)
        return false;
    if (history.lastHour.countAt(now) >= kNameActivationHourlyCap)
        return false;
    history.lastHour.add(now);
    history.lastAt = now;
    return true;
}
