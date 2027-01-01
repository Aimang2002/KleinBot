#include "ReflectionService.h"

#include "GroupContextStore.h"
#include "GroupLineFormat.h"
#include "ReflectionScene.h"
#include "../Affect/DecisionStore.h"
#include "../Affect/FactsCard.h"
#include "../Affect/KnowledgeLedger.h"
#include "../Log/Log.h"
#include "../Memory/GroupCard.h"
#include "../Port/RecallTrace.h"
#include "../utils/StepGuard.h"

#include <algorithm>
#include <ctime>
#include <map>
#include <stdexcept>

namespace affect
{
namespace
{
constexpr std::int64_t kPumpIntervalSeconds = 60;
constexpr std::size_t kScanLimit = 60; // 找经历时一页取多少条决策（游标之后）
constexpr std::size_t kExpiredCountLimit = 1000; // 数作废的经历时最多数这么多（日志写“至少”）

KnowledgeMeta progressRow(const ReflectionPlace &place, const ReflectionProgress &progress)
{
    const nlohmann::json value = {{"cursor", progress.cursor},
                                  {"cursor_decision", progress.cursorDecision},
                                  {"last_run", progress.lastRun},
                                  {"retry_after", progress.retryAfter}};
    return {progressKey(place), value.dump()};
}

bool spokenExecution(const ExecutionRecord &execution)
{
    return execution.status != "skipped" && execution.status != "failed" && !execution.actualText.empty();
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

// 当时用着的认识只留下现在还列得出来的（后来放下、撤回的她看不到正文，没法检验）；
// 教导的照样列着（她知道当时带着它），检验时由账本挡下。返回 经历编号 → 认识编号
std::map<std::string, std::vector<std::int64_t>> keepListed(std::vector<ReflectionExperience> &experiences,
                                                            const std::vector<ReflectionKnowledge> &knowledge)
{
    std::set<std::int64_t> listed;
    for (const ReflectionKnowledge &item : knowledge)
        listed.insert(item.id);
    std::map<std::string, std::vector<std::int64_t>> used;
    for (ReflectionExperience &experience : experiences)
    {
        std::vector<std::int64_t> &ids = experience.knowledgeIds;
        ids.erase(std::remove_if(ids.begin(), ids.end(),
                                 [&listed](std::int64_t id) { return listed.count(id) == 0; }),
                  ids.end());
        if (!ids.empty())
            used[experience.decisionId] = ids;
    }
    return used;
}

std::string countsText(const ReflectionReport &report)
{
    return "经历 " + std::to_string(report.experiences) + " 次，读法 " + std::to_string(report.readings) +
           " 条，检验 " + std::to_string(report.checked) + " 条，账本写入 " + std::to_string(report.written) +
           " 条，群卡写入 " + std::to_string(report.cardWritten) + " 项，挡掉 " + std::to_string(report.rejected) +
           " 条";
}
} // namespace

ReflectionService::ReflectionService(DecisionStore &store, DecisionRecorder &recorder,
                                     KnowledgeLedger &ledger, std::vector<const ReflectionScene *> scenes,
                                     const Live<AffectOptions> &affectOptions,
                                     const Live<BotIdentity> &bot, TargetResolver resolver,
                                     std::function<std::int64_t()> clock)
    : store(store), ledger(ledger), scenes(std::move(scenes)), affectOptions(affectOptions),
      botIdentity(bot), resolver(std::move(resolver)),
      clock(clock ? std::move(clock)
                  : std::function<std::int64_t()>([] { return static_cast<std::int64_t>(std::time(nullptr)); })),
      writer(store, recorder, ledger),
      consolidator(ledger, this->scenes, affectOptions, this->resolver, this->clock)
{
}

ReflectionService::~ReflectionService()
{
    shutdown();
}

const ReflectionScene &ReflectionService::sceneOf(const ReflectionPlace &place) const
{
    for (const ReflectionScene *scene : scenes)
        if (scene->kind() == place.kind)
            return *scene;
    throw std::logic_error("没有接这种场合的回想");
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
                more = report.skipped.empty() && hasDueBacklog();
            });
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                replayQueued = false;
            }
            if (more)
                enqueueReplay();
            continue;
        }
        guard.run("回想" + placeLabel(job.place), [&] { runNow(job.place, job.manual); });
        std::lock_guard<std::mutex> lock(queueMutex);
        queued.erase(job.place);
    }
}

ReflectionService::QueueState ReflectionService::enqueue(const ReflectionPlace &place, bool manual)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping)
            return QueueState::Stopped;
        if (queued.count(place) != 0)
        {
            // 已排队：手动触发只把那一次升级成手动（不受间隔、批量与退避限制）。queued 里有、队列里没有 =
            // 工作线程已取走、正在回想（回想完才从 queued 里删）
            bool waiting = false;
            for (Job &job : queue)
                if (job.place == place)
                {
                    job.manual = job.manual || manual;
                    waiting = true;
                }
            return waiting ? QueueState::Waiting : QueueState::Running;
        }
        queued.insert(place);
        Job job;
        job.place = place;
        job.manual = manual;
        queue.push_back(job);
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
        Job job;
        job.replay = true;
        queue.push_back(job);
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
    for (const ReflectionPlace &place : duePlaces(now))
        enqueue(place, false);
    // 学习积压（ADR-037）：丢掉存满 7 天的；有到点该重发的就排一次补积压（一次一条，补上了接着补）
    if (backlog != nullptr && enabled())
    {
        backlog->expire();
        if (hasDueBacklog())
            enqueueReplay();
    }
}

ReflectionRequest ReflectionService::requestNow(const std::optional<ReflectionPlace> &place)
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
    const std::vector<ReflectionPlace> candidates = place ? std::vector<ReflectionPlace>{*place} : knownPlaces();
    const std::int64_t now = clock();
    for (const ReflectionPlace &candidate : candidates)
    {
        // 已排队或正在回想的群先如实计数，不看有没有经历（正在回想时游标还没前移，经历看起来仍是
        // 待回想的）；其余的群与自动调度同一判据：游标套 24 小时地板后还有后续窗口已关闭的决策
        if (!isQueued(candidate))
        {
            const Gate::Mark mark = forgetGate.mark();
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

bool ReflectionService::isQueued(const ReflectionPlace &place) const
{
    std::lock_guard<std::mutex> lock(queueMutex);
    return queued.count(place) != 0;
}

ReflectionProgress ReflectionService::loadProgress(const ReflectionPlace &place) const
{
    {
        std::lock_guard<std::mutex> lock(progressMutex);
        if (const auto unsaved = unsavedProgress.find(place); unsaved != unsavedProgress.end())
            return unsaved->second;
    }
    ReflectionProgress progress;
    const std::string raw = ledger.readMeta(progressKey(place));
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
        LOG_WARNING("回想：" + placeLabel(place) + " 的进度记录不可读，按从头算");
    }
    return progress;
}

void ReflectionService::saveProgress(const ReflectionPlace &place, const ReflectionProgress &progress)
{
    const KnowledgeMeta row = progressRow(place, progress);
    rememberProgress(place, progress, ledger.writeMeta(row.key, row.value));
}

void ReflectionService::rememberProgress(const ReflectionPlace &place, const ReflectionProgress &progress, bool saved)
{
    std::lock_guard<std::mutex> lock(progressMutex);
    if (saved)
        unsavedProgress.erase(place);
    else
        unsavedProgress[place] = progress;
}

ReflectionProgress ReflectionService::progressOf(const ReflectionPlace &place) const
{
    return loadProgress(place);
}

// 游标地板：不早于 24 小时前（群缓冲的保留期）。更早的决策没有现场可看，也不该让第一次回想从头翻旧账。
// 地板高于游标时，游标那一秒的决策号随之作废（地板那一秒按“都看过了”算）。地板推过的决策就是没来得及
// 回想的经历：记一条 WARNING 并存下推进后的进度，下次地板再前移时它们已在游标之前，不会重复记
void ReflectionService::floorCursor(const ReflectionPlace &place, ReflectionProgress &progress, std::int64_t now,
                                    Gate::Mark mark)
{
    const std::int64_t floor = now - ReflectionRules::kLookbackSeconds;
    if (progress.cursor >= floor)
        return;
    const std::vector<DecisionRecord> decisions =
        sceneOf(place).decisions(place.id, progress.cursor, floor, kExpiredCountLimit, progress.cursorDecision);
    const auto expired = static_cast<std::size_t>(
        std::count_if(decisions.begin(), decisions.end(), [this](const DecisionRecord &decision)
                      { return !onlyProgramError(store.executionsFor(decision.decisionId)); }));
    progress.cursor = floor;
    progress.cursorDecision.clear();
    if (expired == 0)
        return;
    LOG_WARNING("回想：" + placeLabel(place) + " 有 " +
                (expired >= kExpiredCountLimit ? "至少 " : std::string()) + std::to_string(expired) +
                " 次经历超过 24 小时没回想，作废");
    // 读进度之后这里被忘掉了：游标已经在更后面，不能拿旧的盖回去
    forgetGate.writeUnlessForgotten(place, mark, [&] { saveProgress(place, progress); });
}

std::vector<ReflectionExperience> ReflectionService::pendingExperiences(
    const ReflectionPlace &place, const ReflectionProgress &from, std::int64_t now, std::size_t limit,
    ReflectionProgress &scanned) const
{
    std::vector<ReflectionExperience> experiences;
    scanned.cursor = from.cursor;
    scanned.cursorDecision = from.cursorDecision;
    const std::int64_t until = now - ReflectionRules::kAftermathSeconds;
    if (limit == 0 || until < from.cursor || (until == from.cursor && from.cursorDecision.empty()))
        return experiences;
    // 程序出错的记录不算经历，一整页都是它们时接着往后找
    const ReflectionScene &scene = sceneOf(place);
    std::vector<DecisionRecord> page;
    do
    {
        page = scene.decisions(place.id, scanned.cursor, until, kScanLimit, scanned.cursorDecision);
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

std::vector<ReflectionPlace> ReflectionService::knownPlaces() const
{
    std::vector<ReflectionPlace> places;
    for (const ReflectionScene *scene : scenes)
        for (const std::uint64_t id : scene->places())
            places.push_back({scene->kind(), id});
    return places;
}

std::vector<ReflectionPlace> ReflectionService::duePlaces(std::int64_t now)
{
    std::vector<ReflectionPlace> due;
    if (!enabled() || !ledger.open())
        return due;
    for (const ReflectionPlace &place : knownPlaces())
    {
        const Gate::Mark mark = forgetGate.mark();
        ReflectionProgress progress = loadProgress(place);
        // 地板先推：过期的经历即使在退避中也要如实作废、记下
        floorCursor(place, progress, now, mark);
        if (now < progress.retryAfter)
            continue; // 上次模型没返回：退避中
        if (now - progress.lastRun < ReflectionRules::kMinGapSeconds)
            continue;
        ReflectionProgress scanned;
        const std::vector<ReflectionExperience> pending =
            pendingExperiences(place, progress, now, ReflectionRules::kExperiencesPerRun, scanned);
        if (pending.empty())
            continue; // 没有经历 = 游标之后没有后续窗口已关闭的决策，或只有程序出错的那些
        // 按积压：攒够一批，或最早一次已等满
        if (pending.size() >= ReflectionRules::kExperiencesPerRun ||
            now - pending.front().at >= ReflectionRules::kMaxWaitSeconds)
            due.push_back(place);
    }
    return due;
}

std::string ReflectionService::whyUnavailable()
{
    if (!enabled())
        return "affect 关着";
    return ledger.open() ? std::string() : "账本打不开";
}

ReflectionReport ReflectionService::runNow(const ReflectionPlace &place, bool manual)
{
    ReflectionReport report;
    report.skipped = whyUnavailable();
    if (!report.skipped.empty())
        return report;
    Pass pass;
    pass.now = clock();
    pass.manual = manual;
    const Gate::Mark mark = forgetGate.mark(); // 先于读进度与材料：之后被忘掉就作废
    pass.progress = loadProgress(place);
    floorCursor(place, pass.progress, pass.now, mark);
    std::vector<ReflectionExperience> experiences =
        pendingExperiences(place, pass.progress, pass.now, ReflectionRules::kExperiencesPerRun, pass.scanned);
    if (experiences.empty())
    {
        report.skipped = "没有待回想的经历";
        return report;
    }
    ReflectionMaterial material = prepare(place, std::move(experiences), pass.now);
    report.experiences = material.experiences;
    const std::string raw = ask(place, material, report);
    if (!report.skipped.empty())
        return report;
    const bool settled =
        forgetGate.writeUnlessForgotten(place, mark, [&] { settle(place, raw, material, pass, report); });
    finish(place, settled, report);
    return report;
}

ReflectionMaterial ReflectionService::prepare(const ReflectionPlace &place,
                                              std::vector<ReflectionExperience> experiences, std::int64_t now) const
{
    const BotIdentity identity = *botIdentity.get();
    const ReflectionScene &scene = sceneOf(place);
    SceneCut cut = cutScene(scene.lines(place.id), identity, experiences);

    ReflectionInput input;
    input.placeId = place.id;
    input.botName = identity.name;
    input.soul = soulSource ? soulSource() : std::string();
    input.deployerFacts = factsSource ? factsSource() : std::string();
    input.sceneNote = sceneFactsNote(static_cast<std::time_t>(now));
    input.managerNickname = cut.managerNickname;
    input.bystander = std::move(cut.bystander);
    for (const RecalledKnowledge &item : ledger.recallPool(scene.knowledgeGroup(place.id)))
        input.knowledge.push_back({item.entry.id, item.entry.kind, item.entry.scopeGroup, item.entry.scopeUser,
                                   item.entry.text, item.teaching, item.entry.strength, item.held, item.failed});
    if (GroupCards *cards = scene.cards())
    {
        for (const GroupCardItem &item : cards->load(place.id))
            input.groupCard.emplace_back(item.attribute, item.value);
        input.groupCardNamesElsewhere = cards->namesElsewhere(place.id); // S3c：跨群统一项名
    }

    ReflectionMaterial material;
    material.sceneTexts = std::move(cut.texts);
    material.utterances = std::move(cut.utterances);
    for (const auto &[userId, nickname] : cut.people)
    {
        input.people.push_back({userId, nickname});
        material.nicknames.push_back(nickname);
        material.presentUsers.insert(userId);
    }
    material.used = keepListed(experiences, input.knowledge);
    material.experiences = experiences.size();
    for (const ReflectionExperience &experience : experiences)
        material.decisionIds.push_back(experience.decisionId);
    input.experiences = std::move(experiences);
    material.systemPrompt = reflectionSystemPrompt(scene.wording());
    material.userPrompt = reflectionUserPrompt(input, scene.wording());
    return material;
}

std::string ReflectionService::ask(const ReflectionPlace &place, const ReflectionMaterial &material,
                                   ReflectionReport &report) const
{
    const Target target = resolver ? resolver(place) : Target{};
    report.modelLabel = target.modelLabel;
    if (!target.worker)
    {
        report.skipped = "模型未接入";
        return {};
    }
    const LearningCall call = callLearningModel(target, material.systemPrompt, material.userPrompt, "回想",
                                                "回想：" + placeLabel(place) + " ");
    report.modelLabel = call.modelLabel;
    report.latencyMs = call.latencyMs;
    report.ran = true;
    return call.text;
}

void ReflectionService::settle(const ReflectionPlace &place, const std::string &raw, ReflectionMaterial &material,
                               const Pass &pass, ReflectionReport &report)
{
    if (raw.empty())
    {
        report.skipped = "模型没有返回";
        storeForLater(place, material, pass, report);
        return;
    }
    const ReflectionOutput unwritten = writer.write(sceneOf(place), place, raw, material, report);
    if (!unwritten.empty())
    {
        report.skipped = "结果没写进去";
        material.answer = reflectionOutputJson(unwritten);
        material.answeredBy = report.modelLabel;
        storeForLater(place, material, pass, report);
        return;
    }
    ReflectionProgress progress = pass.progress;
    progress.lastRun = pass.now;
    progress.retryAfter = 0;
    // 游标推到这次看过的最后一条决策：同一秒里号更大的决策留给下一次
    progress.cursor = pass.scanned.cursor;
    progress.cursorDecision = pass.scanned.cursorDecision;
    saveProgress(place, progress);
    LOG_INFO("回想：" + placeLabel(place) + " 运行 " + report.runId + "（" +
             (pass.manual ? "手动" : "自动") + "，" + report.modelLabel + "，" + std::to_string(report.latencyMs) +
             " ms）：" + countsText(report));
}

void ReflectionService::finish(const ReflectionPlace &place, bool settled, ReflectionReport &report)
{
    if (!settled)
    {
        report.skipped = "这个" + placeNoun(place.kind) + "在回想期间被忘掉了";
        LOG_INFO("回想：" + placeLabel(place) + " 在回想期间被忘掉了，结果作废");
        return;
    }
    // 学习调用成功一次 = 模型恢复了：积压全部重新排上（ADR-037）。只补写、没问模型的那次说明不了
    if (report.skipped.empty() && report.ran && backlog != nullptr)
        backlog->recovered();
}

// 存进积压就归积压管，游标照常前移；存不进（或没接积压）这次不算，游标不动，退避 30 分钟再自动试（手动不受限）
void ReflectionService::storeForLater(const ReflectionPlace &place, const ReflectionMaterial &material, const Pass &pass,
                                      ReflectionReport &report)
{
    const bool answered = !material.answer.empty();
    const std::string head = "回想：" + placeLabel(place) +
                             (answered ? " 的结果没全写进库（" : " 模型没有返回（") + report.modelLabel + "，" +
                             std::to_string(report.latencyMs) + " ms），";
    if (backlog != nullptr)
        report.backlogId = backlog->store(backlogKind(place.kind), place.id, material.systemPrompt, material.userPrompt,
                                          materialContextJson(material));
    ReflectionProgress progress = pass.progress;
    if (report.backlogId != 0)
    {
        const std::string number = "（#" + std::to_string(report.backlogId) + "），" +
                                   std::to_string(LearningBacklogRules::kRetryIntervalSeconds / 60) + " 分钟后";
        LOG_WARNING(head + (answered ? "没写进去的部分存进积压" + number + "补写"
                                     : "这次的请求原样存进积压" + number + "重发"));
        progress.cursor = pass.scanned.cursor;
        progress.cursorDecision = pass.scanned.cursorDecision;
        if (answered)
            progress.lastRun = pass.now;
    }
    else
    {
        LOG_WARNING(head + "这次不算，30 分钟后再试");
        progress.retryAfter = pass.now + ReflectionRules::kRetrySeconds;
    }
    saveProgress(place, progress);
}

GroupForgetResult ReflectionService::forget(const ReflectionPlace &place)
{
    return forgetGate.forget(place,
                             [&]
                             {
                                 GroupForgetResult result;
                                 result.knowledge = forgetKnowledge(place);
                                 result.backlog =
                                     backlog != nullptr ? backlog->clearOwner(backlogKind(place.kind), place.id) : 0;
                                 GroupCards *cards = sceneOf(place).cards();
                                 result.cardOff = cards != nullptr && !cards->enabled();
                                 result.card = cards != nullptr ? cards->clear(place.id) : 0;
                                 return result;
                             });
}

// 游标越过此刻，和删条目在同一个事务里：之前的群聊还在缓冲里，不越过的话下一次回想又会学回来
std::optional<std::size_t> ReflectionService::forgetKnowledge(const ReflectionPlace &place)
{
    ReflectionProgress progress = loadProgress(place);
    progress.cursor = std::max(progress.cursor, clock());
    progress.cursorDecision.clear();
    const std::uint64_t knowledgeGroup = sceneOf(place).knowledgeGroup(place.id);
    if (knowledgeGroup == 0) // 没有只在这里算数的条目，只推进度
    {
        saveProgress(place, progress);
        return 0;
    }
    const std::optional<std::size_t> removed = ledger.forgetGroup(knowledgeGroup, progressRow(place, progress));
    rememberProgress(place, progress, removed.has_value());
    return removed;
}

bool ReflectionService::hasDueBacklog() const
{
    return backlog != nullptr && std::any_of(scenes.begin(), scenes.end(), [this](const ReflectionScene *scene)
                                             { return backlog->hasDue(backlogKind(scene->kind())); });
}

// 几种场合都有到点的时先补排在前面的那种：一次补一条，补上了或往后推了，就轮到下一种
std::optional<ReflectionService::DueBacklog> ReflectionService::dueBacklog() const
{
    for (const ReflectionScene *scene : scenes)
        if (std::optional<LearningBacklogEntry> entry = backlog->due(backlogKind(scene->kind())))
        {
            const ReflectionPlace place{scene->kind(), entry->owner};
            return DueBacklog{place, std::move(*entry)};
        }
    return std::nullopt;
}

ReflectionReport ReflectionService::replayDue()
{
    ReflectionReport report;
    report.skipped = backlog == nullptr ? std::string("没接积压") : whyUnavailable();
    if (!report.skipped.empty())
        return report;
    const Gate::Mark mark = forgetGate.mark(); // 先于读积压：读到之后被忘掉就作废
    const std::optional<DueBacklog> due = dueBacklog();
    if (!due)
    {
        report.skipped = "没有到点的积压";
        return report;
    }
    const LearningBacklogEntry *const entry = &due->entry;
    const ReflectionPlace &place = due->place;
    report.backlogId = entry->id;
    ReflectionMaterial material;
    const auto unsaved = unsavedContexts.find(entry->id);
    if (!readMaterialContext(unsaved != unsavedContexts.end() ? unsaved->second : entry->contextJson, material))
    {
        LOG_WARNING("回想：积压 #" + std::to_string(entry->id) + " 的上下文不可读，丢弃");
        backlog->done(entry->id);
        report.skipped = "积压不可读";
        return report;
    }
    // 原样重发存下的那份请求（ADR-037）：不再读群聊缓冲，上下文（经历编号、群聊原文、在场的人）也用存下的
    material.systemPrompt = entry->systemPrompt;
    material.userPrompt = entry->userPrompt;
    report.experiences = material.experiences;
    report.modelLabel = material.answeredBy;
    std::string raw = material.answer; // 模型上次已经回了、只是没写进去：不再问
    if (raw.empty())
        raw = ask(place, material, report);
    if (!report.skipped.empty())
        return report;
    const bool settled = forgetGate.writeUnlessForgotten(place, mark,
                                                         [&] { settleReplay(place, *entry, raw, material, report); });
    finish(place, settled, report);
    return report;
}

void ReflectionService::retryLater(const ReflectionPlace &place, const LearningBacklogEntry &entry,
                                   const std::string &what, const ReflectionReport &report)
{
    const LearningBacklogEntry after = backlog->failedAgain(entry.id);
    if (after.id == 0)
        return;
    const std::string next = after.retryAfter != 0
                                 ? std::to_string(LearningBacklogRules::kRetryIntervalSeconds / 60) + " 分钟后再试"
                                 : std::string("重试用完，等模型恢复后再补；存满 7 天丢弃");
    LOG_WARNING("回想：" + placeLabel(place) + " 积压 #" + std::to_string(entry.id) + " " + what + "（" +
                report.modelLabel + "，" + std::to_string(report.latencyMs) + " ms，连续第 " +
                std::to_string(after.failures) + " 次），" + next);
}

void ReflectionService::settleReplay(const ReflectionPlace &place, const LearningBacklogEntry &entry,
                                     const std::string &raw, ReflectionMaterial &material, ReflectionReport &report)
{
    if (raw.empty())
    {
        report.skipped = "模型没有返回";
        retryLater(place, entry, "重发没成", report);
        return;
    }
    const ReflectionOutput unwritten = writer.write(sceneOf(place), place, raw, material, report);
    // 都写成了才删原件。没删成也留着回答（里面什么都不剩）：下次只补删，不重问、不重写
    if (!unwritten.empty() || !backlog->done(entry.id))
    {
        report.skipped = "结果没写进去";
        material.answer = reflectionOutputJson(unwritten);
        material.answeredBy = report.modelLabel;
        const std::string context = materialContextJson(material);
        if (backlog->updateContext(entry.id, context))
            unsavedContexts.erase(entry.id);
        else
            unsavedContexts[entry.id] = context;
        retryLater(place, entry, "的结果没全写进库", report);
        return;
    }
    unsavedContexts.erase(entry.id);
    LOG_INFO("回想：" + placeLabel(place) + " 积压 #" + std::to_string(entry.id) + " 补上了（" +
             report.modelLabel + "，" + std::to_string(report.latencyMs) + " ms）：" + countsText(report));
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

ProposalView ReflectionService::showProposal(std::int64_t messageId)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (consolidateQueued)
            return {ProposalView::State::Running, {}};
    }
    return consolidator.show(messageId);
}
} // namespace affect
