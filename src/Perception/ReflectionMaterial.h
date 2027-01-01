#ifndef REFLECTION_MATERIAL_H
#define REFLECTION_MATERIAL_H

/*
 * 一次回想的材料：从聊天现场里切出她要看的几段（cutScene），以及发给模型的请求和处理结果时要用的
 * 上下文（ReflectionMaterial），后者没成时原样存进学习积压。
 *
 * 切现场只认一份按时间先后的聊天记录，不管它从哪来：换一种场合，换的是取记录的那一步，这里不用动。
 * 不调模型、不碰库、不看时钟。
 */
#include "../Affect/KnowledgeLedger.h"
#include "../Affect/Reflection.h"
#include "../Port/BotIdentity.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

struct GroupMessageRecord;

namespace affect
{
// 从现场里切出来的几段。每次经历之后的现场直接写进那次经历（aftermath、calledAfter）
struct SceneCut
{
    std::vector<ReflectionLine> bystander;     // 她没参与的一段群聊
    std::vector<std::string> texts;            // 上面与各次经历的全部现场原文：挡照抄用
    std::vector<KnowledgeUtterance> utterances; // 其中群友说的话，带说话人，按消息去重（ADR-044）
    std::map<std::uint64_t, std::string> people; // 出现过的群友（不含她自己）与最后看到的昵称
    std::string managerNickname;               // 部署者在这里的昵称；没说过话为空
};

SceneCut cutScene(const std::vector<GroupMessageRecord> &records, const BotIdentity &identity,
                  std::vector<ReflectionExperience> &experiences);

// 一次回想发给模型的东西与处理结果要用的；没成时原样存进学习积压（ADR-037）
struct ReflectionMaterial
{
    std::string systemPrompt;
    std::string userPrompt;
    std::vector<std::string> decisionIds;
    std::vector<std::string> sceneTexts; // 全部现场原文：挡照抄用
    // 材料里群友说的话，带说话人、按消息去重（说话方式与说话形态的证据，ADR-044）。没有值 = ADR-044 之前存下的学习积压，
    // 不知道是谁说的：那次重发写的说话方式与群卡的说话形态一条都不收，其余照旧
    std::optional<std::vector<KnowledgeUtterance>> utterances;
    std::vector<std::string> nicknames; // 行为与群卡里都不写在场的人（ADR-035 / ADR-036）
    std::set<std::uint64_t> presentUsers;
    std::size_t experiences = 0;
    // 每次经历当时用着的认识（经历编号 → 认识编号）：检验只能针对它们（ADR-040）。
    // 旧的积压没有这一项：读出来是空的，那次重发的检验一条都不收
    std::map<std::string, std::vector<std::int64_t>> used;
    // 模型回过、还没写进去的那部分（reflectionOutputJson）与回答它的模型；空 = 还没有回答
    std::string answer;
    std::string answeredBy;
};

// 存进学习积压的上下文（两段提示词另存，不在里面）；读不懂返回 false
std::string materialContextJson(const ReflectionMaterial &material);
bool readMaterialContext(const std::string &text, ReflectionMaterial &material);
} // namespace affect

#endif // REFLECTION_MATERIAL_H
