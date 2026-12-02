#ifndef AFFECT_KNOWLEDGE_GUARD_H
#define AFFECT_KNOWLEDGE_GUARD_H

/*
 * 认识账本的代码校验（经历层 E2，ADR-028；设计 §6.2 “代码校验”）。安全护栏，不判断好坏：
 * - 结构：op、kind 在封闭集合里；key 非空、≤ 64 字节、不含空白；
 * - 新条目（ADR-035）：add 一律是全局的习惯（kind=habit、不挂群和人），必须写检索词；
 * - 形状（ADR-035）：写正文时（add / modify）正文是一行“当…时，我…”，“例：”之前 ≤ 80 码点、之后 ≤ 40 码点；
 *   正文与检索词不得有连续 5 个以上的数字（群号、QQ 号），不得含本次材料里出现过的人的昵称；
 *   检索词一行、≤ 120 码点；
 * - 作用域（按 kind/scope/key 找已有的旧条目时）：group 只能是本群；person 的 scope_user 非 0，回想时必须是
 *   本次材料里出现过的人；habit 为全局（scope_group = 0）或本群；person 的 scope_group 同样只能是 0 或本群；
 * - 依据：回想至少带一条；每条形如 decision:<id> / feedback:<id> 且必须存在；
 * - 隐私：正文、检索词与本次材料任一行连续 8 个码点相同即算照抄，不收。
 * 每次至多 8 条改动、教导过的认识回想不能动，这两条依赖账本状态，在 KnowledgeLedger::apply 里查。
 */
#include "KnowledgeLedger.h"

#include <string>
#include <vector>

namespace affect
{
class DecisionStore;

class KnowledgeGuard
{
public:
    static constexpr std::size_t kQuoteRunCodepoints = 8;

    // 单条改动的结构、长度、作用域、依据、照抄检查；不合格时 reason 写一句中文原因
    static bool check(const KnowledgeChange &change, const KnowledgeRunContext &context,
                      std::string &reason);
    // 作用域是否合法（按编号改动已有条目时，ledger 对那一条的实际作用域再查一次）
    static bool scopeLegal(const std::string &kind, std::uint64_t scopeGroup,
                           std::uint64_t scopeUser, const KnowledgeRunContext &context,
                           std::string &reason);
    // text 与 material 任一行连续 kQuoteRunCodepoints 个码点相同
    static bool quotesMaterial(const std::string &text, const std::vector<std::string> &material);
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
