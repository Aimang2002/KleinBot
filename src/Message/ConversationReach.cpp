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

CardNoteReach cardNotesInGroup(ConversationKindOf kindOf, std::string here)
{
    CardNoteReach reach;
    reach.shownUnasked = [kindOf](const std::string &origin) { return isGroup(kindOf, origin); };
    // 只有来源不明的时不说“私下”：那些也可能是在群里记的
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

MemoryHandling splitMemoryHandling(ConversationKindOf kindOf)
{
    MemoryHandling handling;
    handling.batching = MemoryBatching::PerConversation;
    handling.knownTo = [kindOf = std::move(kindOf)](const std::string &origin)
    { return isGroup(kindOf, origin) ? groupsOnly(kindOf) : RecallReach{}; };
    handling.currentValue = CurrentValueRule::NewestSource;
    return handling;
}
