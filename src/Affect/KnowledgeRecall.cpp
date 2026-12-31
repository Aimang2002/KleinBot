#include "KnowledgeRecall.h"

#include "KnowledgeGuard.h"
#include "../utils/Hash.h"

#include <algorithm>
#include <set>
#include <utility>

namespace affect
{
namespace
{
bool inScope(const KnowledgeEntry &entry, const KnowledgeScope &scope,
             const std::set<std::uint64_t> &present)
{
    const bool globalOrHere =
        entry.scopeGroup == 0 || (scope.groupId != 0 && entry.scopeGroup == scope.groupId);
    if (entry.kind == "habit")
        return globalOrHere;
    if (entry.kind == "group")
        return scope.groupId != 0 && entry.scopeGroup == scope.groupId;
    if (entry.kind == "person")
        return globalOrHere && entry.scopeUser != 0 && present.count(entry.scopeUser) > 0;
    // 其余种类不取：说话方式（style）不占这里 6 / 10 条的名额，由 selectStyle 按现场信号带（ADR-044）；
    // 不认识的种类也不取（账本只写这四种，这里不猜）
    return false;
}
} // namespace

std::vector<KnowledgeEntry> selectKnowledge(const std::vector<RecalledKnowledge> &pool,
                                            const KnowledgeScope &scope, std::size_t max,
                                            bool teachingOnly)
{
    const std::set<std::uint64_t> present(scope.people.begin(), scope.people.end());
    std::vector<const RecalledKnowledge *> kept;
    for (const RecalledKnowledge &item : pool)
    {
        if (item.entry.status != "active" || item.entry.text.empty())
            continue;
        if (teachingOnly && !item.teaching)
            continue;
        if (item.entry.strength < KnowledgeRules::kUseThreshold)
            continue;
        if (!inScope(item.entry, scope, present))
            continue;
        kept.push_back(&item);
    }
    // 教导优先，其余按强度降序；同强度按编号，保证截断结果确定
    std::sort(kept.begin(), kept.end(), [](const RecalledKnowledge *a, const RecalledKnowledge *b)
              {
                  if (a->teaching != b->teaching)
                      return a->teaching;
                  if (a->entry.strength != b->entry.strength)
                      return a->entry.strength > b->entry.strength;
                  return a->entry.id < b->entry.id;
              });
    if (kept.size() > max)
        kept.resize(max);
    // 输出按编号升序：强度变化只影响谁被截掉，不影响留下的顺序
    std::sort(kept.begin(), kept.end(), [](const RecalledKnowledge *a, const RecalledKnowledge *b)
              { return a->entry.id < b->entry.id; });
    std::vector<KnowledgeEntry> chosen;
    chosen.reserve(kept.size());
    for (const RecalledKnowledge *item : kept)
        chosen.push_back(item->entry);
    return chosen;
}

std::optional<KnowledgeEntry> selectStyle(const std::vector<RecalledKnowledge> &pool,
                                          const std::vector<std::string> &peerTexts,
                                          const std::string &turnKey, bool teachingOnly)
{
    if (peerTexts.empty())
        return std::nullopt;
    const RecalledKnowledge *best = nullptr;
    double bestDensity = 0.0;
    for (const RecalledKnowledge &item : pool)
    {
        if (item.entry.kind != "style")
            continue;
        if (item.entry.status != "active" || item.entry.text.empty())
            continue;
        if (item.entry.scopeGroup != 0 || item.entry.scopeUser != 0)
            continue;
        if (teachingOnly && !item.teaching)
            continue;
        if (item.entry.strength < KnowledgeRules::kUseThreshold)
            continue;
        const std::vector<std::string> markers = KnowledgeGuard::styleMarkers(item.entry.text, KnowledgeGuard::MarkerSpan::BeforeExample);
        if (markers.empty())
            continue;
        std::size_t carrying = 0;
        for (const std::string &text : peerTexts)
            if (std::any_of(markers.begin(), markers.end(),
                            [&text](const std::string &marker) { return text.find(marker) != std::string::npos; }))
                ++carrying;
        const double density = static_cast<double>(carrying) / static_cast<double>(peerTexts.size());
        // 没人用：现场不需要它；用得已经很密：光靠现场她就跟得上，带了反而用过头
        if (density <= 0.0 || density >= kStyleDenseShare)
            continue;
        if (best == nullptr || density > bestDensity ||
            (density == bestDensity && item.entry.id < best->entry.id))
        {
            best = &item;
            bestDensity = density;
        }
    }
    if (best == nullptr)
        return std::nullopt;
    const double probability = std::min(1.0, kStyleBoost * bestDensity);
    // 键是“群号|秒数”，相邻两轮只差末尾几位数字；FNV-1a 最后一步是乘法，这种键的高位几乎不变，直接用会
    // 一段时间内全带或全不带。先终混把各位搅匀，再取高 53 位映射到 [0,1)
    const std::uint64_t hash = utils::mix64(utils::fnv1a64("style|" + turnKey));
    const double draw = static_cast<double>(hash >> 11) * (1.0 / 9007199254740992.0);
    if (draw >= probability)
        return std::nullopt;
    return best->entry;
}

bool holdoutDay(std::uint64_t groupId, const std::string &localDateIso)
{
    return utils::fnv1a64(std::to_string(groupId) + "|" + localDateIso) % 2 == 1;
}

std::string knowledgeSection(const std::vector<KnowledgeEntry> &chosen)
{
    if (chosen.empty())
        return {};
    std::string section = "[你的认识]";
    for (const KnowledgeEntry &entry : chosen)
        section += "\n" + entry.text;
    return section;
}

namespace
{
std::vector<std::int64_t> idsOf(const std::vector<KnowledgeEntry> &chosen)
{
    std::vector<std::int64_t> ids;
    ids.reserve(chosen.size());
    for (const KnowledgeEntry &entry : chosen)
        ids.push_back(entry.id);
    return ids;
}
} // namespace

KnowledgeCard knowledgeCardFor(bool affectEnabled, KnowledgeLedger *ledger,
                               const KnowledgeScope &scope, bool teachingOnly)
{
    KnowledgeCard card;
    if (!affectEnabled || ledger == nullptr)
        return card;
    // 重启后账本要等第一次用到才打开：这里与账本工具同一判据（affect 开着）打开，否则重启后
    // 取用会一直是空的。open() 幂等、失败只试一次
    if (!ledger->open())
        return card;
    const std::vector<RecalledKnowledge> pool = ledger->recallPool(scope.groupId);
    if (pool.empty())
        return card;
    const std::vector<KnowledgeEntry> judge = selectKnowledge(pool, scope, kJudgeKnowledgeMax, teachingOnly);
    std::vector<KnowledgeEntry> reply = selectKnowledge(pool, scope, kReplyKnowledgeMax, teachingOnly);
    std::vector<std::int64_t> replyIds = idsOf(reply);
    if (const std::optional<KnowledgeEntry> style = selectStyle(pool, scope.peerTexts, scope.turnKey, teachingOnly))
    {
        reply.push_back(*style);
        replyIds.push_back(style->id);
    }
    card.judgeSection = knowledgeSection(judge);
    card.judgeIds = idsOf(judge);
    card.replySection = knowledgeSection(reply);
    card.replyIds = std::move(replyIds);
    return card;
}

std::map<std::int64_t, std::string> usableKnowledge(bool affectEnabled, KnowledgeLedger *ledger,
                                                    std::uint64_t groupId, bool teachingOnly)
{
    std::map<std::int64_t, std::string> usable;
    if (!affectEnabled || ledger == nullptr || !ledger->open())
        return usable;
    for (const RecalledKnowledge &item : ledger->recallPool(groupId))
        if (item.entry.strength >= KnowledgeRules::kUseThreshold && (item.teaching || !teachingOnly))
            usable[item.entry.id] = item.entry.text;
    return usable;
}
} // namespace affect
