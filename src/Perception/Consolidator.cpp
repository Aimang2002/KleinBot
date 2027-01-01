#include "Consolidator.h"

#include "GroupContextStore.h"
#include "../Affect/Consolidation.h"
#include "../Affect/DecisionStore.h"
#include "../Affect/KnowledgeGuard.h"
#include "../Affect/Reflection.h"
#include "../Log/Log.h"
#include "../utils/UniqueId.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace affect
{
namespace
{
// 把她的输出翻成账本的改动，逐条先过一遍护栏：只收她看到的编号、一条旧的只动一次、形状合格的
class ProposalBuilder
{
public:
    ProposalBuilder(const std::vector<ConsolidationEntry> &entries, std::vector<std::string> nicknames)
    {
        for (const ConsolidationEntry &entry : entries)
            shown[entry.id] = entry.text;
        context.origin = "consolidation";
        context.presentNicknames = std::move(nicknames);
    }

    void add(const ConsolidationMerge &merge)
    {
        KnowledgeChange change;
        change.op = "merge";
        change.kind = "habit";
        change.key = reflectionKey(merge.text);
        change.text = merge.text;
        change.searchText = merge.searchText;
        change.why = merge.why;
        change.mergeFrom = merge.from;
        if (accept(std::move(change), merge.from, "合并"))
            ++merged;
    }

    void add(const ConsolidationRetire &retire)
    {
        KnowledgeChange change;
        change.op = "retire";
        change.targetId = retire.id;
        change.why = retire.why;
        accept(std::move(change), {retire.id}, "放下");
    }

    std::vector<KnowledgeChange> changes;
    std::vector<ProposalItem> items; // 与 changes 一一对应，给部署者看的样子
    std::set<std::int64_t> taken;    // 已经在某一处动过的旧条目
    std::size_t merged = 0;
    std::size_t rejected = 0;

private:
    bool accept(KnowledgeChange change, const std::vector<std::int64_t> &ids, const char *what)
    {
        const bool usable = std::all_of(ids.begin(), ids.end(), [this](std::int64_t id)
                                        { return shown.count(id) != 0 && taken.count(id) == 0; });
        std::string reason;
        if (!usable)
            reason = "编号不在待整理的条目里，或已经在别处动过";
        else
            KnowledgeGuard::check(change, context, reason);
        if (!reason.empty())
        {
            ++rejected;
            LOG_INFO(std::string("整理：一条") + what + "没收（" + KnowledgeGuard::reasonForLog(reason) + "）");
            return false;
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
        changes.push_back(std::move(change));
        return true;
    }

    std::map<std::int64_t, std::string> shown; // 这次交给她看的：编号 → 原文
    KnowledgeRunContext context;
};
} // namespace

Consolidator::Consolidator(const DecisionStore &store, KnowledgeLedger &ledger, const GroupContextStore *groups,
                           const Live<AffectOptions> &affectOptions, LearningTargetResolver resolver,
                           std::function<std::int64_t()> clock)
    : store(store), ledger(ledger), groups(groups), affectOptions(affectOptions), resolver(std::move(resolver)),
      clock(std::move(clock))
{
}

std::vector<std::string> Consolidator::bufferNicknames() const
{
    std::set<std::string> nicknames;
    if (groups != nullptr)
        for (const std::uint64_t groupId : store.decisionGroups())
            for (const GroupMessageRecord &record : groups->snapshot(groupId))
                if (!record.isSelf && !record.nickname.empty())
                    nicknames.insert(record.nickname);
    return std::vector<std::string>(nicknames.begin(), nicknames.end());
}

// 在用的做法交给她理；教导的只供对照。整理只收 habit：关于群、关于人的旧条目是事实，
// 它们与说话方式（style，ADR-044）都不交给她
ConsolidationInput Consolidator::inputFrom(const std::string &soul) const
{
    ConsolidationInput input;
    input.soul = soul;
    for (const RecalledKnowledge &item : ledger.allActive())
    {
        if (item.entry.kind != "habit")
            continue;
        if (item.teaching)
            input.taught.emplace_back(item.entry.id, item.entry.text);
        else
            input.entries.push_back(
                {item.entry.id, item.entry.scopeGroup != 0, item.entry.text, item.held, item.failed});
    }
    return input;
}

ConsolidationReport Consolidator::propose(const std::string &soul)
{
    ConsolidationReport report;
    std::optional<Proposal> made;
    if (!enabled())
        report.skipped = "affect 关着";
    else if (!ledger.open())
        report.skipped = "账本打不开";
    else
        made = draft(soul, report);

    std::lock_guard<std::mutex> lock(mutex);
    proposal = std::move(made);
    failure = report.skipped;
    return report;
}

std::optional<Consolidator::Proposal> Consolidator::draft(const std::string &soul, ConsolidationReport &report)
{
    const ConsolidationInput input = inputFrom(soul);
    report.entries = input.entries.size();
    if (input.entries.empty())
    {
        report.skipped = "没有可整理的条目";
        return std::nullopt;
    }
    const LearningTarget target = resolver ? resolver(0) : LearningTarget{};
    report.modelLabel = target.modelLabel;
    if (!target.worker)
    {
        report.skipped = "模型未接入";
        return std::nullopt;
    }
    const LearningCall call =
        callLearningModel(target, consolidationSystemPrompt(), consolidationUserPrompt(input), "整理", "整理：");
    report.modelLabel = call.modelLabel;
    report.latencyMs = call.latencyMs;
    report.ran = true;
    const std::string timing = "（" + report.modelLabel + "，" + std::to_string(report.latencyMs) + " ms）";
    if (call.text.empty())
    {
        LOG_WARNING("整理：模型没有返回" + timing + "，没有方案");
        report.skipped = "模型没有返回";
        return std::nullopt;
    }
    std::string error;
    const std::optional<ConsolidationOutput> output = parseConsolidation(call.text, error);
    if (!output)
    {
        LOG_WARNING("整理：输出不可用（" + error + "）" + timing + "，没有方案");
        report.skipped = "输出不可用";
        return std::nullopt;
    }

    ProposalBuilder builder(input.entries, bufferNicknames());
    for (const ConsolidationMerge &merge : output->merges)
        builder.add(merge);
    for (const ConsolidationRetire &retire : output->retires)
        builder.add(retire);
    report.merged = builder.merged;
    report.retired = builder.taken.size();
    report.rejected = builder.rejected;
    LOG_INFO("整理：出方案" + timing + "：看了 " + std::to_string(report.entries) + " 条，方案里合并或改写出 " +
             std::to_string(report.merged) + " 条、放下 " + std::to_string(report.retired) + " 条，没收 " +
             std::to_string(report.rejected) + " 处；账本没有动");
    if (builder.changes.empty())
    {
        report.skipped = "没有要动的";
        return std::nullopt;
    }
    Proposal made;
    made.createdAt = clock();
    made.modelLabel = report.modelLabel;
    made.changes = std::move(builder.changes);
    made.text = consolidationProposalText(builder.items);
    return made;
}

void Consolidator::dropExpiredLocked()
{
    if (proposal && clock() - proposal->createdAt > kProposalTtlSeconds)
        proposal.reset();
}

ProposalView Consolidator::show(std::int64_t messageId)
{
    ProposalView view;
    std::lock_guard<std::mutex> lock(mutex);
    dropExpiredLocked();
    if (proposal)
    {
        proposal->shown = true;
        proposal->shownInMessage = messageId;
        view.state = ProposalView::State::Ready;
        view.text = proposal->text;
    }
    else if (!failure.empty())
    {
        view.state = ProposalView::State::Failed;
        view.text = failure;
    }
    return view;
}

bool Consolidator::discard()
{
    std::lock_guard<std::mutex> lock(mutex);
    const bool had = proposal.has_value();
    proposal.reset();
    failure.clear();
    return had;
}

// 护栏（不靠她自觉）：方案得先给部署者看过，而且执行要在他看过之后的另一轮对话里
std::optional<Consolidator::Proposal> Consolidator::takeApproved(std::int64_t messageId, std::string &refused)
{
    std::lock_guard<std::mutex> lock(mutex);
    dropExpiredLocked();
    if (!proposal)
        refused = "没有整理方案";
    else if (!proposal->shown)
        refused = "方案还没给部署者看过";
    else if (messageId == 0 || messageId == proposal->shownInMessage)
        refused = "方案是这一轮才给部署者看的";
    if (!refused.empty())
        return std::nullopt;
    std::optional<Proposal> approved = std::move(proposal);
    proposal.reset();
    return approved;
}

ConsolidationReport Consolidator::apply(std::int64_t messageId)
{
    ConsolidationReport report;
    const std::optional<Proposal> approved = takeApproved(messageId, report.skipped);
    if (!approved)
        return report;
    if (!enabled() || !ledger.open())
    {
        report.skipped = "账本用不了";
        return report;
    }
    report.modelLabel = approved->modelLabel;
    report.runId = utils::uniqueId("tidy");
    KnowledgeRunContext context;
    context.origin = "consolidation";
    context.runId = report.runId;
    context.note = {{"by", "consolidation"}, {"model", approved->modelLabel}, {"message_id", messageId}};
    context.presentNicknames = bufferNicknames();
    const KnowledgeRunResult result = ledger.apply(approved->changes, context);
    if (!result.ok)
    {
        report.skipped = "账本写入失败";
        LOG_WARNING("整理：账本写入失败：" + result.error);
        return report;
    }
    countApplied(approved->changes, result, report);
    ledger.writeMeta(kMetaKey, nlohmann::json{{"last_run", clock()}, {"run_id", report.runId}}.dump());
    LOG_INFO("整理：执行，运行 " + report.runId + "：合并或改写出 " + std::to_string(report.merged) + " 条，放下 " +
             std::to_string(report.retired) + " 条，没收 " + std::to_string(report.rejected) + " 处");
    return report;
}

void Consolidator::countApplied(const std::vector<KnowledgeChange> &changes, const KnowledgeRunResult &result,
                                ConsolidationReport &report) const
{
    report.rejected = result.rejected.size();
    std::set<std::size_t> rejected;
    for (const RejectedChange &item : result.rejected)
        rejected.insert(item.index);
    for (std::size_t index = 0; index < changes.size(); ++index)
    {
        if (rejected.count(index) != 0)
            continue;
        if (changes[index].op != "merge")
        {
            ++report.retired;
            continue;
        }
        ++report.merged;
        // 放下的按账本的结果数：合成之后的正文就是其中一条时，那一条是留下的
        for (const std::int64_t id : changes[index].mergeFrom)
            if (const auto source = ledger.find(id); source && source->status == "retired")
                ++report.retired;
    }
}

ConsolidationUndo Consolidator::undoLast()
{
    ConsolidationUndo undo;
    if (!enabled() || !ledger.open())
        return undo;
    std::string runId;
    std::int64_t lastRun = 0;
    try
    {
        const nlohmann::json meta = nlohmann::json::parse(ledger.readMeta(kMetaKey));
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
    ledger.writeMeta(kMetaKey,
                     nlohmann::json{{"last_run", lastRun}, {"run_id", ""}, {"undone", runId}}.dump());
    LOG_INFO("整理：撤回运行 " + runId + "，" + std::to_string(undo.changed) + " 条恢复成整理之前的样子");
    return undo;
}
} // namespace affect
