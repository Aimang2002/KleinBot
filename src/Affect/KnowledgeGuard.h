#ifndef AFFECT_KNOWLEDGE_GUARD_H
#define AFFECT_KNOWLEDGE_GUARD_H

/*
 * 认识账本的代码校验（经历层 E2，ADR-028；设计 §6.2 “代码校验”）。安全护栏，不判断好坏：
 * - 结构：op、kind 在封闭集合里；key 非空、≤ 64 字节、不含空白；
 * - 新条目（ADR-035 / ADR-044）：add 一律是全局的习惯或说话方式（kind=habit / style、不挂群和人），
 *   必须写检索词；目前只有回想会写说话方式，教导工具新增的仍是 habit；
 * - 形状（ADR-035）：写正文时（add / modify）正文是一行“当…时，我…”，“例：”之前 ≤ 80 码点、之后 ≤ 40 码点；
 *   正文与检索词不得有连续 5 个以上的数字（群号、QQ 号），不得含本次材料里出现过的人的昵称；
 *   检索词一行、≤ 120 码点；
 * - 说话方式（ADR-044）：正文（“例：”之前）里至少有一个用中文引号“”括起的词或符号（标记，styleMarkers），
 *   没有就不收；对已有条目的改动按那一条自己的 kind 选规则（由 KnowledgeLedger::apply 换好再交来）。
 *   回想写说话方式时，每个标记都要在本次材料里至少 kStyleMinSpeakers 个不同的群友（不含她自己）、合计至少
 *   kStyleMinMessages 条不同的消息里出现过（证据到哪一层就记到哪一层：一个人的说法不算群里的）；不知道材料
 *   是谁说的（ADR-044 之前存下的学习积压，没有说话人）就核对不了，不收。教导不核对群聊证据。照抄检查：先与 habit 同一条规则查原文，
 *   再把正文、检索词与材料都去掉引号符号（保留引号里的文字）查一次——相邻标记拼成的整句、材料里本来带引号
 *   的整句都挡得住；单个标记不超过 kMaxMarkerCodepoints 个码点，自己凑不满照抄的长度；
 * - 作用域（按 kind/scope/key 找已有的旧条目时）：group 只能是本群；person 的 scope_user 非 0，回想时必须是
 *   本次材料里出现过的人；habit 为全局（scope_group = 0）或本群；style 只能是全局（scope_group = 0、
 *   scope_user = 0）；person 的 scope_group 同样只能是 0 或本群；
 * - 依据：回想至少带一条；每条形如 decision:<id> / feedback:<id> 且必须存在；
 * - 隐私：正文、检索词与本次材料任一行连续 8 个码点相同即算照抄，不收（说话方式另去掉引号再查一次，见上）。
 * 每次至多 8 条改动、教导过的认识回想不能动，这两条依赖账本状态，在 KnowledgeLedger::apply 里查。
 */
#include "KnowledgeLedger.h"

#include <optional>
#include <string>
#include <vector>

namespace affect
{
class DecisionStore;

class KnowledgeGuard
{
public:
    static constexpr std::size_t kQuoteRunCodepoints = 8;
    // 说话方式的标记是“一个词或符号”（ADR-044）：至多比照抄的长度少一个码点。再长就是一句话，不算标记，
    // 照常按照抄查——复读的整句因此抄不进正文
    static constexpr std::size_t kMaxMarkerCodepoints = kQuoteRunCodepoints - 1;
    // 说话方式的证据（ADR-044）：每个标记至少几个不同的群友、合计至少几条不同的消息用过。
    // 群卡说话形态看材料够不够时，人数也用 kStyleMinSpeakers（speechShapeHeard）
    static constexpr std::size_t kStyleMinSpeakers = 2;
    static constexpr std::size_t kStyleMinMessages = 3;

    // 单条改动的结构、长度、作用域、依据、照抄检查；不合格时 reason 写一句中文原因
    static bool check(const KnowledgeChange &change, const KnowledgeRunContext &context,
                      std::string &reason);
    // 作用域是否合法（按编号改动已有条目时，ledger 对那一条的实际作用域再查一次）
    static bool scopeLegal(const std::string &kind, std::uint64_t scopeGroup,
                           std::uint64_t scopeUser, const KnowledgeRunContext &context,
                           std::string &reason);
    // text 与 material 任一行连续 kQuoteRunCodepoints 个码点相同
    static bool quotesMaterial(const std::string &text, const std::vector<std::string> &material);
    // 从哪里取标记：认识正文只看“例：”之前（例子是她自己编的）；群卡说话形态的值没有例子这一说，整段都看
    enum class MarkerSpan
    {
        BeforeExample,
        Whole,
    };
    // 说话方式的标记（ADR-044）：用中文引号“”括起的内容，1 到 kMaxMarkerCodepoints 个码点、不全是空白；
    // 按出现顺序、去重。只有半个引号的不算。span 由调用方说明要不要在“例：”处截断。取用（selectStyle）、
    // 回想核对说话方式与群卡说话形态都用这一个函数认标记
    static std::vector<std::string> styleMarkers(const std::string &text, MarkerSpan span);
    // 一个标记在群友的话里出现过几次：不同的说话人几个、不同的消息几条（按 messageKey 去重，不按出现次数）
    struct MarkerSpread
    {
        std::size_t speakers = 0;
        std::size_t messages = 0;
    };
    static MarkerSpread markerSpread(const std::string &marker, const std::vector<KnowledgeUtterance> &utterances);
    // 证据到哪一层记到哪一层（ADR-044）：每个标记都要有至少 kStyleMinSpeakers 个群友、kStyleMinMessages 条
    // 不同的消息；utterances 没有值（不知道是谁说的）时核对不了。不通过时 reason 写一句中文原因。
    // 说话方式的认识与群卡的说话形态共用这一处
    static bool markersHeard(const std::vector<std::string> &markers,
                             const std::optional<std::vector<KnowledgeUtterance>> &utterances, std::string &reason);
    // 没收原因写进日志时的样子：markersHeard 的原因里引着群里的原话，日志不写那个词
    static std::string reasonForLog(const std::string &reason);
    // 正文的形状（ADR-035）：一行“当…时，我…”，可选“例：…”；不合格时 reason 写一句中文原因
    static bool templateShaped(const std::string &text, std::string &reason);
    // 连续数字超过 KnowledgeRules::kMaxDigitRun 个（像群号或 QQ 号）
    static bool hasIdentifierDigits(const std::string &text);
    // text 里出现了 nicknames 中的某一个（去空白后不足 2 个码点的昵称不算：一个字太容易误中）
    static bool mentionsNickname(const std::string &text, const std::vector<std::string> &nicknames);
};

// 依据核对器：decision:<id> 查决策表，feedback:<id> 查反馈表（store 须比返回值活得久）
std::function<bool(const std::string &)> evidenceCheckerFor(const DecisionStore &store);
} // namespace affect

#endif // AFFECT_KNOWLEDGE_GUARD_H
