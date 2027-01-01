#include "KnowledgeChanges.h"

#include "KnowledgeGuard.h"
#include "KnowledgeRows.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace affect
{
using namespace knowledge_rows;

namespace
{
// 强度只留两位小数：检验一步 0.1 / 0.2，免得浮点误差让它在阈值两边来回
double roundStrength(double value)
{
    return std::round(value * 100.0) / 100.0;
}

// 规模上限（ADR-034）：满了就不写，不自动淡掉旧的
std::string fullMessage()
{
    return "这一类认识已满 " + std::to_string(KnowledgeRules::kMaxActivePerScope) + " 条，先整理再加";
}

std::string inactiveMessage(const KnowledgeEntry &entry)
{
    return entry.status == "withdrawn" ? "这一条已经撤回了" : "这一条已经放下了";
}
} // namespace

KnowledgeChangeWriter::KnowledgeChangeWriter(sqlite3 *db, const KnowledgeRunContext &context, std::string runId)
    : db(db), context(context), runId(std::move(runId))
{
}

bool KnowledgeChangeWriter::write(const KnowledgeChange &change, std::int64_t at, std::string &rejected,
                                  KnowledgeRunResult &result)
{
    if (change.op == "merge")
    {
        Merging merging = planMerge(change, at);
        rejected = merging.rejected;
        if (!rejected.empty())
            return true;
        if (!writeMerge(change, merging, at))
            return false;
        result.written.push_back(merging.merged.id);
        result.applied.push_back("merge");
        return true;
    }
    Planned planned = plan(change, at);
    rejected = planned.rejected;
    if (!rejected.empty())
        return true;
    nlohmann::json evidence = evidenceOf(change);
    evidence["ids"] = change.evidence;
    if (!writeVersion(db, planned.entry, planned.isNew, planned.recordedAs, context.origin, evidence, runId, at))
        return false;
    result.written.push_back(planned.entry.id);
    result.applied.push_back(planned.recordedAs);
    return true;
}

nlohmann::json KnowledgeChangeWriter::evidenceOf(const KnowledgeChange &change) const
{
    nlohmann::json evidence = context.note.is_object() ? context.note : nlohmann::json::object();
    if (!change.why.empty())
        evidence["why"] = change.why;
    return evidence;
}

bool KnowledgeChangeWriter::taught(std::int64_t id) const
{
    return authorFrom(historyDesc(db, id)) == "teaching";
}

std::optional<KnowledgeEntry> KnowledgeChangeWriter::locate(const KnowledgeChange &change,
                                                            std::string &rejected) const
{
    if (change.targetId == 0)
        return change.op == "add" ? entryByText(db, change.kind, change.scopeGroup, change.scopeUser, change.text)
                                  : entryByKey(db, change.kind, change.scopeGroup, change.scopeUser, change.key);

    std::optional<KnowledgeEntry> existing = entryById(db, change.targetId);
    if (!existing)
    {
        rejected = "没有这一条";
        return std::nullopt;
    }
    // 护栏是按锁外读到的 kind 过的：这期间它变了（正常不会，kind 写定后不改），这一条按哪套规则
    // 都没核对过，不收
    if (existing->kind != change.kind)
    {
        rejected = "#" + std::to_string(existing->id) + " 在核对之后变了种类，这次不改";
        return std::nullopt;
    }
    // 部署者在私聊里按编号改、撤回：哪个范围都行；在群里只能动全局或本群的（不跨群）。
    // 回想按编号改时同样按本次所在的群查。整理不挂群，放下哪个范围的都行
    const bool anyScope = (teaching() && context.groupId == 0) || context.origin == "consolidation";
    if (!anyScope)
        KnowledgeGuard::scopeLegal(existing->kind, existing->scopeGroup, existing->scopeUser, context, rejected);
    return existing;
}

KnowledgeChangeWriter::Planned KnowledgeChangeWriter::plan(const KnowledgeChange &change, std::int64_t at) const
{
    Planned planned;
    const std::optional<KnowledgeEntry> existing = locate(change, planned.rejected);
    if (!planned.rejected.empty())
        return planned;
    // 教导过的认识，回想不能动（设计 §6.2）：只有新的教导或回滚能改它
    if (existing && !teaching() && taught(existing->id))
    {
        planned.rejected = "教导过的认识，回想不能改";
        return planned;
    }

    if (change.op == "add")
        planned = planAdd(change, existing, at);
    else if (!existing)
        planned.rejected = "没有这一条";
    else if (change.op == "modify")
        planned = planModify(change, *existing, at);
    else if (isCheckOp(change.op))
        planned = planCheck(change, *existing, at);
    else if (change.op == "retire")
        planned = planRetire(*existing);
    else
        planned = planWithdraw(*existing);
    if (!planned.rejected.empty())
        return planned;

    const KnowledgeEntry &entry = planned.entry;
    const bool becomesActive = entry.status == "active" && (!existing || existing->status != "active");
    if (becomesActive && activeInScope(db, entry.kind, entry.scopeGroup, entry.scopeUser) >=
                             KnowledgeRules::kMaxActivePerScope)
        planned.rejected = fullMessage();
    return planned;
}

// same 是这个作用域里已经有的同一句
KnowledgeChangeWriter::Planned KnowledgeChangeWriter::planAdd(const KnowledgeChange &change,
                                                              const std::optional<KnowledgeEntry> &same,
                                                              std::int64_t at) const
{
    if (same && same->status != "active")
        return planModify(change, *same, at); // 不在用的同一句：重新启用
    if (same && teaching())
        return planTaughtAgain(*same, at);
    Planned planned;
    if (same)
    {
        // 回想把已有的一句原样再写一遍不算数：强度只随检验变（ADR-040）
        planned.rejected = "这一条已经有了（#" + std::to_string(same->id) + "）";
        return planned;
    }
    planned.recordedAs = "add";
    planned.isNew = true;
    planned.entry.kind = change.kind;
    planned.entry.scopeGroup = change.scopeGroup;
    planned.entry.scopeUser = change.scopeUser;
    planned.entry.key = change.key;
    planned.entry.text = change.text;
    planned.entry.searchText = change.searchText;
    planned.entry.strength = teaching() ? KnowledgeRules::kTeachingStrength : KnowledgeRules::kReflectionStrength;
    planned.entry.status = "active";
    planned.entry.lastConfirmedAt = at;
    return planned;
}

KnowledgeChangeWriter::Planned KnowledgeChangeWriter::planModify(const KnowledgeChange &change,
                                                                 const KnowledgeEntry &existing,
                                                                 std::int64_t at) const
{
    Planned planned;
    planned.recordedAs = "modify";
    planned.entry = existing;
    planned.entry.text = change.text;
    if (!change.searchText.empty())
        planned.entry.searchText = change.searchText;
    // 她自己改写的保持原强度：抬回初始值的话，一条屡次不成立的认识改几个字就洗白了（ADR-042）
    if (teaching())
        planned.entry.strength = KnowledgeRules::kTeachingStrength;
    planned.entry.status = "active";
    planned.entry.lastConfirmedAt = at;
    return planned;
}

// 部署者把同一句再教一遍：强度回到教导的强度，作者改成教导
KnowledgeChangeWriter::Planned KnowledgeChangeWriter::planTaughtAgain(const KnowledgeEntry &existing,
                                                                      std::int64_t at) const
{
    Planned planned;
    planned.recordedAs = "strengthen";
    planned.entry = existing;
    planned.entry.strength = KnowledgeRules::kTeachingStrength;
    planned.entry.lastConfirmedAt = at;
    return planned;
}

KnowledgeChangeWriter::Planned KnowledgeChangeWriter::planCheck(const KnowledgeChange &change,
                                                                const KnowledgeEntry &existing, std::int64_t at)
{
    Planned planned;
    if (existing.status != "active")
    {
        planned.rejected = inactiveMessage(existing);
        return planned;
    }
    planned.recordedAs = change.op;
    planned.entry = existing;
    double &strength = planned.entry.strength;
    if (change.op == "confirm")
    {
        strength = roundStrength(std::min(KnowledgeRules::kMaxStrength, strength + KnowledgeRules::kConfirmStep));
        planned.entry.lastConfirmedAt = at;
    }
    else
    {
        // 只降强度，不改状态：不成立之后收窄、改写还是放下，由她在回想里定
        strength = roundStrength(std::max(KnowledgeRules::kMinStrength, strength - KnowledgeRules::kContradictStep));
    }
    return planned;
}

// 她自己放下：不再取用，历史留着
KnowledgeChangeWriter::Planned KnowledgeChangeWriter::planRetire(const KnowledgeEntry &existing)
{
    Planned planned;
    if (existing.status != "active")
        planned.rejected = inactiveMessage(existing);
    planned.recordedAs = "retire";
    planned.entry = existing;
    planned.entry.status = "retired";
    return planned;
}

// 部署者撤回：她自己放下的也能再撤回
KnowledgeChangeWriter::Planned KnowledgeChangeWriter::planWithdraw(const KnowledgeEntry &existing)
{
    Planned planned;
    if (existing.status == "withdrawn")
        planned.rejected = inactiveMessage(existing);
    planned.recordedAs = "withdraw";
    planned.entry = existing;
    planned.entry.status = "withdrawn";
    return planned;
}

std::string KnowledgeChangeWriter::whyNotMergeable(std::int64_t id,
                                                   const std::optional<KnowledgeEntry> &source) const
{
    const std::string label = "#" + std::to_string(id);
    if (!source)
        return "没有 " + label + " 这一条";
    if (source->status != "active")
        return label + " 现在不在用";
    if (source->kind == "style")
        return label + " 是说话方式，不参与整理";
    if (source->kind != "habit")
        return label + " 是关于群或人的，这次不动";
    return taught(id) ? label + " 是教导的，不参与合并" : std::string();
}

KnowledgeChangeWriter::Merging KnowledgeChangeWriter::planMerge(const KnowledgeChange &change,
                                                                std::int64_t at) const
{
    Merging merging;
    double strongest = 0.0;
    std::size_t freed = 0; // 被合并的条目里本来就占着“全局习惯”名额的
    for (const std::int64_t id : change.mergeFrom)
    {
        const std::optional<KnowledgeEntry> source = entryById(db, id);
        merging.rejected = whyNotMergeable(id, source);
        if (!merging.rejected.empty())
            return merging;
        strongest = std::max(strongest, source->strength);
        freed += source->scopeGroup == 0 && source->scopeUser == 0 ? 1 : 0;
        merging.sources.push_back(*source);
    }
    // 合成之后的正文和已有的某条一字不差时：那条就是被合并的之一 → 留下它，只并掉其余的；
    // 那条不在用（比如上一次整理被撤回留下的）→ 重新启用它；是别的在用条目、或教导留下的 → 不收
    const std::optional<KnowledgeEntry> same = entryByText(db, "habit", 0, 0, change.text);
    const bool keepsSource =
        same && std::any_of(merging.sources.begin(), merging.sources.end(),
                            [&same](const KnowledgeEntry &source) { return source.id == same->id; });
    if (same && !keepsSource && (same->status == "active" || taught(same->id)))
    {
        merging.rejected = "已经有一样的一条（#" + std::to_string(same->id) + "）";
        return merging;
    }
    if (!keepsSource && activeInScope(db, "habit", 0, 0) + 1 > KnowledgeRules::kMaxActivePerScope + freed)
    {
        merging.rejected = fullMessage();
        return merging;
    }
    merging.isNew = !same;
    merging.merged = same.value_or(KnowledgeEntry{});
    merging.merged.kind = "habit";
    merging.merged.key = change.key;
    merging.merged.text = change.text;
    merging.merged.searchText = change.searchText;
    merging.merged.strength = strongest;
    merging.merged.status = "active";
    merging.merged.lastConfirmedAt = at;
    return merging;
}

bool KnowledgeChangeWriter::writeMerge(const KnowledgeChange &change, Merging &merging, std::int64_t at)
{
    nlohmann::json evidence = evidenceOf(change);
    evidence["merged_from"] = change.mergeFrom;
    if (!writeVersion(db, merging.merged, merging.isNew, "merge", context.origin, evidence, runId, at))
        return false;
    evidence.erase("merged_from");
    evidence["merged_into"] = merging.merged.id; // 新条目写进去之后才有编号
    for (KnowledgeEntry &source : merging.sources)
    {
        if (source.id == merging.merged.id)
            continue; // 留下的就是它自己
        source.status = "retired";
        if (!writeVersion(db, source, false, "retire", context.origin, evidence, runId, at))
            return false;
    }
    return true;
}
} // namespace affect
