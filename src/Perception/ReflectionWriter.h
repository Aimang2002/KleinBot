#ifndef REFLECTION_WRITER_H
#define REFLECTION_WRITER_H

/*
 * 回想的结果怎么落：模型的回答 → 读法记成反馈、检验与认识的增改进账本、关于这个场合的事实进它的卡片（群 = 群卡）。
 * 三件事各自独立，一件没写成不影响别的；实时回想与补学习积压走同一条路。
 *
 * 只负责写：什么时候写、写的时候有没有被忘掉、没写成的怎么存，归 ReflectionService 管。
 */
#include "ReflectionMaterial.h"
#include "ReflectionPlace.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

class GroupCards;

namespace affect
{
class DecisionRecorder;
class DecisionStore;
class KnowledgeLedger;
class ReflectionScene;

// 一次回想的结果（日志与工具回复用；没有正文）
struct ReflectionReport
{
    bool ran = false;           // 调过模型
    std::string skipped;        // 没跑的原因（空 = 跑了）
    std::string runId;
    std::string modelLabel;
    std::size_t experiences = 0;
    std::size_t readings = 0;   // 记下的读法
    std::size_t written = 0;    // 账本写入的改动（新增、改写、放下）
    std::size_t checked = 0;    // 账本记下的检验（成立 + 不成立；n/a 不记，ADR-040）
    std::size_t cardWritten = 0; // 群卡写入的项（ADR-036）
    std::size_t rejected = 0;   // 读法 + 检验 + 改动 + 群卡里被挡掉的
    long latencyMs = 0;
    std::int64_t backlogId = 0; // 没成时存进学习积压的编号，或这次补上的那一条（ADR-037）
};

// 群卡的一项说话形态有没有足够的证据（ADR-044 原则二：证据到哪一层就记到哪一层），两步都过才写：
// 1. 材料够不够：群友的文字消息（按 messageKey 去重，只有图片、表情等占位的不算，见 hasWordsBesideLabels）
//    至少 ReflectionRules::kMinShapeEvidenceTexts 条，且来自至少 KnowledgeGuard::kStyleMinSpeakers 个群友
//    （与标记的多人证据同一个数），否则看不出大家通常怎么说话；
// 2. 几个人在用：值里用引号括起的每个标记都通过 KnowledgeGuard::markersHeard（与说话方式同一个核对）。
// utterances 没有值（不知道是谁说的：ADR-044 之前存下的学习积压）时两步都核对不了，不通过。不通过时 reason 写一句中文原因
bool speechShapeHeard(const std::string &value, const std::optional<std::vector<KnowledgeUtterance>> &utterances,
                      std::string &reason);

class ReflectionWriter
{
public:
    ReflectionWriter(const DecisionStore &store, DecisionRecorder &recorder, KnowledgeLedger &ledger);

    // scene 是 place 那种场合。raw 是模型的回答，或上次没写进去的那部分。计数写进 report；
    // 返回没写进库的那部分（空 = 都写成了；被护栏挡掉的不算）
    ReflectionOutput write(const ReflectionScene &scene, const ReflectionPlace &place, const std::string &raw,
                           const ReflectionMaterial &material, ReflectionReport &report);

private:
    enum class CardWrite
    {
        Written,
        Rejected, // 证据不够、照抄、形状不合格、项数满了：再写一次也一样
        Failed    // 库没写进去：值得再写
    };

    std::vector<ReflectionReading> writeReadings(const std::vector<ReflectionReading> &readings,
                                                 const ReflectionMaterial &material, const std::string &head,
                                                 ReflectionReport &report);
    // 检验与增改在账本的同一个事务里，要么都成、要么都没成：返回成了没有
    // knowledgeGroup 见 ReflectionScene
    bool writeKnowledge(std::uint64_t knowledgeGroup, const std::vector<ReflectionCheck> &checks,
                        const std::vector<KnowledgeChange> &authored, const ReflectionMaterial &material,
                        const std::string &head, ReflectionReport &report);
    std::vector<KnowledgeChange> checkChanges(const std::vector<ReflectionCheck> &checks,
                                              const ReflectionMaterial &material, const std::string &head,
                                              ReflectionReport &report) const;
    std::vector<ReflectionGroupFact> writeCard(GroupCards *cards, std::uint64_t cardId,
                                               const std::vector<ReflectionGroupFact> &facts,
                                               const ReflectionMaterial &material, const std::string &head,
                                               ReflectionReport &report);
    CardWrite writeCardItem(GroupCards &cards, std::uint64_t cardId, const ReflectionGroupFact &fact,
                            const ReflectionMaterial &material, std::string &reason);

    const DecisionStore &store;
    DecisionRecorder &recorder;
    KnowledgeLedger &ledger;
};
} // namespace affect

#endif // REFLECTION_WRITER_H
