#include "ReflectionService.h"

#include "GroupContextStore.h"
#include "GroupLineFormat.h"
#include "../Affect/Consolidation.h"
#include "../Affect/DecisionRecorder.h"
#include "../Affect/DecisionStore.h"
#include "../Affect/FactsCard.h"
#include "../Affect/KnowledgeGuard.h"
#include "../Affect/KnowledgeLedger.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../Memory/GroupCard.h"
#include "../Port/RecallTrace.h"
#include "../utils/LocalDate.h"
#include "../utils/StepGuard.h"
#include "../utils/UniqueId.h"
#include "../utils/Utils.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <map>

namespace affect
{
namespace
{
constexpr std::int64_t kPumpIntervalSeconds = 60;
constexpr const char *kReadingSource = "self_reflection"; // 回想写下的读法在反馈表里的来源
constexpr std::size_t kScanLimit = 60; // 找经历时一页取多少条决策（游标之后）
constexpr std::size_t kExpiredCountLimit = 1000; // 数作废的经历时最多数这么多（日志写“至少”）

std::string metaKey(std::uint64_t groupId)
{
    return "affect.reflection." + std::to_string(groupId);
}

KnowledgeMeta progressRow(std::uint64_t groupId, const ReflectionProgress &progress)
{
    const nlohmann::json value = {{"cursor", progress.cursor},
                                  {"cursor_decision", progress.cursorDecision},
                                  {"last_run", progress.lastRun},
                                  {"retry_after", progress.retryAfter}};
    return {metaKey(groupId), value.dump()};
}

enum class CardWrite
{
    Written,
    Rejected, // 形状不合格、项数满了：再写一次也一样
    Failed    // 库没写进去：值得再写
};

CardWrite writeCardItem(GroupCards &cards, std::uint64_t groupId, const ReflectionGroupFact &fact, std::string &error)
{
    const GroupCards::WriteResult written = cards.write(groupId, fact.attribute, fact.value);
    error = written.error;
    if (written.ok)
        return CardWrite::Written;
    return written.storageFailed ? CardWrite::Failed : CardWrite::Rejected;
}

bool spokenExecution(const ExecutionRecord &execution)
{
    return execution.status != "skipped" && execution.status != "failed" && !execution.actualText.empty();
}

// 这些经历里已经有读法的：同一批经历重跑时不再写一份
std::set<std::string> alreadyRead(const DecisionStore &store, const std::vector<std::string> &decisionIds)
{
    std::set<std::string> read;
    for (const std::string &id : decisionIds)
        for (const FeedbackRecord &feedback : store.feedbackFor(id))
            if (feedback.source == kReadingSource)
                read.insert(id);
    return read;
}

// 程序出错，她没有机会开口：不是她的经历
bool onlyProgramError(const std::vector<ExecutionRecord> &executions)
{
    return std::none_of(executions.begin(), executions.end(), spokenExecution) &&
           std::any_of(executions.begin(), executions.end(), [](const ExecutionRecord &execution)
                       { return hasDeviationMark(execution, kProgramErrorMark); });
}

// 一次经历当时用着的认识（ADR-040）：判定器读到的（决策记录 state_json.knowledge_ids）加上表达时拿到的
//（各条执行记录 recall_json 的 before / tools，ADR-039）；去重、升序
std::vector<std::int64_t> knowledgeUsed(const DecisionRecord &decision, const std::vector<ExecutionRecord> &executions)
{
    std::set<std::int64_t> ids;
    try
    {
        const nlohmann::json state = nlohmann::json::parse(decision.stateJson);
        if (state.is_object())
            if (const auto found = state.find("knowledge_ids"); found != state.end() && found->is_array())
                for (const nlohmann::json &id : *found)
                    if (id.is_number_integer())
                        ids.insert(id.get<std::int64_t>());
    }
    catch (const std::exception &)
    {
    }
    for (const ExecutionRecord &execution : executions)
    {
        try
        {
            const nlohmann::json recall = nlohmann::json::parse(execution.recallJson);
            if (!recall.is_object())
                continue;
            for (const char *part : {"before", "tools"})
                if (const auto found = recall.find(part); found != recall.end())
                    for (const std::int64_t id : RecallTrace::fromJson(*found).knowledge)
                        ids.insert(id);
        }
        catch (const std::exception &)
        {
        }
    }
    return std::vector<std::int64_t>(ids.begin(), ids.end());
}

// 这次经历之后的现场还在不在：缓冲里最早一条的时刻不晚于它才算在（缓冲每群只留 24 小时、300 条）。
// 显式取最小值，不假定 records 的顺序
bool windowIntact(const std::vector<GroupMessageRecord> &records, std::int64_t at)
{
    if (records.empty())
        return false;
    std::int64_t earliest = records.front().timestamp;
    for (const GroupMessageRecord &record : records)
        earliest = std::min(earliest, record.timestamp);
    return earliest <= at;
}
} // namespace

bool speechShapeHeard(const std::string &value, const std::optional<std::vector<KnowledgeUtterance>> &utterances,
                      std::string &reason)
{
    if (!utterances)
    {
        reason = "不知道材料里的话是谁说的，说话形态核对不了";
        return false;
    }
    std::set<std::string> texts;       // 群友的文字消息，按消息去重
    std::set<std::uint64_t> speakers;  // 说了这些话的群友
    for (const KnowledgeUtterance &utterance : *utterances)
    {
        if (utterance.speaker == 0 || !hasWordsBesideLabels(utterance.text))
            continue;
        texts.insert(utterance.messageKey);
        speakers.insert(utterance.speaker);
    }
    if (texts.size() < ReflectionRules::kMinShapeEvidenceTexts)
    {
        reason = "材料里群友的文字消息只有 " + std::to_string(texts.size()) + " 条，不足 " +
                 std::to_string(ReflectionRules::kMinShapeEvidenceTexts) + " 条，看不出大家通常怎么说话";
        return false;
    }
    if (speakers.size() < KnowledgeGuard::kStyleMinSpeakers)
    {
        reason = "材料里的文字消息只有 " + std::to_string(speakers.size()) + " 个群友在说，不足 " +
                 std::to_string(KnowledgeGuard::kStyleMinSpeakers) + " 个，不算这个群的说话形态";
        return false;
    }
    return KnowledgeGuard::markersHeard(KnowledgeGuard::styleMarkers(value, KnowledgeGuard::MarkerSpan::Whole),
                                        utterances, reason);
}

ReflectionService::ReflectionService(DecisionStore &store, DecisionRecorder &recorder,
                                     KnowledgeLedger &ledger, const GroupContextStore *groups,
                                     const Live<AffectOptions> &affectOptions,
                                     const Live<BotIdentity> &bot, TargetResolver resolver,
                                     std::function<std::int64_t()> clock)
    : store(store), recorder(recorder), ledger(ledger), groups(groups), affectOptions(affectOptions),
      botIdentity(bot), resolver(std::move(resolver)),
      clock(clock ? std::move(clock)
                  : std::function<std::int64_t()>([] { return static_cast<std::int64_t>(std::time(nullptr)); }))
{
}

ReflectionService::~ReflectionService()
{
    shutdown();
}

bool ReflectionService::enabled() const
{
    return affectOptions.get()->enabled;
}

void ReflectionService::start()
{
    std::lock_guard<std::mutex> lock(queueMutex);
    if (started || stopping)
        return;
    started = true;
    worker = std::thread([this] { workerLoop(); });
}

void ReflectionService::shutdown()
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping)
            return;
        stopping = true;
        queue.clear();
        queued.clear();
    }
    queueChanged.notify_all();
    if (worker.joinable())
        worker.join();
}

void ReflectionService::workerLoop()
{
    StepGuard guard("回想线程"); // 一个任务出异常只跳过这一个，之后的收尾照做
    for (;;)
    {
        Job job;
        {
            std::unique_lock<std::mutex> lock(queueMutex);
            queueChanged.wait(lock, [this] { return stopping || !queue.empty(); });
            if (stopping)
                return;
            job = queue.front();
            queue.pop_front();
        }
        if (job.consolidate)
        {
            guard.run("整理", [&] { proposeNow(); });
            std::lock_guard<std::mutex> lock(queueMutex);
            consolidateQueued = false;
            continue;
        }
        if (job.replay)
        {
            // 补一条学习积压（ADR-037）；补上了且还有到点的，接着排下一条
            bool more = false;
            guard.run("补学习积压", [&] {
                const ReflectionReport report = replayDue();
                more = report.skipped.empty() && backlog != nullptr && backlog->hasDue(kBacklogKind);
            });
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                replayQueued = false;
            }
            if (more)
                enqueueReplay();
            continue;
        }
        guard.run("回想群 " + std::to_string(job.groupId), [&] { runNow(job.groupId, job.manual); });
        std::lock_guard<std::mutex> lock(queueMutex);
        queued.erase(job.groupId);
    }
}

ReflectionService::QueueState ReflectionService::enqueue(std::uint64_t groupId, bool manual)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping)
            return QueueState::Stopped;
        if (queued.count(groupId) != 0)
        {
            // 已排队：手动触发只把那一次升级成手动（不受间隔、批量与退避限制）。queued 里有、队列里没有 =
            // 工作线程已取走、正在回想（回想完才从 queued 里删）
            bool waiting = false;
            for (Job &job : queue)
                if (job.groupId == groupId)
                {
                    job.manual = job.manual || manual;
                    waiting = true;
                }
            return waiting ? QueueState::Waiting : QueueState::Running;
        }
        queued.insert(groupId);
        queue.push_back({groupId, manual});
    }
    queueChanged.notify_one();
    return QueueState::Added;
}

void ReflectionService::enqueueReplay()
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping || replayQueued)
            return;
        replayQueued = true;
        queue.push_back({0, false, true});
    }
    queueChanged.notify_one();
}

void ReflectionService::pump(std::int64_t now)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping || !started)
            return;
    }
    if (now - lastPump < kPumpIntervalSeconds)
        return;
    lastPump = now;
    for (const std::uint64_t groupId : dueGroups(now))
        enqueue(groupId, false);
    // 学习积压（ADR-037）：丢掉存满 7 天的；有到点该重发的就排一次补积压（一次一条，补上了接着补）
    if (backlog != nullptr && enabled())
    {
        backlog->expire();
        if (backlog->hasDue(kBacklogKind))
            enqueueReplay();
    }
}

ReflectionRequest ReflectionService::requestNow(std::uint64_t groupId)
{
    ReflectionRequest request;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        request.unavailable = stopping;
    }
    if (request.unavailable || !enabled() || !ledger.open())
    {
        request.unavailable = true;
        return request;
    }
    std::vector<std::uint64_t> candidates;
    if (groupId != 0)
        candidates.push_back(groupId);
    else
        candidates = store.decisionGroups();
    const std::int64_t now = clock();
    for (const std::uint64_t candidate : candidates)
    {
        // 已排队或正在回想的群先如实计数，不看有没有经历（正在回想时游标还没前移，经历看起来仍是
        // 待回想的）；其余的群与自动调度同一判据：游标套 24 小时地板后还有后续窗口已关闭的决策
        if (!isQueued(candidate))
        {
            const ForgetGate::Mark mark = forgetGate.mark();
            ReflectionProgress progress = loadProgress(candidate);
            floorCursor(candidate, progress, now, mark);
            ReflectionProgress scanned;
            if (pendingExperiences(candidate, progress, now, 1, scanned).empty())
                continue;
        }
        switch (enqueue(candidate, true)) // 已在队列里的那一次升级成手动
        {
        case QueueState::Added:
            ++request.scheduled;
            break;
        case QueueState::Waiting:
            ++request.waiting;
            break;
        case QueueState::Running:
            ++request.running;
            break;
        case QueueState::Stopped:
            request.unavailable = true;
            return request;
        }
    }
    return request;
}

bool ReflectionService::isQueued(std::uint64_t groupId) const
{
    std::lock_guard<std::mutex> lock(queueMutex);
    return queued.count(groupId) != 0;
}

ReflectionProgress ReflectionService::loadProgress(std::uint64_t groupId) const
{
    {
        std::lock_guard<std::mutex> lock(progressMutex);
        if (const auto unsaved = unsavedProgress.find(groupId); unsaved != unsavedProgress.end())
            return unsaved->second;
    }
    ReflectionProgress progress;
    const std::string raw = ledger.readMeta(metaKey(groupId));
    if (raw.empty())
        return progress;
    try
    {
        const nlohmann::json value = nlohmann::json::parse(raw);
        if (value.is_object())
        {
            progress.cursor = value.value("cursor", std::int64_t{0});
            // 旧进度没有这个字段：空 = cursor 那一秒的都看过了（与加字段之前的 created_at > cursor 一致）
            progress.cursorDecision = value.value("cursor_decision", std::string());
            progress.lastRun = value.value("last_run", std::int64_t{0});
            // 旧进度里的 day / runs_today（当日次数，2026-11-29 起不用）忽略
            progress.retryAfter = value.value("retry_after", std::int64_t{0});
        }
    }
    catch (const std::exception &)
    {
        LOG_WARNING("回想：群 " + std::to_string(groupId) + " 的进度记录不可读，按从头算");
    }
    return progress;
}

void ReflectionService::saveProgress(std::uint64_t groupId, const ReflectionProgress &progress)
{
    const KnowledgeMeta row = progressRow(groupId, progress);
    rememberProgress(groupId, progress, ledger.writeMeta(row.key, row.value));
}

void ReflectionService::rememberProgress(std::uint64_t groupId, const ReflectionProgress &progress, bool saved)
{
    std::lock_guard<std::mutex> lock(progressMutex);
    if (saved)
        unsavedProgress.erase(groupId);
    else
        unsavedProgress[groupId] = progress;
}

ReflectionProgress ReflectionService::progressOf(std::uint64_t groupId) const
{
    return loadProgress(groupId);
}

// 游标地板：不早于 24 小时前（群缓冲的保留期）。更早的决策没有现场可看，也不该让第一次回想从头翻旧账。
// 地板高于游标时，游标那一秒的决策号随之作废（地板那一秒按“都看过了”算）。地板推过的决策就是没来得及
// 回想的经历：记一条 WARNING 并存下推进后的进度，下次地板再前移时它们已在游标之前，不会重复记
void ReflectionService::floorCursor(std::uint64_t groupId, ReflectionProgress &progress, std::int64_t now,
                                    ForgetGate::Mark mark)
{
    const std::int64_t floor = now - ReflectionRules::kLookbackSeconds;
    if (progress.cursor >= floor)
        return;
    const std::vector<DecisionRecord> decisions =
        store.decisionsForGroup(groupId, progress.cursor, floor, kExpiredCountLimit, progress.cursorDecision);
    const auto expired = static_cast<std::size_t>(
        std::count_if(decisions.begin(), decisions.end(), [this](const DecisionRecord &decision)
                      { return !onlyProgramError(store.executionsFor(decision.decisionId)); }));
    progress.cursor = floor;
    progress.cursorDecision.clear();
    if (expired == 0)
        return;
    LOG_WARNING("回想：群 " + std::to_string(groupId) + " 有 " +
                (expired >= kExpiredCountLimit ? "至少 " : std::string()) + std::to_string(expired) +
                " 次经历超过 24 小时没回想，作废");
    // 读进度之后这个群被忘掉了：游标已经在更后面，不能拿旧的盖回去
    forgetGate.writeUnlessForgotten(groupId, mark, [&] { saveProgress(groupId, progress); });
}

std::vector<ReflectionExperience> ReflectionService::pendingExperiences(
    std::uint64_t groupId, const ReflectionProgress &from, std::int64_t now, std::size_t limit,
    ReflectionProgress &scanned) const
{
    std::vector<ReflectionExperience> experiences;
    scanned.cursor = from.cursor;
    scanned.cursorDecision = from.cursorDecision;
    const std::int64_t until = now - ReflectionRules::kAftermathSeconds;
    if (limit == 0 || until < from.cursor || (until == from.cursor && from.cursorDecision.empty()))
        return experiences;
    // 程序出错的记录不算经历，一整页都是它们时接着往后找
    std::vector<DecisionRecord> page;
    do
    {
        page = store.decisionsForGroup(groupId, scanned.cursor, until, kScanLimit, scanned.cursorDecision);
        for (const DecisionRecord &decision : page)
        {
            scanned.cursor = decision.createdAt;
            scanned.cursorDecision = decision.decisionId;
            const std::vector<ExecutionRecord> executions = store.executionsFor(decision.decisionId);
            if (onlyProgramError(executions))
                continue;
            // 每个动作都是经历（2026-11-21 部署者定规）：开口、沉默、离场都回想
            const auto spoken = std::find_if(executions.begin(), executions.end(), spokenExecution);
            ReflectionExperience experience;
            experience.decisionId = decision.decisionId;
            experience.spoke = spoken != executions.end();
            experience.at = experience.spoke && spoken->createdAt != 0 ? spoken->createdAt : decision.createdAt;
            experience.action = decision.plan.action;
            experience.shadow = std::any_of(executions.begin(), executions.end(),
                                            [](const ExecutionRecord &execution)
                                            { return hasDeviationMark(execution, kShadowMark); });
            experience.timeText = groupClock(experience.at);
            experience.source = decision.source;
            if (decision.plan.isV2())
            {
                experience.occasion = decision.plan.occasion;
                experience.move = decision.plan.move;
            }
            if (experience.spoke)
                experience.spoken = spoken->actualText;
            experience.knowledgeIds = knowledgeUsed(decision, executions);
            for (const FeedbackRecord &feedback : store.feedbackFor(decision.decisionId))
            {
                try
                {
                    const nlohmann::json evidence = nlohmann::json::parse(feedback.evidenceJson);
                    const std::string reading = evidence.is_object() ? evidence.value("reading", "") : "";
                    if (!reading.empty())
                        experience.readings.emplace_back(feedback.feedbackId, reading);
                }
                catch (const std::exception &)
                {
                }
            }
            experiences.push_back(std::move(experience));
            if (experiences.size() >= limit)
                break;
        }
    } while (page.size() == kScanLimit && experiences.size() < limit);
    return experiences;
}

std::vector<std::uint64_t> ReflectionService::dueGroups(std::int64_t now)
{
    std::vector<std::uint64_t> due;
    if (!enabled() || !ledger.open())
        return due;
    for (const std::uint64_t groupId : store.decisionGroups())
    {
        const ForgetGate::Mark mark = forgetGate.mark();
        ReflectionProgress progress = loadProgress(groupId);
        // 地板先推：过期的经历即使在退避中也要如实作废、记下
        floorCursor(groupId, progress, now, mark);
        if (now < progress.retryAfter)
            continue; // 上次模型没返回：退避中
        if (now - progress.lastRun < ReflectionRules::kMinGapSeconds)
            continue;
        ReflectionProgress scanned;
        const std::vector<ReflectionExperience> pending =
            pendingExperiences(groupId, progress, now, ReflectionRules::kExperiencesPerRun, scanned);
        if (pending.empty())
            continue; // 没有经历 = 游标之后没有后续窗口已关闭的决策，或只有程序出错的那些
        // 按积压：攒够一批，或最早一次已等满
        if (pending.size() >= ReflectionRules::kExperiencesPerRun ||
            now - pending.front().at >= ReflectionRules::kMaxWaitSeconds)
            due.push_back(groupId);
    }
    return due;
}

ReflectionReport ReflectionService::runNow(std::uint64_t groupId, bool manual)
{
    ReflectionReport report;
    if (!enabled())
    {
        report.skipped = "affect 关着";
        return report;
    }
    if (!ledger.open())
    {
        report.skipped = "账本打不开";
        return report;
    }
    const std::int64_t now = clock();
    const ForgetGate::Mark mark = forgetGate.mark(); // 先于读进度与材料：之后被忘掉就作废
    ReflectionProgress progress = loadProgress(groupId);
    floorCursor(groupId, progress, now, mark);
    ReflectionProgress scanned;
    std::vector<ReflectionExperience> experiences =
        pendingExperiences(groupId, progress, now, ReflectionRules::kExperiencesPerRun, scanned);
    if (experiences.empty())
    {
        report.skipped = "没有待回想的经历";
        return report;
    }

    // ---- 装配材料（全部在内存里）----
    const auto bot = botIdentity.get();
    BotIdentity identity = *bot;
    ReflectionInput input;
    input.groupId = groupId;
    input.botName = identity.name;
    input.soul = soulSource ? soulSource() : std::string();
    input.deployerFacts = factsSource ? factsSource() : std::string();
    input.sceneNote = sceneFactsNote(static_cast<std::time_t>(now));

    std::vector<GroupMessageRecord> records = groups != nullptr ? groups->snapshot(groupId)
                                                                 : std::vector<GroupMessageRecord>();
    const GroupReplyIndex replies(records);
    std::map<std::uint64_t, std::string> people; // 材料里出现过的群友（不含她自己）
    std::vector<std::string> material;           // 全部现场原文：挡照抄用
    std::set<std::uint64_t> presentUsers;
    // 群友说的话带说话人（说话方式与说话形态的证据，ADR-044）：同一条消息会出现在几次经历的现场里，按消息只记一次
    std::vector<KnowledgeUtterance> utterances;
    std::set<std::string> heard;
    const auto hear = [&utterances, &heard](const GroupMessageRecord &record)
    {
        if (record.isSelf || record.userId == 0)
            return;
        const std::string key = record.seq != 0 ? "seq:" + std::to_string(record.seq) : "id:" + record.messageId;
        if (heard.insert(key).second)
            utterances.push_back({key, record.userId, record.text});
    };
    std::int64_t shownUpTo = 0;                  // 经历现场覆盖到的时刻
    std::set<std::string> selfMessageIds;        // 她说过的话的消息号：认“引用她的话”用
    for (const GroupMessageRecord &record : records)
    {
        if (identity.managerId != 0 && record.userId == identity.managerId && !record.isSelf)
            input.managerNickname = record.nickname;
        if (record.isSelf && !record.messageId.empty())
            selfMessageIds.insert(record.messageId);
    }
    for (ReflectionExperience &experience : experiences)
    {
        // 沉默的代价（ADR-040）：她没开口的经历，后续窗口里有几条消息是冲着她来的。只数，不判断好坏；
        // 数的是窗口里的全部消息，不受下面“至多带 30 条现场”的限制
        // 现场还在不在：缓冲里最早一条不晚于这次经历的时刻才算在。缓冲非空但只剩很久之后的消息时，
        // 窗口其实已经滚掉了，数出来的 0 不是“没有人找她”
        if (!experience.spoke && windowIntact(records, experience.at))
        {
            experience.afterKnown = true;
            for (const GroupMessageRecord &record : records)
            {
                if (record.isSelf || record.timestamp <= experience.at ||
                    record.timestamp > experience.at + ReflectionRules::kAftermathSeconds)
                    continue;
                if (record.mentionsBot ||
                    (!record.replyToMessageId.empty() && selfMessageIds.count(record.replyToMessageId) != 0))
                    ++experience.calledAfter;
            }
        }
        std::size_t taken = 0;
        for (const GroupMessageRecord &record : records)
        {
            if (record.timestamp <= experience.at)
                continue;
            if (taken >= ReflectionRules::kAftermathMessages)
                break;
            experience.aftermath.push_back({formatGroupLine(identity, record, replies), record.text});
            material.push_back(record.text);
            hear(record);
            shownUpTo = std::max(shownUpTo, record.timestamp);
            if (!record.isSelf && record.userId != 0)
            {
                people[record.userId] = record.nickname;
                presentUsers.insert(record.userId);
            }
            ++taken;
        }
        shownUpTo = std::max(shownUpTo, experience.at);
    }
    // 她没参与的一段群聊：经历现场之后、不是她说的，最近的至多 60 条
    std::vector<const GroupMessageRecord *> bystander;
    for (const GroupMessageRecord &record : records)
        if (record.timestamp > shownUpTo && !record.isSelf)
            bystander.push_back(&record);
    if (bystander.size() > ReflectionRules::kBystanderMessages)
        bystander.erase(bystander.begin(),
                        bystander.begin() + static_cast<std::ptrdiff_t>(bystander.size() -
                                                                        ReflectionRules::kBystanderMessages));
    for (const GroupMessageRecord *record : bystander)
    {
        input.bystander.push_back({formatGroupLine(identity, *record, replies), record->text});
        material.push_back(record->text);
        hear(*record);
        if (record->userId != 0)
        {
            people[record->userId] = record->nickname;
            presentUsers.insert(record->userId);
        }
    }
    for (const auto &[userId, nickname] : people)
        input.people.push_back({userId, nickname});
    for (const RecalledKnowledge &item : ledger.recallPool(groupId))
    {
        input.knowledge.push_back({item.entry.id, item.entry.kind, item.entry.scopeGroup,
                                   item.entry.scopeUser, item.entry.text, item.teaching,
                                   item.entry.strength, item.held, item.failed});
    }
    // 当时用着的认识只留下现在还列得出来的（后来放下、撤回的她看不到正文，没法检验）；
    // 教导的照样列着（她知道当时带着它），检验时由账本挡下
    std::map<std::string, std::vector<std::int64_t>> used;
    for (ReflectionExperience &experience : experiences)
    {
        std::vector<std::int64_t> listed;
        for (const std::int64_t id : experience.knowledgeIds)
            if (std::any_of(input.knowledge.begin(), input.knowledge.end(),
                            [id](const ReflectionKnowledge &item) { return item.id == id; }))
                listed.push_back(id);
        experience.knowledgeIds = std::move(listed);
        if (!experience.knowledgeIds.empty())
            used[experience.decisionId] = experience.knowledgeIds;
    }
    if (groupCards != nullptr)
    {
        for (const GroupCardItem &item : groupCards->load(groupId))
            input.groupCard.emplace_back(item.attribute, item.value);
        input.groupCardNamesElsewhere = groupCards->namesElsewhere(groupId); // S3c：跨群统一项名
    }
    std::vector<std::string> nicknames; // 行为与群卡里都不写在场的人（ADR-035 / ADR-036）
    for (const auto &[userId, nickname] : people)
        nicknames.push_back(nickname);
    std::vector<std::string> decisionIds;
    for (const ReflectionExperience &experience : experiences)
        decisionIds.push_back(experience.decisionId);
    input.experiences = experiences;
    report.experiences = experiences.size();

    // ---- 调模型（锁外）----
    const Target target = resolver ? resolver(groupId) : Target{};
    report.modelLabel = target.modelLabel;
    if (!target.worker)
    {
        report.skipped = "模型未接入";
        return report;
    }
    Prepared prepared;
    prepared.systemPrompt = reflectionSystemPrompt();
    prepared.userPrompt = reflectionUserPrompt(input);
    prepared.decisionIds = decisionIds;
    prepared.material = material;
    prepared.utterances = std::move(utterances);
    prepared.nicknames = nicknames;
    prepared.presentUsers = presentUsers;
    prepared.experiences = experiences.size();
    prepared.used = std::move(used);
    const std::string raw = ask(groupId, target, prepared, report);
    const bool settled = forgetGate.writeUnlessForgotten(
        groupId, mark, [&] { settle(groupId, raw, prepared, progress, scanned, now, manual, report); });
    if (!settled)
        dropForgotten(groupId, report);
    return report;
}

void ReflectionService::settle(std::uint64_t groupId, const std::string &raw, Prepared &prepared,
                               ReflectionProgress progress, const ReflectionProgress &scanned, std::int64_t now,
                               bool manual, ReflectionReport &report)
{
    if (raw.empty())
    {
        report.skipped = "模型没有返回";
        storeForLater(groupId, prepared, progress, scanned, now, report);
        return;
    }
    const ReflectionOutput unwritten = apply(groupId, raw, prepared, report);
    if (!unwritten.empty())
    {
        report.skipped = "结果没写进去";
        prepared.answer = reflectionOutputJson(unwritten);
        prepared.answeredBy = report.modelLabel;
        storeForLater(groupId, prepared, progress, scanned, now, report);
        return;
    }

    // ---- 进度 ----
    progress.lastRun = now;
    progress.retryAfter = 0;
    // 游标推到这次看过的最后一条决策：同一秒里号更大的决策留给下一次
    progress.cursor = scanned.cursor;
    progress.cursorDecision = scanned.cursorDecision;
    saveProgress(groupId, progress);

    LOG_INFO("回想：群 " + std::to_string(groupId) + " 运行 " + report.runId + "（" +
             (manual ? "手动" : "自动") + "，" + report.modelLabel + "，" + std::to_string(report.latencyMs) +
             " ms）：经历 " + std::to_string(report.experiences) + " 次，读法 " +
             std::to_string(report.readings) + " 条，检验 " + std::to_string(report.checked) + " 条，账本写入 " +
             std::to_string(report.written) + " 条，群卡写入 " + std::to_string(report.cardWritten) + " 项，挡掉 " +
             std::to_string(report.rejected) + " 条");
    if (backlog != nullptr)
        backlog->recovered(); // 学习调用成功一次 = 模型恢复了：积压全部重新排上（ADR-037）
}

// 存进积压就归积压管，游标照常前移；存不进（或没接积压）这次不算，游标不动，退避 30 分钟再自动试（手动不受限）
void ReflectionService::storeForLater(std::uint64_t groupId, const Prepared &prepared, ReflectionProgress progress,
                                      const ReflectionProgress &scanned, std::int64_t now, ReflectionReport &report)
{
    const bool answered = !prepared.answer.empty();
    const std::string head = "回想：群 " + std::to_string(groupId) +
                             (answered ? " 的结果没全写进库（" : " 模型没有返回（") + report.modelLabel + "，" +
                             std::to_string(report.latencyMs) + " ms），";
    if (backlog != nullptr)
        report.backlogId = backlog->store(kBacklogKind, groupId, prepared.systemPrompt, prepared.userPrompt,
                                          contextJson(prepared));
    if (report.backlogId != 0)
    {
        const std::string number = "（#" + std::to_string(report.backlogId) + "），" +
                                   std::to_string(LearningBacklogRules::kRetryIntervalSeconds / 60) + " 分钟后";
        LOG_WARNING(head + (answered ? "没写进去的部分存进积压" + number + "补写"
                                     : "这次的请求原样存进积压" + number + "重发"));
        progress.cursor = scanned.cursor;
        progress.cursorDecision = scanned.cursorDecision;
        if (answered)
            progress.lastRun = now;
    }
    else
    {
        LOG_WARNING(head + "这次不算，30 分钟后再试");
        progress.retryAfter = now + ReflectionRules::kRetrySeconds;
    }
    saveProgress(groupId, progress);
}

void ReflectionService::dropForgotten(std::uint64_t groupId, ReflectionReport &report)
{
    report.skipped = "这个群在回想期间被忘掉了";
    LOG_INFO("回想：群 " + std::to_string(groupId) + " 在回想期间被忘掉了，结果作废");
}

GroupForgetResult ReflectionService::forgetGroup(std::uint64_t groupId)
{
    return forgetGate.forget(groupId,
                             [&]
                             {
                                 GroupForgetResult result;
                                 result.knowledge = forgetKnowledge(groupId);
                                 result.backlog =
                                     backlog != nullptr ? backlog->clearOwner(kBacklogKind, groupId) : 0;
                                 result.cardOff = groupCards != nullptr && !groupCards->enabled();
                                 result.card = groupCards != nullptr ? groupCards->clear(groupId) : 0;
                                 return result;
                             });
}

// 游标越过此刻，和删条目在同一个事务里：之前的群聊还在缓冲里，不越过的话下一次回想又会学回来
std::optional<std::size_t> ReflectionService::forgetKnowledge(std::uint64_t groupId)
{
    ReflectionProgress progress = loadProgress(groupId);
    progress.cursor = std::max(progress.cursor, clock());
    progress.cursorDecision.clear();
    const std::optional<std::size_t> removed = ledger.forgetGroup(groupId, progressRow(groupId, progress));
    rememberProgress(groupId, progress, removed.has_value());
    return removed;
}

ReflectionReport ReflectionService::replayDue()
{
    ReflectionReport report;
    if (backlog == nullptr)
    {
        report.skipped = "没接积压";
        return report;
    }
    if (!enabled())
    {
        report.skipped = "affect 关着";
        return report;
    }
    if (!ledger.open())
    {
        report.skipped = "账本打不开";
        return report;
    }
    const ForgetGate::Mark mark = forgetGate.mark(); // 先于读积压：读到之后被忘掉就作废
    const std::optional<LearningBacklogEntry> entry = backlog->due(kBacklogKind);
    if (!entry)
    {
        report.skipped = "没有到点的积压";
        return report;
    }
    report.backlogId = entry->id;
    const std::uint64_t groupId = entry->owner;
    Prepared prepared;
    const auto unsaved = unsavedContexts.find(entry->id);
    if (!fromContextJson(unsaved != unsavedContexts.end() ? unsaved->second : entry->contextJson, prepared))
    {
        LOG_WARNING("回想：积压 #" + std::to_string(entry->id) + " 的上下文不可读，丢弃");
        backlog->done(entry->id);
        report.skipped = "积压不可读";
        return report;
    }
    // 原样重发存下的那份请求（ADR-037）：不再读群聊缓冲，上下文（经历编号、群聊原文、在场的人）也用存下的
    prepared.systemPrompt = entry->systemPrompt;
    prepared.userPrompt = entry->userPrompt;
    report.experiences = prepared.experiences;
    std::string raw = prepared.answer; // 模型上次已经回了、只是没写进去：不再问
    if (raw.empty())
    {
        const Target target = resolver ? resolver(groupId) : Target{};
        report.modelLabel = target.modelLabel;
        if (!target.worker)
        {
            report.skipped = "模型未接入";
            return report;
        }
        raw = ask(groupId, target, prepared, report);
    }
    else
    {
        report.modelLabel = prepared.answeredBy;
    }
    const bool settled = forgetGate.writeUnlessForgotten(
        groupId, mark, [&] { settleReplay(*entry, raw, prepared, report); });
    if (!settled)
        dropForgotten(groupId, report);
    return report;
}

void ReflectionService::settleReplay(const LearningBacklogEntry &entry, const std::string &raw, Prepared &prepared,
                                     ReflectionReport &report)
{
    const std::string head = "回想：群 " + std::to_string(entry.owner) + " 积压 #" + std::to_string(entry.id);
    const auto retryLater = [&](const std::string &what)
    {
        const LearningBacklogEntry after = backlog->failedAgain(entry.id);
        if (after.id != 0)
            LOG_WARNING(head + " " + what + "（" + report.modelLabel + "，" + std::to_string(report.latencyMs) +
                        " ms，连续第 " + std::to_string(after.failures) + " 次），" +
                        (after.retryAfter != 0 ? std::to_string(LearningBacklogRules::kRetryIntervalSeconds / 60) +
                                                     " 分钟后再试"
                                               : std::string("重试用完，等模型恢复后再补；存满 7 天丢弃")));
    };
    if (raw.empty())
    {
        report.skipped = "模型没有返回";
        retryLater("重发没成");
        return;
    }
    const ReflectionOutput unwritten = apply(entry.owner, raw, prepared, report);
    // 都写成了才删原件。没删成也留着回答（里面什么都不剩）：下次只补删，不重问、不重写
    if (!unwritten.empty() || !backlog->done(entry.id))
    {
        report.skipped = "结果没写进去";
        prepared.answer = reflectionOutputJson(unwritten);
        prepared.answeredBy = report.modelLabel;
        const std::string context = contextJson(prepared);
        if (backlog->updateContext(entry.id, context))
            unsavedContexts.erase(entry.id);
        else
            unsavedContexts[entry.id] = context;
        retryLater("的结果没全写进库");
        return;
    }
    unsavedContexts.erase(entry.id);
    LOG_INFO(head + " 补上了（" + report.modelLabel + "，" + std::to_string(report.latencyMs) + " ms）：经历 " +
             std::to_string(report.experiences) + " 次，读法 " + std::to_string(report.readings) + " 条，检验 " +
             std::to_string(report.checked) + " 条，账本写入 " + std::to_string(report.written) + " 条，群卡写入 " +
             std::to_string(report.cardWritten) + " 项，挡掉 " + std::to_string(report.rejected) + " 条");
    if (report.ran)
        backlog->recovered(); // 只补写、没问模型的那次说明不了模型恢复了
}

std::string ReflectionService::ask(std::uint64_t groupId, const Target &target, const Prepared &prepared,
                                   ReflectionReport &report)
{
    const auto started = std::chrono::steady_clock::now();
    std::string raw;
    try
    {
        const Answer answer = target.worker(prepared.systemPrompt, prepared.userPrompt, "回想");
        raw = answer.text;
        if (!answer.modelLabel.empty())
            report.modelLabel = answer.modelLabel; // 换过模型时记实际回答的那个（ADR-037）
    }
    catch (const std::exception &exception)
    {
        LOG_WARNING("回想：群 " + std::to_string(groupId) + " 模型调用异常：" + log_text::reasonOf(exception));
        raw.clear();
    }
    report.latencyMs = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - started)
                                             .count());
    report.ran = true;
    return raw;
}

ReflectionOutput ReflectionService::apply(std::uint64_t groupId, const std::string &raw, const Prepared &prepared,
                                          ReflectionReport &report)
{
    ReflectionOutput unwritten;
    report.runId = utils::uniqueId("reflect");
    const std::vector<std::string> &decisionIds = prepared.decisionIds;
    const std::vector<std::string> &material = prepared.material;
    const std::vector<std::string> &nicknames = prepared.nicknames;

    std::string error;
    std::optional<ReflectionOutput> output = parseReflection(raw, error);
    if (!output)
    {
        // 模型给了东西但不可用：记日志，这几次经历不再重看（否则会卡在同一批上）
        LOG_WARNING("回想：群 " + std::to_string(groupId) + " 输出不可用（" + error + "），经历 " +
                    std::to_string(prepared.experiences) + " 次跳过");
        output = ReflectionOutput{};
    }

    // 结果写成了、游标却没推过去（进度没写进库就重启，或群卡与积压都写不进）时，同一批经历会再回想一遍：
    // 已经有的读法与检验不再记，不然一次经历会把强度改两遍
    // ---- 读法 → 反馈 ----
    const std::set<std::string> read = alreadyRead(store, decisionIds);
    for (const ReflectionReading &reading : output->readings)
    {
        std::string reason;
        if (!checkReading(reading, decisionIds, material, reason))
        {
            ++report.rejected;
            LOG_INFO("回想：群 " + std::to_string(groupId) + " 一条读法没收（" + reason + "）");
            continue;
        }
        if (read.count(reading.decisionId) != 0)
            continue;
        FeedbackRecord feedback;
        feedback.decisionId = reading.decisionId;
        feedback.source = kReadingSource;
        feedback.status = "known";
        feedback.confidence = reading.confidence;
        feedback.evidenceJson = nlohmann::json{{"reading", reading.reading},
                                               {"polarity", reading.polarity},
                                               {"run_id", report.runId},
                                               {"model", report.modelLabel}}
                                    .dump();
        if (recorder.recordFeedback(std::move(feedback)))
            ++report.readings;
        else
            unwritten.readings.push_back(reading);
    }

    // ---- 说话方式一次至多新增 kMaxStyleAddsPerRun 条（ADR-044）：多出的丢弃，计入挡掉 ----
    {
        std::size_t styleAdds = 0;
        std::size_t dropped = 0;
        std::vector<KnowledgeChange> kept;
        for (KnowledgeChange &change : output->changes)
        {
            if (change.op == "add" && change.kind == "style" && ++styleAdds > ReflectionRules::kMaxStyleAddsPerRun)
            {
                ++dropped;
                continue;
            }
            kept.push_back(std::move(change));
        }
        output->changes = std::move(kept);
        if (dropped != 0)
        {
            report.rejected += dropped;
            LOG_INFO("回想：群 " + std::to_string(groupId) + " 说话方式一次至多新增 " +
                     std::to_string(ReflectionRules::kMaxStyleAddsPerRun) + " 条，多出的 " + std::to_string(dropped) +
                     " 条没收");
        }
    }

    // ---- 检验与认识的增改 → 账本（同一次运行、同一个事务）----
    // 检验排在前面：同一条既检验不成立、又被她改写或放下时，先记检验，改写、放下的结果是最后的状态
    std::vector<KnowledgeChange> changes;
    std::set<std::pair<std::int64_t, std::string>> checkedPairs; // 一次经历对一条认识只算一次
    for (const ReflectionCheck &check : output->checks)
    {
        std::string reason;
        if (!checkCheck(check, prepared.used, reason))
        {
            ++report.rejected;
            LOG_INFO("回想：群 " + std::to_string(groupId) + " 一条检验没收（" + reason + "）");
            continue;
        }
        if (check.result == "n/a" || !checkedPairs.insert({check.id, check.decisionId}).second)
            continue; // 用不上、看不出的不记；重复的只算第一条
        if (ledger.alreadyChecked(check.id, check.decisionId))
            continue;
        KnowledgeChange change;
        change.op = check.result == "held" ? "confirm" : "contradict";
        change.targetId = check.id;
        change.evidence.push_back("decision:" + check.decisionId);
        changes.push_back(std::move(change));
    }
    const std::size_t checkCount = changes.size();
    changes.insert(changes.end(), output->changes.begin(), output->changes.end());
    if (!changes.empty())
    {
        for (std::size_t index = checkCount; index < changes.size(); ++index)
        {
            KnowledgeChange &change = changes[index];
            // 只有新增要 key；改写、放下没写编号的由账本挡下，不拿正文去碰旧条目的 key
            if (change.op == "add" && change.key.empty())
                change.key = reflectionKey(change.text);
            if (change.evidence.empty())
            {
                // 没写依据就按这次看的经历算：改动确实出自它们
                for (const std::string &id : decisionIds)
                    change.evidence.push_back("decision:" + id);
            }
        }
        KnowledgeRunContext context;
        context.origin = "reflection";
        context.groupId = groupId;
        context.presentUsers = prepared.presentUsers;
        context.material = material;
        context.utterances = prepared.utterances;
        context.presentNicknames = nicknames;
        context.evidenceExists = evidenceCheckerFor(store);
        context.runId = report.runId;
        context.note = {{"by", "reflection"}, {"model", report.modelLabel}};
        const KnowledgeRunResult result = ledger.apply(changes, context);
        if (!result.ok)
        {
            LOG_WARNING("回想：群 " + std::to_string(groupId) + " 账本写入失败：" + result.error);
            unwritten.checks = output->checks;
            unwritten.changes = output->changes;
        }
        for (const std::string &applied : result.applied)
            ++(applied == "confirm" || applied == "contradict" ? report.checked : report.written);
        report.rejected += result.rejected.size();
    }

    // ---- 群卡（ADR-036）：关于这个群的事实；形状护栏在 GroupCards::write，这里多挡照抄与点名。
    // 没接群卡或长期记忆关着：模型给了也不写、不算挡掉 ----
    if (groupCards != nullptr && groupCards->enabled())
    {
        for (const ReflectionGroupFact &fact : output->groupCard)
        {
            std::string reason;
            // 说话形态（ADR-044）另要有足够的证据（材料够不够、几个人在用）；不通过的整项不写，已有的值不动
            //（不替它删词改写，原因写在 reason 里）
            const bool heard = !isSpeechShapeAttribute(fact.attribute) ||
                               speechShapeHeard(fact.value, prepared.utterances, reason);
            if (heard && utils::quotesMaterial(fact.attribute + fact.value, material))
                reason = "照抄了群聊原文";
            else if (heard && KnowledgeGuard::mentionsNickname(fact.attribute + fact.value, nicknames))
                reason = "写了在场的人";
            if (reason.empty())
            {
                const CardWrite written = writeCardItem(*groupCards, groupId, fact, reason);
                if (written == CardWrite::Written)
                {
                    ++report.cardWritten;
                    continue;
                }
                if (written == CardWrite::Failed)
                {
                    LOG_WARNING("回想：群 " + std::to_string(groupId) + " 群卡一项没写进库");
                    unwritten.groupCard.push_back(fact);
                    continue;
                }
            }
            ++report.rejected;
            LOG_INFO("回想：群 " + std::to_string(groupId) + " 群卡一项没收（" + KnowledgeGuard::reasonForLog(reason) +
                     "）");
        }
    }
    return unwritten;
}

ConsolidationRequest ReflectionService::requestConsolidation()
{
    ConsolidationRequest request;
    if (!enabled() || !ledger.open())
    {
        request.unavailable = true;
        return request;
    }
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping || !started)
        {
            request.unavailable = true;
            return request;
        }
        if (consolidateQueued)
        {
            request.busy = true;
            return request;
        }
        consolidateQueued = true;
        Job job;
        job.consolidate = true;
        queue.push_back(job);
        request.scheduled = true;
    }
    queueChanged.notify_one();
    return request;
}

std::vector<std::string> ReflectionService::bufferNicknames() const
{
    std::set<std::string> nicknames;
    if (groups != nullptr)
        for (const std::uint64_t groupId : store.decisionGroups())
            for (const GroupMessageRecord &record : groups->snapshot(groupId))
                if (!record.isSelf && !record.nickname.empty())
                    nicknames.insert(record.nickname);
    return std::vector<std::string>(nicknames.begin(), nicknames.end());
}

ConsolidationReport ReflectionService::proposeNow()
{
    ConsolidationReport report;
    const auto fail = [this, &report](const std::string &reason)
    {
        report.skipped = reason;
        std::lock_guard<std::mutex> lock(proposalMutex);
        proposal.reset();
        proposalFailure = reason;
        return report;
    };
    if (!enabled())
        return fail("affect 关着");
    if (!ledger.open())
        return fail("账本打不开");
    // ---- 装配：在用的做法交给她理；教导的只供对照；关于群、关于人的旧条目是事实，不交给她 ----
    ConsolidationInput input;
    input.soul = soulSource ? soulSource() : std::string();
    std::map<std::int64_t, std::string> shown; // 这次交给她看的：编号 → 原文
    for (const RecalledKnowledge &item : ledger.allActive())
    {
        // 整理只收 habit；关于群、人的旧条目与说话方式（style，ADR-044）都不交给她
        if (item.entry.kind != "habit")
            continue;
        if (item.teaching)
        {
            input.taught.emplace_back(item.entry.id, item.entry.text);
            continue;
        }
        input.entries.push_back({item.entry.id, item.entry.scopeGroup != 0, item.entry.text, item.held, item.failed});
        shown[item.entry.id] = item.entry.text;
    }
    report.entries = input.entries.size();
    if (input.entries.empty())
        return fail("没有可整理的条目");

    // ---- 调模型（锁外）----
    const Target target = resolver ? resolver(0) : Target{};
    report.modelLabel = target.modelLabel;
    if (!target.worker)
        return fail("模型未接入");
    const auto started = std::chrono::steady_clock::now();
    std::string raw;
    try
    {
        const Answer answer = target.worker(consolidationSystemPrompt(), consolidationUserPrompt(input), "整理");
        raw = answer.text;
        if (!answer.modelLabel.empty())
            report.modelLabel = answer.modelLabel;
    }
    catch (const std::exception &exception)
    {
        LOG_WARNING(std::string("整理：模型调用异常：") + log_text::reasonOf(exception));
        raw.clear();
    }
    report.latencyMs = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
    report.ran = true;
    const std::string tail = "（" + report.modelLabel + "，" + std::to_string(report.latencyMs) + " ms），没有方案";
    if (raw.empty())
    {
        LOG_WARNING("整理：模型没有返回" + tail);
        return fail("模型没有返回");
    }
    std::string error;
    const std::optional<ConsolidationOutput> output = parseConsolidation(raw, error);
    if (!output)
    {
        LOG_WARNING("整理：输出不可用（" + error + "）" + tail);
        return fail("输出不可用");
    }

    // ---- 翻成账本的改动并先过一遍护栏：只收她看到的编号、一条旧的只动一次、形状合格的 ----
    Proposal draft;
    draft.createdAt = clock();
    draft.modelLabel = report.modelLabel;
    std::vector<ProposalItem> items;
    KnowledgeRunContext context;
    context.origin = "consolidation";
    context.presentNicknames = bufferNicknames();
    std::set<std::int64_t> taken;
    const auto usable = [&shown, &taken](const std::vector<std::int64_t> &ids)
    {
        return std::all_of(ids.begin(), ids.end(),
                           [&](std::int64_t id) { return shown.count(id) != 0 && taken.count(id) == 0; });
    };
    const auto accept = [&](KnowledgeChange change, const std::vector<std::int64_t> &ids, const char *what)
    {
        std::string reason;
        if (!usable(ids))
            reason = "编号不在待整理的条目里，或已经在别处动过";
        else
            KnowledgeGuard::check(change, context, reason);
        if (!reason.empty())
        {
            ++report.rejected;
            LOG_INFO(std::string("整理：一条") + what + "没收（" + KnowledgeGuard::reasonForLog(reason) + "）");
            return;
        }
        ProposalItem item;
        for (const std::int64_t id : ids)
        {
            item.sources.emplace_back(id, shown[id]);
            taken.insert(id);
        }
        item.text = change.text;
        item.why = change.why;
        item.retire = change.op == "retire";
        items.push_back(std::move(item));
        report.merged += change.op == "merge" ? 1 : 0;
        report.retired += ids.size();
        draft.sources.push_back(ids.size());
        draft.changes.push_back(std::move(change));
    };
    for (const ConsolidationMerge &merge : output->merges)
    {
        KnowledgeChange change;
        change.op = "merge";
        change.kind = "habit";
        change.key = reflectionKey(merge.text);
        change.text = merge.text;
        change.searchText = merge.searchText;
        change.why = merge.why;
        change.mergeFrom = merge.from;
        accept(std::move(change), merge.from, "合并");
    }
    for (const ConsolidationRetire &retire : output->retires)
    {
        KnowledgeChange change;
        change.op = "retire";
        change.targetId = retire.id;
        change.why = retire.why;
        accept(std::move(change), {retire.id}, "放下");
    }
    LOG_INFO("整理：出方案（" + report.modelLabel + "，" + std::to_string(report.latencyMs) + " ms）：看了 " +
             std::to_string(report.entries) + " 条，方案里合并或改写出 " + std::to_string(report.merged) +
             " 条、放下 " + std::to_string(report.retired) + " 条，没收 " + std::to_string(report.rejected) +
             " 处；账本没有动");
    if (draft.changes.empty())
        return fail("没有要动的");
    draft.text = consolidationProposalText(items);
    std::lock_guard<std::mutex> lock(proposalMutex);
    proposal = std::move(draft);
    proposalFailure.clear();
    return report;
}

ProposalView ReflectionService::showProposal(std::int64_t messageId)
{
    ProposalView view;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (consolidateQueued)
        {
            view.state = ProposalView::State::Running;
            return view;
        }
    }
    std::lock_guard<std::mutex> lock(proposalMutex);
    if (proposal && clock() - proposal->createdAt > kProposalTtlSeconds)
        proposal.reset();
    if (proposal)
    {
        proposal->shown = true;
        proposal->shownInMessage = messageId;
        view.state = ProposalView::State::Ready;
        view.text = proposal->text;
    }
    else if (!proposalFailure.empty())
    {
        view.state = ProposalView::State::Failed;
        view.text = proposalFailure;
    }
    return view;
}

bool ReflectionService::discardProposal()
{
    std::lock_guard<std::mutex> lock(proposalMutex);
    const bool had = proposal.has_value();
    proposal.reset();
    proposalFailure.clear();
    return had;
}

ConsolidationReport ReflectionService::applyProposal(std::int64_t messageId)
{
    ConsolidationReport report;
    Proposal accepted;
    {
        std::lock_guard<std::mutex> lock(proposalMutex);
        if (proposal && clock() - proposal->createdAt > kProposalTtlSeconds)
            proposal.reset();
        if (!proposal)
        {
            report.skipped = "没有整理方案";
            return report;
        }
        // 护栏（不靠她自觉）：方案得先给部署者看过，而且执行要在他看过之后的另一轮对话里
        if (!proposal->shown)
        {
            report.skipped = "方案还没给部署者看过";
            return report;
        }
        if (messageId == 0 || messageId == proposal->shownInMessage)
        {
            report.skipped = "方案是这一轮才给部署者看的";
            return report;
        }
        accepted = std::move(*proposal);
        proposal.reset();
    }
    if (!enabled() || !ledger.open())
    {
        report.skipped = "账本用不了";
        return report;
    }
    report.modelLabel = accepted.modelLabel;
    report.runId = utils::uniqueId("tidy");
    KnowledgeRunContext context;
    context.origin = "consolidation";
    context.runId = report.runId;
    context.note = {{"by", "consolidation"}, {"model", accepted.modelLabel}, {"message_id", messageId}};
    context.presentNicknames = bufferNicknames();
    const KnowledgeRunResult result = ledger.apply(accepted.changes, context);
    if (!result.ok)
    {
        report.skipped = "账本写入失败";
        LOG_WARNING("整理：账本写入失败：" + result.error);
        return report;
    }
    std::set<std::size_t> rejected;
    for (const RejectedChange &item : result.rejected)
        rejected.insert(item.index);
    for (std::size_t index = 0; index < accepted.changes.size(); ++index)
    {
        if (rejected.count(index) != 0)
            continue;
        const KnowledgeChange &change = accepted.changes[index];
        if (change.op != "merge")
        {
            ++report.retired;
            continue;
        }
        ++report.merged;
        // 放下的按账本的结果数：合成之后的正文就是其中一条时，那一条是留下的
        for (const std::int64_t id : change.mergeFrom)
            if (const auto source = ledger.find(id); source && source->status == "retired")
                ++report.retired;
    }
    report.rejected = result.rejected.size();
    ledger.writeMeta(kConsolidationMetaKey, nlohmann::json{{"last_run", clock()}, {"run_id", report.runId}}.dump());
    LOG_INFO("整理：执行，运行 " + report.runId + "：合并或改写出 " + std::to_string(report.merged) + " 条，放下 " +
             std::to_string(report.retired) + " 条，没收 " + std::to_string(report.rejected) + " 处");
    return report;
}

ConsolidationUndo ReflectionService::undoLastConsolidation()
{
    ConsolidationUndo undo;
    if (!enabled() || !ledger.open())
        return undo;
    std::string runId;
    std::int64_t lastRun = 0;
    try
    {
        const nlohmann::json meta = nlohmann::json::parse(ledger.readMeta(kConsolidationMetaKey));
        runId = meta.value("run_id", std::string());
        lastRun = meta.value("last_run", std::int64_t{0});
    }
    catch (const std::exception &)
    {
    }
    if (runId.empty())
        return undo;
    const KnowledgeRollbackResult result = ledger.undoRun(runId);
    if (!result.ok || !result.runFound)
        return undo;
    undo.found = true;
    undo.changed = result.changed;
    // 只能撤一次：运行号清掉
    ledger.writeMeta(kConsolidationMetaKey,
                     nlohmann::json{{"last_run", lastRun}, {"run_id", ""}, {"undone", runId}}.dump());
    LOG_INFO("整理：撤回运行 " + runId + "，" + std::to_string(undo.changed) + " 条恢复成整理之前的样子");
    return undo;
}

std::string ReflectionService::contextJson(const Prepared &prepared)
{
    nlohmann::json value{{"decision_ids", prepared.decisionIds},
                         {"material", prepared.material},
                         {"nicknames", prepared.nicknames},
                         {"present_users", prepared.presentUsers},
                         {"experiences", prepared.experiences},
                         {"used", prepared.used}};
    // 说话人（ADR-044）：新加的一项，读的时候缺了就当作不知道
    if (prepared.utterances)
    {
        nlohmann::json utterances = nlohmann::json::array();
        for (const KnowledgeUtterance &utterance : *prepared.utterances)
            utterances.push_back({{"key", utterance.messageKey}, {"user", utterance.speaker}, {"text", utterance.text}});
        value["utterances"] = std::move(utterances);
    }
    // 模型回过、没写进去的部分：没有时不写这两项，存下的请求和以前一样
    if (!prepared.answer.empty())
    {
        value["answer"] = prepared.answer;
        value["answered_by"] = prepared.answeredBy;
    }
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool ReflectionService::fromContextJson(const std::string &text, Prepared &prepared)
{
    try
    {
        const nlohmann::json value = nlohmann::json::parse(text);
        if (!value.is_object())
            return false;
        prepared.decisionIds = value.value("decision_ids", std::vector<std::string>{});
        prepared.material = value.value("material", std::vector<std::string>{});
        prepared.nicknames = value.value("nicknames", std::vector<std::string>{});
        prepared.presentUsers = value.value("present_users", std::set<std::uint64_t>{});
        prepared.experiences = value.value("experiences", std::size_t{0});
        prepared.answer = value.value("answer", std::string());
        prepared.answeredBy = value.value("answered_by", std::string());
        prepared.used = value.value("used", std::map<std::string, std::vector<std::int64_t>>{});
        // ADR-044 之前存下的积压没有说话人：留空（不知道），说话方式与说话形态核对不了，其余照旧
        prepared.utterances.reset();
        if (const auto utterances = value.find("utterances"); utterances != value.end() && utterances->is_array())
        {
            std::vector<KnowledgeUtterance> heard;
            for (const nlohmann::json &item : *utterances)
                if (item.is_object())
                    heard.push_back({item.value("key", std::string()), item.value("user", std::uint64_t{0}),
                                     item.value("text", std::string())});
            prepared.utterances = std::move(heard);
        }
        return true;
    }
    catch (const std::exception &)
    {
        return false;
    }
}
} // namespace affect
