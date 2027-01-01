#include "GroupReflectionScene.h"

#include "GroupContextStore.h"
#include "../Affect/DecisionStore.h"
#include "../Affect/ReflectionWording.h"

namespace affect
{
GroupReflectionScene::GroupReflectionScene(const DecisionStore &store, const GroupContextStore *groups)
    : store(store), groups(groups)
{
}

const ReflectionWording &GroupReflectionScene::wording() const
{
    return groupReflectionWording();
}

std::vector<std::uint64_t> GroupReflectionScene::places() const
{
    return store.decisionGroups();
}

std::vector<DecisionRecord> GroupReflectionScene::decisions(std::uint64_t id, std::int64_t after, std::int64_t until,
                                                            std::size_t limit, const std::string &afterDecisionId) const
{
    return store.decisionsForGroup(id, after, until, limit, afterDecisionId);
}

std::vector<GroupMessageRecord> GroupReflectionScene::lines(std::uint64_t id) const
{
    return groups != nullptr ? groups->snapshot(id) : std::vector<GroupMessageRecord>();
}
} // namespace affect
