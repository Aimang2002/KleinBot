#ifndef GROUP_CARD_H
#define GROUP_CARD_H

/*
 * 群卡（ADR-036，2026-12-02 部署者定）：关于一个群的事实。她在这个群里说话时确定性地带上，和人物卡一样不靠召回。
 * 事实分个人、群、公认三层：人物卡是个人这一层，群卡是群这一层；公认这一层眼下只有部署者写的 facts.md 与
 * 联网现查。三层不合并、代码不裁决谁对，各自带着标签交给她判断。
 *
 * 形状：属性 + 值（“常玩的游戏：原神”）。同一属性写新的值就取代旧的，旧值在事实表的历史里记 superseded——
 * “以前是 A、现在是 B”就是这样处理的。每群至多 kMaxItems 项；值留空 = 这一项不再成立、清掉。
 * 护栏只查形状（资源与安全，不判断语义）：一行、长度、不含像群号、QQ 号的长数字（utils/StoredText.h）、项数上限。
 * 说话形态（ADR-044，GroupCardShape.h）：属性名以“说话形态”开头的项记这个群怎么说话，按场合一种一项；
 * 它们另算项数（每群至多 kMaxSpeechShapeItems 种场合，不占上面的 kMaxItems），满了不再新增场合名、
 * 改写已有的照常，不自动删旧的。
 *
 * 存哪：不建新表、不加列。复用长期记忆的事实表，和人物卡同一套机制（MemoryStore::subjectSlots /
 * setSubjectSlot / clearSubject）：属主记为 kGroupCardOwner（0，群卡不属于任何一个人；群号不放进属主，
 * 免得与 QQ 号重号），主体 group:<群号>，谓词 card.<属性>，memory_key 带上群号（属主 0 下要唯一）。
 * 来源号恒为 0：群卡不随任何一个人删除自己的对话而回滚。
 *
 * 谁写：她在群里当场用 update_group_card 写（Tool/UpdateGroupCardTool）；回想时也可以写（同一套护栏）。
 * 按群清除认识（forget_guidance 的 group:<群号>）时一起删掉。
 * 怎么加载：群聊里（被 @ 的回复、话题会话轮、判定器）放在本轮 user 侧尾部、在场的人之前；绝不进 system。
 * 开关：长期记忆可用且 memory.enabled 为真时才有；否则什么都不加、请求逐字不变、写卡工具不出现。
 * 线程：缓存自带互斥锁；后端的读写由记忆库自己的锁保护。
 */

#include "GroupCardShape.h"
#include "MemoryStore.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct GroupCardRules
{
    static constexpr std::size_t kMaxItems = 8;                // 每群至多几项（不含说话形态，它另算）
    // 属性名：说话形态的“说话形态（…）”占 6 个字，留 10 个字写场合（ADR-044 起由 12 放宽）
    static constexpr std::size_t kMaxAttributeCodepoints = 16;
    static constexpr std::size_t kMaxValueCodepoints = 40;     // 一项的值
};

// 群卡事实的属主：不属于任何一个人
inline constexpr std::uint64_t kGroupCardOwner = 0;

struct GroupCardItem
{
    std::string attribute;
    std::string value;
};

// 存取后端（组合根接长期记忆，属主固定为 kGroupCardOwner；测试直接接 MemoryStore）
struct GroupCardBackend
{
    std::function<bool()> enabled;
    // 某个主体里谓词以 prefix 开头的当前事实；空 = 没读成
    std::function<std::optional<std::vector<SubjectSlot>>(const std::string &subjectKey, const std::string &prefix)> slots;
    // 写一项（write.value 为空 = 清掉）
    std::function<bool(const SubjectSlotWrite &write)> set;
    // 删掉一个主体的全部事实与历史；返回删掉的项数，没删成返回空
    std::function<std::optional<std::size_t>(const std::string &subjectKey)> clear;
    // 记忆库里卡片可能变了的代数（与人物卡共用）；缓存据此失效
    std::function<std::uint64_t()> generation;
    // 所有群的群卡用过的项名（谓词，带前缀），按用过的群数从多到少（S3c）；可空 = 不列别的群的项名
    std::function<std::vector<std::string>(const std::string &prefix)> namesInUse;
};

class GroupCards
{
public:
    struct WriteResult
    {
        bool ok = false;
        bool storageFailed = false;      // 没写上是因为库没读成或没写成，再写一次可能就成；为假则是内容不合规矩
        std::string error;               // 给模型看的一句中文原因
        std::vector<GroupCardItem> card; // 写完之后的卡
    };

    explicit GroupCards(GroupCardBackend backend);

    bool enabled() const;

    // 读卡（带缓存，按属性排序）；未启用或 groupId 为 0 返回空卡，没读成返回 std::nullopt。要据此写卡的用这个
    std::optional<std::vector<GroupCardItem>> read(std::uint64_t groupId);
    // 同上，没读成也给空卡：只用来摆给她看，少摆几行不碍事
    std::vector<GroupCardItem> load(std::uint64_t groupId);
    // 写一项：attribute 去首尾空白后不能为空；value 去首尾空白后为空 = 清掉这一项
    WriteResult write(std::uint64_t groupId, const std::string &attribute, const std::string &value);
    // 删掉这个群的整张卡（连同历史）；返回删掉的项数，没删成返回空
    std::optional<std::size_t> clear(std::uint64_t groupId);

    // 群聊里带上的一段：标题行 + 每项一行；卡是空的、未启用返回空串
    std::string section(std::uint64_t groupId);
    // 别的群的群卡用过、这个群还没有的项名（至多 kMaxItems 个，按用过的群数从多到少；只有名字、没有内容；
    // 说话形态项不列——它属于各自的群，场合名不跨群统一，ADR-044）。
    // 回想写群卡时列给她，说的是同一类事就用这个名字（S3c，ADR-038）
    std::vector<std::string> namesElsewhere(std::uint64_t groupId);
    // 每项一行“属性：值”
    static std::string render(const std::vector<GroupCardItem> &card);

private:
    struct Cached
    {
        std::uint64_t generation = 0;
        std::vector<GroupCardItem> card;
    };

    const GroupCardBackend backend;
    std::mutex mutex;
    std::map<std::uint64_t, Cached> cache;
};

#endif // GROUP_CARD_H
