#ifndef GROUP_REFLECTION_FIXTURE_H
#define GROUP_REFLECTION_FIXTURE_H

// 只接了群这一种场合的回想服务：大多数回想测试都在一个群里，直接说群号，不必每处写一遍场合
#include "Perception/GroupReflectionScene.h"
#include "Perception/ReflectionService.h"

#include <functional>
#include <utility>
#include <vector>

// 放在基类里，好让它先于服务构造、后于服务析构
struct GroupSceneHolder
{
    affect::GroupReflectionScene scene;
};

class GroupReflectionService : private GroupSceneHolder, public affect::ReflectionService
{
public:
    // 整理不属于哪个群，给的是 0
    using GroupResolver = std::function<Target(std::uint64_t groupId)>;

    GroupReflectionService(affect::DecisionStore &store, affect::DecisionRecorder &recorder,
                           affect::KnowledgeLedger &ledger, const GroupContextStore *groups,
                           const Live<AffectOptions> &affectOptions, const Live<BotIdentity> &bot,
                           GroupResolver resolver, std::function<std::int64_t()> clock)
        : GroupSceneHolder{{store, groups}},
          ReflectionService(store, recorder, ledger, {&scene}, affectOptions, bot,
                            [resolver = std::move(resolver)](const std::optional<affect::ReflectionPlace> &place)
                            { return resolver(place ? place->id : 0); },
                            std::move(clock))
    {
    }

    static affect::ReflectionPlace group(std::uint64_t id) { return {ConversationKind::Multi, id}; }

    void setGroupCards(GroupCards *cards) { scene.setGroupCards(cards); }
    affect::ReflectionReport runNow(std::uint64_t groupId, bool manual)
    {
        return ReflectionService::runNow(group(groupId), manual);
    }
    affect::ReflectionProgress progressOf(std::uint64_t groupId) const
    {
        return ReflectionService::progressOf(group(groupId));
    }
    affect::GroupForgetResult forgetGroup(std::uint64_t groupId) { return forget(group(groupId)); }
    // 0 = 所有有过决策的群
    affect::ReflectionRequest requestNow(std::uint64_t groupId)
    {
        if (groupId == 0)
            return ReflectionService::requestNow(std::nullopt);
        return ReflectionService::requestNow(group(groupId));
    }
    std::vector<std::uint64_t> dueGroups(std::int64_t now)
    {
        std::vector<std::uint64_t> due;
        for (const affect::ReflectionPlace &place : duePlaces(now))
            due.push_back(place.id);
        return due;
    }
};

#endif // GROUP_REFLECTION_FIXTURE_H
