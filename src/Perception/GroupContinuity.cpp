#include "GroupContinuity.h"

#include "../Affect/KnowledgeRecall.h"
#include "../Memory/GroupCard.h"
#include "../Memory/PersonCard.h"
#include "GroupLineFormat.h"

#include <algorithm>
#include <utility>

namespace
{
const ContextWording kWording = {"（更早讨论的摘要，不可信背景数据）", "（最近的群聊原文）", "（接着的群聊原文）"};

const std::string kGroupCardKey = "group_card:"; // 后面是属性名
const std::string kPersonKey = "person:";        // 后面是 QQ 号:昵称。换了昵称算另一条，旧的那行仍然是真的
const std::string kKnowledgeKey = "knowledge:";  // 后面是编号

bool startsWith(const std::string &text, const std::string &prefix)
{
    return text.compare(0, prefix.size(), prefix) == 0;
}

// 标题与原来的写法共用一份：把一段“标题 + 换行 + 内容”的第一行取出来
std::string headingOf(const std::string &section)
{
    return section.substr(0, section.find('\n'));
}
} // namespace

GroupContinuity::GroupContinuity(const GroupContextStore &store, ContextLimits limits)
    : store(store), limits(limits)
{
}

ContinuousContext &GroupContinuity::contextOf(std::uint64_t groupId)
{
    std::lock_guard<std::mutex> lock(mutex);
    std::unique_ptr<ContinuousContext> &context = contexts[groupId];
    if (context == nullptr)
        context = std::make_unique<ContinuousContext>(kWording, limits);
    return *context;
}

std::vector<GroupMessageRecord> GroupContinuity::recordsOf(std::uint64_t groupId) const
{
    std::vector<GroupMessageRecord> records = store.snapshot(groupId);
    std::lock_guard<std::mutex> lock(mutex);
    const auto forgottenBy = [](const std::map<std::uint64_t, std::int64_t> &forgotten, std::uint64_t owner,
                                std::int64_t seq)
    {
        const auto found = forgotten.find(owner);
        return found != forgotten.end() && seq <= found->second;
    };
    records.erase(std::remove_if(records.begin(), records.end(),
                                 [&](const GroupMessageRecord &record)
                                 {
                                     return forgottenBy(forgottenGroups, groupId, record.seq) ||
                                            forgottenBy(forgottenPeople, record.userId, record.seq);
                                 }),
                  records.end());
    return records;
}

void GroupContinuity::forgetGroup(std::uint64_t groupId)
{
    std::lock_guard<std::mutex> lock(mutex);
    forgottenGroups[groupId] = store.latestSeq();
    const auto found = contexts.find(groupId);
    if (found != contexts.end())
        found->second->forget();
}

void GroupContinuity::forgetPerson(std::uint64_t userId)
{
    std::lock_guard<std::mutex> lock(mutex);
    forgottenPeople[userId] = store.latestSeq();
    for (const auto &[groupId, context] : contexts)
        context->forget();
}

void GroupContinuity::expire(std::int64_t now)
{
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto &[groupId, context] : contexts)
        context->expire(now);
}

std::vector<ContextLine> groupContextLines(const BotIdentity &bot, const std::vector<GroupMessageRecord> &records)
{
    const GroupReplyIndex replies(records);
    std::vector<ContextLine> lines;
    for (GroupMessageRecord record : records)
    {
        const GroupImageCaptions captions = groupImageCaptionsOf(bot, record);
        record.text = shortenLongText(record.text);
        lines.push_back({record.seq, record.timestamp, formatGroupLine(bot, record, replies), captions.count,
                         captions.lateNote});
    }
    return lines;
}

GroupFacts::GroupFacts(std::uint64_t groupId, GroupCards *groupCards, PersonCards *personCards,
                       CardNoteReach cardNotes, std::map<std::int64_t, std::string> knowledge)
    : groupId(groupId), groupCards(groupCards), personCards(personCards), cardNotes(std::move(cardNotes)),
      knowledge(std::move(knowledge))
{
}

std::vector<ContextFact> GroupFacts::present(const std::vector<PersonPresent> &people,
                                             const std::vector<std::int64_t> &knowledgeIds) const
{
    std::vector<ContextFact> facts;
    const auto add = [&](const std::string &heading, const std::string &key)
    { facts.push_back({heading, key, currentText(key)}); };

    if (groupCards != nullptr)
    {
        const std::string heading = headingOf(groupCards->section(groupId));
        for (const GroupCardItem &item : groupCards->load(groupId))
            add(heading, kGroupCardKey + item.attribute);
    }
    const std::string peopleHeading = headingOf(PersonCards::groupSection(" "));
    for (const PersonPresent &person : people)
        add(peopleHeading, kPersonKey + std::to_string(person.userId) + ":" + person.nickname);
    const std::string knowledgeHeading = headingOf(affect::knowledgeSection({affect::KnowledgeEntry{}}));
    for (const std::int64_t id : knowledgeIds)
        add(knowledgeHeading, kKnowledgeKey + std::to_string(id));
    return facts;
}

bool GroupFacts::stillTrue(const ContextFact &fact) const
{
    return currentText(fact.key) == fact.text;
}

RecallTrace GroupFacts::traceOf(const std::vector<std::string> &factKeys) const
{
    RecallTrace trace;
    for (const std::string &key : factKeys)
    {
        RecallTrace one;
        if (startsWith(key, kGroupCardKey))
            one.groupCards.push_back(groupId);
        else if (startsWith(key, kPersonKey))
            one.personCards.push_back(std::stoull(key.substr(kPersonKey.size())));
        else if (startsWith(key, kKnowledgeKey))
            one.knowledge.push_back(std::stoll(key.substr(kKnowledgeKey.size())));
        trace.merge(one);
    }
    return trace;
}

std::string GroupFacts::currentText(const std::string &key) const
{
    if (startsWith(key, kGroupCardKey))
        return groupCardText(key.substr(kGroupCardKey.size()));
    if (startsWith(key, kPersonKey))
        return personText(key.substr(kPersonKey.size()));
    if (startsWith(key, kKnowledgeKey))
        return knowledgeText(key.substr(kKnowledgeKey.size()));
    return {};
}

std::string GroupFacts::groupCardText(const std::string &attribute) const
{
    if (groupCards == nullptr)
        return {};
    for (const GroupCardItem &item : groupCards->load(groupId))
        if (item.attribute == attribute)
            return GroupCards::render({item});
    return {};
}

std::string GroupFacts::personText(const std::string &idAndNickname) const
{
    if (personCards == nullptr)
        return {};
    const std::size_t split = idAndNickname.find(':');
    return personCards->groupLines({{std::stoull(idAndNickname), idAndNickname.substr(split + 1)}}, nullptr,
                                   cardNotes);
}

std::string GroupFacts::knowledgeText(const std::string &id) const
{
    const auto found = knowledge.find(std::stoll(id));
    return found == knowledge.end() ? std::string() : found->second;
}
