#ifndef GROUP_REFLECTION_SCENE_H
#define GROUP_REFLECTION_SCENE_H

/*
 * 群这种场合的经历：决策按群号取，现场是群缓冲，另有挂在群上的旧认识与群卡（ADR-036）。
 */
#include "ReflectionScene.h"

class GroupContextStore;

namespace affect
{
class DecisionStore;

class GroupReflectionScene : public ReflectionScene
{
public:
    // groups 可空（观察通道关着：没有现场，回想只看她的话与已有读法）；两者都须比本对象活得久
    GroupReflectionScene(const DecisionStore &store, const GroupContextStore *groups);

    // 可空 = 没有群卡，回想照旧只写读法与认识。线程启动前接线一次；cards 须比本对象活得久
    void setGroupCards(GroupCards *cards) { groupCards = cards; }

    ConversationKind kind() const override { return ConversationKind::Multi; }
    const ReflectionWording &wording() const override;
    std::vector<std::uint64_t> places() const override;
    std::vector<DecisionRecord> decisions(std::uint64_t id, std::int64_t after, std::int64_t until, std::size_t limit,
                                          const std::string &afterDecisionId) const override;
    std::vector<GroupMessageRecord> lines(std::uint64_t id) const override;
    std::uint64_t knowledgeGroup(std::uint64_t id) const override { return id; }
    GroupCards *cards() const override { return groupCards; }

private:
    const DecisionStore &store;
    const GroupContextStore *const groups;
    GroupCards *groupCards = nullptr;
};
} // namespace affect

#endif // GROUP_REFLECTION_SCENE_H
