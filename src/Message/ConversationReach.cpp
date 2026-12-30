#include "ConversationReach.h"

#include <algorithm>
#include <utility>

namespace
{
bool isGroup(const ConversationKindOf &kindOf, const std::string &origin)
{
    return kindOf(origin) == ConversationKind::Multi;
}

// 只看得到在群里说的，不管是哪个群；来源不明的看不到
RecallReach groupsOnly(const ConversationKindOf &kindOf)
{
    RecallReach reach;
    reach.visible = [kindOf](const std::string &origin) { return isGroup(kindOf, origin); };
    return reach;
}

// unknown：记来源之前的，分不清在哪，怎么称呼
std::string nameInGroup(const ConversationKindOf &kindOf, const std::string &here, const std::string &origin,
                        const char *unknown)
{
    const std::optional<ConversationKind> kind = kindOf(origin);
    if (!kind)
        return unknown;
    if (*kind == ConversationKind::Direct)
        return "私聊";
    return origin == here ? "本群" : "别的群";
}

bool othersMaySee(const ConversationKindOf &kindOf, const CardEntrySource &source)
{
    switch (source.othersMayKnow)
    {
    case OthersMayKnow::Yes:
        return true;
    case OthersMayKnow::No:
        return false;
    case OthersMayKnow::Unmarked:
        break;
    }
    // 会话拆分打开之前记的：称呼照常用，备注只给在群里记的
    return source.kind == CardEntryKind::Name || isGroup(kindOf, source.origin);
}
} // namespace

RecallReach automaticReachInGroup(ConversationKindOf kindOf, std::string here)
{
    RecallReach reach = groupsOnly(kindOf);
    reach.nameOf = toolReachInGroup(std::move(kindOf), std::move(here)).nameOf;
    return reach;
}

RecallReach toolReachInGroup(ConversationKindOf kindOf, std::string here)
{
    RecallReach reach;
    reach.nameOf = [kindOf = std::move(kindOf), here = std::move(here)](const std::string &origin)
    { return nameInGroup(kindOf, here, origin, "以前的对话"); };
    return reach;
}

CardNoteReach cardNotesForOthers(ConversationKindOf kindOf, std::string here)
{
    CardNoteReach reach;
    reach.shownToOthers = [kindOf](const CardEntrySource &source) { return othersMaySee(kindOf, source); };
    // 没有私聊记的时不说“私下”：来源不明的也可能是在群里记的
    reach.withheldFact = [kindOf](const std::vector<std::string> &origins) -> std::string
    {
        const bool anyPrivate = std::any_of(origins.begin(), origins.end(), [&kindOf](const std::string &origin)
                                            { return kindOf(origin) == ConversationKind::Direct; });
        return anyPrivate ? "（你私下还记过关于 TA 的事）" : "（你以前还记过关于 TA 的事）";
    };
    reach.nameOf = [kindOf = std::move(kindOf), here = std::move(here)](const std::string &origin)
    { return nameInGroup(kindOf, here, origin, "以前记的"); };
    return reach;
}

OriginNameOf reminderPlacesInGroup(ConversationKindOf kindOf, std::string here)
{
    return [kindOf = std::move(kindOf), here = std::move(here)](const std::string &origin)
    { return nameInGroup(kindOf, here, origin, "以前设的"); };
}

MemoryHandling splitMemoryHandling(ConversationKindOf kindOf)
{
    MemoryHandling handling;
    handling.batching = MemoryBatching::PerConversation;
    handling.knownTo = [kindOf = std::move(kindOf)](const std::string &origin)
    { return isGroup(kindOf, origin) ? groupsOnly(kindOf) : RecallReach{}; };
    handling.currentValue = CurrentValueRule::NewestSource;
    return handling;
}
