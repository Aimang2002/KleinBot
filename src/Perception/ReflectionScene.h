#ifndef REFLECTION_SCENE_H
#define REFLECTION_SCENE_H

/*
 * 一种场合的经历从哪来、有哪些别的场合没有的东西。回想的调度、积压、进度、写账本不分场合，只经这里取；
 * 要让一种新的场合也回想，写一个实现、由组合根交给 ReflectionService 就行。
 *
 * 一种场合没有的东西用默认实现说“没有”：没有只在那里算数的认识、没有卡片。提示词里对应的几段由 wording 留空。
 * 参数 id 是场合的号（ReflectionPlace::id）。回想的工作线程、定时线程与消息线程都会调用，实现要线程安全。
 */
#include "../Port/Conversation.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class GroupCards;
struct GroupMessageRecord;

namespace affect
{
struct DecisionRecord;
struct ReflectionWording;

class ReflectionScene
{
public:
    virtual ~ReflectionScene() = default;

    virtual ConversationKind kind() const = 0;
    virtual const ReflectionWording &wording() const = 0;

    // 有过决策的那些场合的号
    virtual std::vector<std::uint64_t> places() const = 0;
    // 在那里做的决策：时刻在 (after, until] 内，按（时刻，决策号）升序，至多 limit 条。
    // afterDecisionId 非空时，after 那一秒里决策号大于它的也算
    virtual std::vector<DecisionRecord> decisions(std::uint64_t id, std::int64_t after, std::int64_t until,
                                                  std::size_t limit, const std::string &afterDecisionId) const = 0;
    // 那里还留着的聊天记录，按时间先后
    virtual std::vector<GroupMessageRecord> lines(std::uint64_t id) const = 0;

    // 只在那里算数的认识在账本里挂在哪个群名下；0 = 没有，只看得到、只写得了到处都算的
    virtual std::uint64_t knowledgeGroup(std::uint64_t) const { return 0; }
    // 记着那里的事实的卡片，按 id 读写；空 = 没有
    virtual GroupCards *cards() const { return nullptr; }
};
} // namespace affect

#endif // REFLECTION_SCENE_H
