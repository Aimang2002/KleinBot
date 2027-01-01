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
constexpr int kRecallBudget = 1;                  // 上下文召回：每会话 1 次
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

// 入场轮：会话是为这一轮开的，她不加入就收场
bool isEntry(TurnReason reason)
{
    return reason == TurnReason::NameEntry || reason == TurnReason::ColdEntry;
}

} // namespace

EngagementService::EngagementService(const Live<BotIdentity> &bot, GroupContextStore *store,
                                     const Live<AffectOptions> &affectOptions,
                                     MessageSenderPort *sender,
                                     std::function<std::int64_t()> clock,
                                     GroupContinuity *continuity)
    : parts{bot, store, affectOptions, sender,
            clock ? std::move(clock) : [] { return static_cast<std::int64_t>(std::time(nullptr)); },
            continuity}
{
    // 自学习状态恢复：EMA、武装期、当日计数（只计数不限制）持久化在 engagement_cold（冷却截止列保留、写 0），
    // 重启续用（消息桶计数是实时数据，不持久化，从活流量自然回填）
    if (parts.store == nullptr)
        return;
    const std::optional<std::map<std::uint64_t, EngagementColdRow>> stored = parts.store->loadEngagementCold();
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
    const std::int64_t now = parts.clock();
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
    const std::int64_t now = parts.clock();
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
    const std::int64_t now = parts.clock();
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
    return parts.continuity != nullptr ? parts.continuity->contextOf(groupId).mark() : 0;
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
        endSessionLocked(session, parts.clock(), "入场轮没成", false);
}

void EngagementService::pump(std::int64_t now)
{
    if (parts.continuity != nullptr)
        parts.continuity->expire(now);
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
                const auto records = parts.store != nullptr ? parts.store->snapshot(groupId)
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
    if (parts.store == nullptr || !keepsColdState)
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
    parts.store->saveEngagementCold(groupId, row);
}

void EngagementService::setTools(const ToolRegistry *tools, std::vector<std::string> allowedNames)
{
    parts.tools = tools;
    parts.toolNames.clear();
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
        if (std::find(parts.toolNames.begin(), parts.toolNames.end(), name) == parts.toolNames.end())
            parts.toolNames.push_back(name);
    }
}

std::optional<TurnStart> EngagementService::takeTurn(TurnInProgress &progress)
{
    const std::uint64_t groupId = progress.groupId;
    std::lock_guard<std::mutex> lock(mutex);
    auto it = sessions.find(groupId);
    if (it == sessions.end() || !claimTurnLocked(it->second, progress))
        return std::nullopt;
    EngagementSession &session = it->second;
    const std::int64_t now = parts.clock();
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
    start.records = groupTurn.recordsOf(groupId);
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
    const std::int64_t now = parts.clock();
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

bool EngagementService::TurnInProgress::keepDigest(const std::string &digest, std::int64_t compressedUpToSeq)
{
    std::lock_guard<std::mutex> lock(service.mutex);
    EngagementSession *const session = service.currentSessionLocked(*this);
    if (session == nullptr)
        return false;
    session->digest = digest;
    session->compressedUpToSeq = compressedUpToSeq;
    return true;
}

bool EngagementService::TurnInProgress::spendRecall()
{
    std::lock_guard<std::mutex> lock(service.mutex);
    EngagementSession *const session = service.currentSessionLocked(*this);
    if (session == nullptr || session->recallUsed >= kRecallBudget)
        return false;
    session->recallUsed += 1;
    return true;
}

void EngagementService::runTurn(std::uint64_t groupId)
{
    if (parts.mainAgent == nullptr || parts.store == nullptr)
        return;
    TurnInProgress progress(*this, groupId);
    bool startOver = true;
    while (startOver)
        startOver = runTurnOnce(progress);
}

bool EngagementService::runTurnOnce(TurnInProgress &progress)
{
    const std::uint64_t groupId = progress.groupId;
    const TurnSettings settings = groupTurn.settingsFor(groupId);
    progress.contextMark = settings.contextMark;
    const std::optional<TurnStart> start = takeTurn(progress);
    if (!start)
        return false;
    TurnWindow window = groupTurn.readWindow(settings, *start);
    if (window.digestUpdated && !progress.keepDigest(window.digest, window.compressedUpToSeq))
        return false; // 会话已被结束/替换
    if (window.text.empty())
        return false;
    std::optional<TurnMaterial> material = groupTurn.prepare(settings, *start, std::move(window));
    if (!material)
        return true; // 读完材料之后被要求忘掉了：重新读一遍，从头来

    const TurnPlan plan = groupTurn.plan(settings, *start, *material);
    const TurnOutcome outcome = groupTurn.ask(settings, *start, *material, plan, progress);
    if (outcome.failed)
        return false;
    const EngagementTurn &turn = outcome.turn;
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
    const char *const decisionSource =
        start->reason == TurnReason::ColdEntry ? "engagement_cold_entry" : "engagement_turn";
    if (settings.recording)
    {
        affect::DecisionRecord decision =
            settings.policyDecides
                ? affect::makePolicyDecision(decisionSource, groupId, 0, std::string(), plan.decision,
                                             *settings.policy, plan.card)
                : affect::makeBaselineDecision(decisionSource, groupId, 0, std::string(), action);
        decisionId = parts.decisionRecorder->recordDecision(std::move(decision));
    }
    // 当场察觉（经历层 E2，ADR-028）：本轮计划 v2 写了她对上一句之后大家反应的读法，就记成上一句
    // 那次决策的反馈（source=in_the_moment）。不加调用，只归档判定器已写下的派生文字；影子期同样记
    if (!decisionId.empty() && settings.policyDecides)
    {
        if (std::optional<affect::FeedbackRecord> feedback =
                affect::inTheMomentFeedback(start->previousSpeechDecision, decisionId, plan.decision.plan))
            parts.decisionRecorder->recordFeedback(std::move(*feedback));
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
    if (!decisionId.empty() && parts.decisionRecorder != nullptr)
    {
        const bool hasText = !utils::trim(turn.text).empty();
        executionId = affect::DecisionRecorder::newExecutionId();
        affect::ExecutionRecord execution;
        execution.executionId = executionId;
        execution.decisionId = decisionId;
        execution.status = deliverPending && parts.sender != nullptr ? "queued" : "skipped";
        execution.actualText = hasText ? turn.text : std::string();
        // 可追溯（S3d，ADR-039）：按计划沉默时没请求主模型，什么也没拿到
        if (!plan.silent)
            execution.recallJson = recallJson(material->recalled, outcome.lookedUp);
        // 影子期：计划只记录、未约束她，实际动作与计划之差留给导出分析；
        // 生效期：她（L2）与计划不符时记下她实际做了什么
        if (settings.policyDecides && !plan.enforced)
            execution.deviationReason = affect::kShadowMark;
        else if (settings.policyDecides && plan.decision.plan.action != action)
            execution.deviationReason = std::string("model_override:") + action;
        if (!outcome.deviation.empty())
            execution.deviationReason +=
                (execution.deviationReason.empty() ? "" : ";") + outcome.deviation;
        parts.decisionRecorder->recordExecution(std::move(execution));
    }

    if (deliverPending)
    {
        // 关联键 = execution_id；无记录器时也要一个键，自消息 message_id 回填靠它
        const std::string correlationId =
            executionId.empty() ? utils::uniqueId("dlv") : executionId;
        const std::string spoken = utils::trim(turn.text);
        // 用语音说（send_voice）：交给与对话路径同一个 send_voice 工具合成与送达——合成失败时
        // 它给的出站就是原话文字。工具此刻不可用（语音被关、服务不可达）时按文字发出
        Tool *voiceTool = (turn.voice && parts.tools != nullptr) ? parts.tools->find(KleinSendVoiceToolName)
                                                           : nullptr;
        if (voiceTool != nullptr && voiceTool->available())
        {
            const ToolResult spokenResult = voiceTool->execute(
                nlohmann::json{{"text", spoken}}.dump(), ToolContext{0, 0, std::string(), groupId});
            for (std::size_t index = 0; index < spokenResult.outbound_messages.size(); ++index)
                groupTurn.emitOutbound(groupId, spokenResult.outbound_messages[index],
                             index == 0 ? correlationId : std::string());
        }
        else
        {
            groupTurn.emitOutbound(groupId, TextMessage{spoken}, correlationId);
        }
    }

    // 情绪基调更新（worker 调用在锁外；每 N 个发言轮一次，失败保留旧基调）——
    // 真机反馈 2026-09-18：情绪过于稳定/调节太快，需要跨轮的情绪连续性
    if (moodDue && parts.worker)
    {
        const std::string mood = utils::trim(parts.worker(
            "你是情绪观察员。根据助手的最新群聊发言，用不超过 16 个字概括她此刻的情绪基调"
            "（例：有点困但来劲／被夸了有点不好意思／认真干活中）。只输出这一句，不要解释。",
            "她最新的发言：" + latestSpeech, parts.conversationIdOf(ConversationKind::Multi, groupId)));
        std::lock_guard<std::mutex> lock(mutex);
        auto moodIt = sessions.find(groupId);
        if (!mood.empty() && moodIt != sessions.end() &&
            moodIt->second.state == EngagementState::Active &&
            moodIt->second.id == progress.sessionId &&
            // 这期间被要求忘掉了：这一句是照着旧内容说的，不留
            (parts.continuity == nullptr || parts.continuity->contextOf(groupId).mark() == settings.contextMark))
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
    const std::int64_t now = parts.clock();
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
    if (parts.continuity != nullptr)
        session.contextMark = parts.continuity->contextOf(groupId).mark();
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

bool EngagementService::replyToSelf(const GroupMessageRecord &record) const
{
    if (record.replyToMessageId.empty() || parts.store == nullptr)
        return false;
    for (const GroupMessageRecord &candidate : parts.store->snapshot(record.groupId))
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
