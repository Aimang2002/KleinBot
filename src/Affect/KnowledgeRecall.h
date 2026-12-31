#ifndef AFFECT_KNOWLEDGE_RECALL_H
#define AFFECT_KNOWLEDGE_RECALL_H

/*
 * 取用（经历层，ADR-029；设计 §7，先于 E3 实施）：认识账本里的认识怎么进到群聊的每一轮。
 *
 * 取什么：全局的 + 这个群的 + 现场的人的（person 认识的 scope_group 为 0 或本群），只取 active 且
 * 强度不低于淡出阈值的条目（强度不随时间变，ADR-034）。热路径只读、不写库。
 * 说话方式（style，ADR-044）不在这里取：它不占判定器 10 条、表达 6 条的名额，单独由 selectStyle 看这一轮
 * 现场里群友有没有在用它的标记（信号密度）决定带不带，只追加在表达请求的认识段最后一行，不进判定器。
 * 挑哪些：教导（作者是 teaching）永远优先——部署者的纠正分量最高；其余按强度降序；截到上限。
 * 怎么排：选中的条目最终按编号升序输出。这样强度被加强、减弱时文本一个字不变，只有条目进出或被改写
 * 才变——认识段在本轮 user 侧尾部，变得越少越好比对、也越稳。
 * 怎么拼：标题行“[你的认识]”，之后一行一条原文，不带编号、强度、来源。标题是机制文本；正文全部来自
 * 账本（她或部署者写的），可执行文件里没有决定她风格的句子。
 *
 * 开关：只在当次 affect.enabled 快照为真、组合根接了账本时取用（与 factsCardFor 同一判据）；
 * 否则、或没有匹配条目时什么都不加，请求与此前逐字相同（不加空标题）。私聊不取用。
 *
 * 对照（评测期，ADR-042）：按（群，本地日期）分两组，对照组的日子只带教导、不带她自己学来的认识，
 * 用来回答“学来的认识有没有用”。分组不落库——由群号与日期随时重算，评测脚本用同一个算法。
 */
#include "KnowledgeLedger.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace affect
{
// 资源预算（代码常量，不是配置）：判定器看得多一些，表达请求只带最要紧的几条
constexpr std::size_t kJudgeKnowledgeMax = 10;
constexpr std::size_t kReplyKnowledgeMax = 6;
// 说话方式按现场信号带（ADR-044）。d = 这一轮现场里含有它任一标记的群友消息条数 / 群友消息总条数：
// 只有 0 < d < kStyleDenseShare 时才可能带，带的概率 p = min(1, kStyleBoost × d)。依据（2026-12-18 离线回放，
// 每格约 24 句，数她以该符号收尾的句数）：群友没人用时不带 0、带 7——没人用就不该带；群友约 8% 的句子用时
// 不带 0、带 9——偶尔用时光靠现场她跟不上，带上又会用过头，所以按密度成比例带；群友约 25% 用时不带 8、
// 带 15——已经常用时光靠现场她就跟得上，再带就超过群友，不再带。无条件带时在长辈群 4/9、工作群 3/10 句乱用。
// 这是资源预算式的代码常量，不是配置；样本小，上线后按实际用量再定
constexpr double kStyleBoost = 2.0;
constexpr double kStyleDenseShare = 0.15;

// 这一轮的范围：哪个群、现场有哪些人（材料窗口里的发言者 + 回复候选）。
// 说话方式（ADR-044）另看这一轮现场里群友说的话：peerTexts 是材料窗口里群友（不含她自己）的消息原文，
// turnKey 是这一轮稳定、不同轮不同的键（只用于确定性的概率判定，不落库、不进日志）。peerTexts 为空 = 不带
struct KnowledgeScope
{
    std::uint64_t groupId = 0;
    std::vector<std::uint64_t> people;
    std::vector<std::string> peerTexts;
    std::string turnKey;
};

// 纯函数：从取用池里按范围挑出至多 max 条（规则见文件头）。范围之外的（别的群的、不在场的人的）、
// 不是 active 的、强度低于 KnowledgeRules::kUseThreshold 的不取；结果按编号升序。
// teachingOnly 为真时先滤掉不是教导的，再照旧挑选
std::vector<KnowledgeEntry> selectKnowledge(const std::vector<RecalledKnowledge> &pool,
                                            const KnowledgeScope &scope, std::size_t max,
                                            bool teachingOnly = false);

// 纯函数：这一轮要不要带一条说话方式（ADR-044）。候选 = active、kind 为 style、强度不低于
// KnowledgeRules::kUseThreshold、全局的条目；teachingOnly（对照组的日子）为真时只留作者是教导的。
// 每个候选取它正文里的标记（KnowledgeGuard::styleMarkers，与回想核对证据同一个函数），算信号密度 d
//（见 kStyleBoost 的说明）；0 < d < kStyleDenseShare 的候选里取 d 最大的一条（并列取编号小的），
// 以概率 p = min(1, kStyleBoost × d) 带上：utils::mix64(utils::fnv1a64("style|" + turnKey)) 的高 53 位
// 映射到 [0,1)，小于 p 才带（先终混：只差末尾几位的键在 FNV-1a 的高位上几乎相同，相邻几轮会扎堆）。
// peerTexts 为空或没有候选时不带
std::optional<KnowledgeEntry> selectStyle(const std::vector<RecalledKnowledge> &pool,
                                          const std::vector<std::string> &peerTexts,
                                          const std::string &turnKey, bool teachingOnly);

// 纯函数：这个群在这一天（本地日期 YYYY-MM-DD）是不是对照组。键 "<群号>|<日期>" 的 FNV-1a 64 位
// 哈希为奇数 = 对照组（只带教导），偶数 = 照常。按（群，日）分块而不是按轮次：同一段对话里两组
// 不会互相模仿。与 scripts/affect_eval/evallib.py 的 holdout_day 必须一致
bool holdoutDay(std::uint64_t groupId, const std::string &localDateIso);

// "[你的认识]\n第一条\n第二条"；没有条目时为空串
std::string knowledgeSection(const std::vector<KnowledgeEntry> &chosen);

// 一轮的认识：判定器与表达请求各一份（上限不同），编号写进决策记录的 state_json
struct KnowledgeCard
{
    std::string judgeSection;
    std::vector<std::int64_t> judgeIds;
    std::string replySection;
    std::vector<std::int64_t> replyIds;
};

// 两条群聊路径共用的装配点：affectEnabled 为假或 ledger 为空（未接线）时全空、不碰账本；
// 否则打开账本（与账本工具同一判据，幂等）后读一次取用池，分别按两个上限挑选。
// teachingOnly（对照组的日子，调用方用 holdoutDay 算）为真时两份都只带教导
// 说话方式按 scope 里的 peerTexts 与 turnKey 由 selectStyle 定；选中的追加在 replySection 的最后一行
//（仍在“[你的认识]”标题下），编号进 replyIds；判定器那一份不带说话方式
KnowledgeCard knowledgeCardFor(bool affectEnabled, KnowledgeLedger *ledger,
                               const KnowledgeScope &scope, bool teachingOnly);

// 这个群里现在取用得到的全部认识，编号 → 正文；不看谁在场，也不截上限。连续上下文（ADR-056）用它核对
// 以前几轮写过的认识还作不作数。参数同 knowledgeCardFor
std::map<std::int64_t, std::string> usableKnowledge(bool affectEnabled, KnowledgeLedger *ledger,
                                                    std::uint64_t groupId, bool teachingOnly);
} // namespace affect

#endif // AFFECT_KNOWLEDGE_RECALL_H
