#ifndef AFFECT_REFLECTION_H
#define AFFECT_REFLECTION_H

/*
 * 回想（经历层 E3，ADR-030；设计 §6.0 学习观、§6.2）的纯函数部分：输入怎么拼成 prompt、模型输出
 * 怎么解析与校验。不碰数据库、不调模型、不看时钟——材料的装配与调度在 Perception/ReflectionService。
 *
 * 她事后把最近几次经历（场合、她的打算、她说的话、之后的现场、已有的读法）连同一段她没参与的群聊、
 * 她现在的认识、她的人格与事实一起看一遍，用第一人称写两样东西：
 *   - 每次经历的读法（polarity 好 / 尴尬 / 坏 / 看不出），记成那次决策的反馈（source=self_reflection）；
 *     沉默、离场也是经历（2026-11-21 部署者定规：她的每个动作都该回想），一样写读法；
 *   - 检验（ADR-040）：每次经历里当时用着的认识，这一次成立不成立（held / failed / n/a）；代码据此按固定
 *     步长改强度、记一行历史。强度只从这里变；
 *   - 认识的增改（add / modify / retire），交给账本 apply；新写的一律是全局的“当…时，我…”（ADR-035）；
 *     说话方式写成 kind=style（ADR-044）：只有群友里至少两个人、合计至少三条消息用过的标记才收；
 *     不成立的认识怎么办（收窄、改写、放下）由她定；
 *   - 这个群的群卡（ADR-036）：关于这个群的事实（属性 + 值），由装配方交给群卡写入（同样的护栏）；
 *     其中“说话形态（<场合>）”各项记这个群怎么说话（ADR-044）：提示里只给名字不给旧值，值为空的不收；
 *     本次材料里群友的文字消息不足 kMinShapeEvidenceTexts 条、或只有一个人在说时，这几项一律不写（在装配方核对）。
 * 什么算好、什么算坏、哪次经历印象深到值得写成认识，由她判断；这里的提示只讲机制与学习观的规矩
 *（设计 §6.0：强信号才写、看别人的先低强度再靠后果验证、部署者的话分量重但不是命令、与人格事实冲突不写），
 * 不写她该怎么做人。隐私：读法与认识都是派生文本，照抄现场原文、写了号码的由 utils/StoredText.h 的检查挡掉。
 */
#include "KnowledgeLedger.h"
#include "ReflectionWording.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace affect
{
// 规则常量（资源预算与护栏，不是配置）
struct ReflectionRules
{
    // 按积压调度（ADR-033）：待回想的经历攒够一批（kExperiencesPerRun），或最早一次已等了 kMaxWaitSeconds，
    // 就自动回想；两次之间至少隔 kMinGapSeconds。没有当日次数上限：经历要在原料过期（kLookbackSeconds）前消化完
    static constexpr std::int64_t kMaxWaitSeconds = 6 * 3600;  // 最早一次待回想的经历最多等这么久
    static constexpr std::int64_t kMinGapSeconds = 30 * 60;    // 每群两次自动回想之间至少隔这么久（模型调用预算）
    static constexpr std::int64_t kAftermathSeconds = 20 * 60; // 后续窗口：她那句之后至少这么久才算“后来怎样”已定
    static constexpr std::size_t kAftermathMessages = 30;      // 每次经历之后至多带这么多条现场
    static constexpr std::size_t kBystanderMessages = 60;      // 她没参与的群聊至多这么多条
    static constexpr std::size_t kExperiencesPerRun = 10;      // 一次回想至多看几次经历（沉默也算经历）；攒够这么多就到期
    static constexpr std::size_t kMaxReadings = 16;           // 模型一次最多给的读法条数（多的丢弃）
    static constexpr std::size_t kMaxReadingCodepoints = 120;  // 读法一句的上限（与计划 v2 的派生字段一致）
    static constexpr long kTimeoutMs = 120000;                 // 模型调用超时：后台任务，可以等久一点（2026-11-22 真机 60 秒不够）
    static constexpr std::int64_t kLookbackSeconds = 24 * 3600; // 游标不早于这么久之前：群缓冲只留 24 小时，更早的经历没有现场可看，作废（记 WARNING）
    static constexpr std::int64_t kRetrySeconds = 30 * 60;     // 模型没返回后的退避：没有它会每分钟再来一次长调用（2026-11-22 真机）
    // 一次回想至多新增几条说话方式（kind=style 的 add，ADR-044；多的丢弃、计入挡掉）。它们仍算在
    // KnowledgeRules::kMaxChangesPerRun 之内
    static constexpr std::size_t kMaxStyleAddsPerRun = 1;
    static constexpr std::size_t kMaxGroupCardWrites = 4;      // 一次回想至多改群卡事实的几项（多的丢弃，ADR-036；说话形态另算，ADR-044）
    // 改写群卡的说话形态至少要看到几条群友的文字消息（ADR-044；按消息去重，不算她自己的话，不算只有图片、
    // 表情这类占位的消息）：再少就看不出“大家通常怎么说话”，已有的值保持不动。资源预算式的代码常量，不是配置。
    // 10 是先取的值，没有单独验证过：介于 2026-12-25 查到的线上出错那次（群友文字 0 条）与离线对比里写得正常的
    // 段（16 条以上）之间。离线里只有 5 条、9 条文字的两段，模型在新提示词下仍然各写了一项，靠这道门槛才挡掉——
    // 说明不能只指望提示词，不说明 10 这个数合适。样本小，之后按实际再定
    static constexpr std::size_t kMinShapeEvidenceTexts = 10;
    static constexpr std::size_t kMaxChecks = KnowledgeRules::kMaxChecksPerRun; // 一次回想至多几条检验（多的丢弃）
};

// 一条现场（已经格式化成一行的群聊材料，和它的原文——原文只用来挡照抄，不进 prompt 以外的地方）
struct ReflectionLine
{
    std::string line; // 经 GroupLineFormat 的一行
    std::string raw;  // 这条消息的原文
};

// 一次经历：一次决策加上她的话、之后的现场、已有的读法
struct ReflectionExperience
{
    std::string decisionId;
    std::int64_t at = 0;            // 她说那句的时刻（执行记录的时间）
    std::string timeText;           // 本地时间 HH:MM（由装配方给）
    std::string source;             // engagement_turn / at_reply / …
    std::string occasion;           // 计划 v2 的场合（可空）
    std::string action;             // 计划的动作：group_say / reply / no_reply / leave_topic
    std::string move;               // 计划 v2 的做法（可空）
    bool shadow = false;            // 影子期：判定器的计划没有生效，她做的是基线路径的事
    bool spoke = false;             // 她开口了（执行记录有她的话）
    std::string spoken;             // 她实际说出口的话（执行记录）；没开口为空
    std::vector<ReflectionLine> aftermath; // 她那句之后的现场（可空：原文已过期）
    // 已有的读法：feedback_id + 读法文字（当场察觉等）
    std::vector<std::pair<std::string, std::string>> readings;
    // 当时用着的认识（ADR-040）：判定器读到的（决策记录的 knowledge_ids）与表达时拿到的（执行记录的
    // recall_json），去重、升序；装配方只留下现在还在“她现在的认识”里的
    std::vector<std::int64_t> knowledgeIds;
    // 沉默的代价（ADR-040）：她没开口的经历，之后的后续窗口（kAftermathSeconds）里有几条消息 @ 她、
    // 提到她的名字或引用她说过的话。只标事实，好坏由她读。afterKnown 假 = 现场已不在，数不了
    bool afterKnown = false;
    std::size_t calledAfter = 0;
};

// 她现在的认识（本群范围内有效的）
struct ReflectionKnowledge
{
    std::int64_t id = 0;
    std::string kind;
    std::uint64_t scopeGroup = 0;
    std::uint64_t scopeUser = 0;
    std::string text;
    bool teaching = false; // 教导过的：回想改不了，prompt 里标出来
    double strength = 0.0;
    int held = 0;          // 检验记录：正文写定以来成立、不成立各几次（ADR-040）
    int failed = 0;
};

// 这条认识该不该单独列出来要她处理：不是教导的、有过不成立、强度已低于 kReviewThreshold
bool needsReview(const ReflectionKnowledge &item);

// 在场的人：QQ 号与昵称快照（person 认识只能写给他们）
struct ReflectionPerson
{
    std::uint64_t userId = 0;
    std::string nickname;
};

// 一次回想的全部输入
struct ReflectionInput
{
    std::uint64_t placeId = 0;     // 场合的号（群号）
    std::string botName;
    std::string soul;              // 她的人格原文（可空）
    std::string deployerFacts;     // 关于她的事实原文（可空）
    std::string sceneNote;         // 此刻（sceneFactsNote）
    std::string managerNickname;   // 部署者在这个群的昵称（可空 = 他没在材料里出现）
    std::vector<ReflectionExperience> experiences;
    std::vector<ReflectionLine> bystander; // 她没参与的一段群聊
    std::vector<ReflectionKnowledge> knowledge;
    // 这个群现在的群卡：属性 → 值（ADR-036；可空 = 还没有或群卡没接线）
    std::vector<std::pair<std::string, std::string>> groupCard;
    // 别的群的群卡用过、这个群还没有的项名（S3c，ADR-038；可空）：说的是同一类事就用这个名字
    std::vector<std::string> groupCardNamesElsewhere;
    std::vector<ReflectionPerson> people;
};

// 模型输出：读法
struct ReflectionReading
{
    std::string decisionId;
    std::string reading;
    std::string polarity; // good / awkward / bad / unclear
    double confidence = 0.0;
};

// 模型输出：群卡的一项（value 为空 = 清掉这一项）
struct ReflectionGroupFact
{
    std::string attribute;
    std::string value;
};

// 模型输出：一条检验（某次经历里用着的某条认识，这一次成立不成立）
struct ReflectionCheck
{
    std::int64_t id = 0;
    std::string decisionId;
    std::string result; // held / failed / n/a
};

struct ReflectionOutput
{
    std::vector<ReflectionReading> readings;
    std::vector<ReflectionCheck> checks; // 至多 kMaxChecks 条
    std::vector<KnowledgeChange> changes; // 已翻成账本的改动请求（key 为空时由装配方补）
    // 事实至多 kMaxGroupCardWrites 项、说话形态至多 kMaxSpeechShapeItems 项（各算各的，ADR-044）；
    // 说话形态值为空的不收（观察不到 ≠ 否定）；护栏在群卡写入时查，说话形态的证据由装配方核对
    std::vector<ReflectionGroupFact> groupCard;

    bool empty() const { return readings.empty() && checks.empty() && changes.empty() && groupCard.empty(); }
};

// 固定的回想提示（机制与学习观的规矩，不写她该怎么做人）。共用的话里插上 place 这种场合自己的几段
std::string reflectionSystemPrompt(const ReflectionWording &place = groupReflectionWording());
// 用户侧：她是谁、关于她的事实、此刻、她现在的认识、这个场合的卡片、在场的人、待回想的经历、她没参与的现场
std::string reflectionUserPrompt(const ReflectionInput &input, const ReflectionWording &place = groupReflectionWording());

// 解析模型原文：只按 JSON 解析（去掉围栏与前后杂文），结构不对返回空、error 写原因。
// 读法超过 kMaxReadings 条、检验超过 kMaxChecks 条、改动超过 KnowledgeRules::kMaxChangesPerRun 条的多余部分丢弃；
// 改动里的 id 翻成 targetId，scope_group / scope_user 原样带出，由账本按规矩核对；
// 她的 withdraw 一律读成 retire（撤回是部署者的事，她自己是放下）
std::optional<ReflectionOutput> parseReflection(const std::string &raw, std::string &error);
// 写回模型输出的同一种 JSON（parseReflection 读得回来）：没写进库的那部分存进学习积压用
std::string reflectionOutputJson(const ReflectionOutput &output);

// 读法的代码校验（护栏，不判断好坏）：decision_id 在本次经历里、polarity 在封闭集合里、
// 一行且不超过上限、不照抄材料（material = 本次全部现场原文）；不合格返回 false 并写原因
bool checkReading(const ReflectionReading &reading, const std::vector<std::string> &decisionIds,
                  const std::vector<std::string> &material, std::string &reason);

// 检验的代码校验（护栏，不判断对错）：result 在封闭集合里、decision_id 在本次经历里、id 是那次经历
// 当时用着的认识（used：经历编号 → 当时用着的认识编号）；不合格返回 false 并写原因
bool checkCheck(const ReflectionCheck &check, const std::map<std::string, std::vector<std::int64_t>> &used,
                std::string &reason);

// 回想新写的认识没有 key 时由此生成：正文的短哈希。是不是同一句由账本比当前正文，不看 key
std::string reflectionKey(const std::string &text);
} // namespace affect

#endif // AFFECT_REFLECTION_H
