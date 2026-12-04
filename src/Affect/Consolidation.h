#ifndef AFFECT_CONSOLIDATION_H
#define AFFECT_CONSOLIDATION_H

/*
 * 整理（经历层 S5，ADR-041）的纯函数部分：输入怎么拼成 prompt、模型输出怎么解析。不碰数据库、不调模型、
 * 不看时钟——条目的装配、调度与写入在 Perception/ReflectionService（proposeNow 出方案、applyProposal 执行）。
 *
 * 认识是永久的（ADR-034），账本只进不出：同一件事会写成好几条，早先写的还挂在某个群上、没写成
 * “当…时，我…”（ADR-035 之前）。整理把她现在记着的做法连同检验记录（ADR-040）交给她自己理一遍，
 * 她写两样东西：
 *   - merges：几条说同一件事的合成一条；单独一条没写成模板的，也经它改写（from 里只有它自己）。
 *     合并出来的一律是全局的“当…时，我…”；
 *   - retires：改写不成一个做法的放下。
 * 哪几条算同一件事、矛盾的留哪条，由她判断；这里的提示只讲机制与写法。部署者教的条目只供对照，
 * 关于群、关于人的旧条目不交给她（它们是事实，不是做法）。
 */
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace affect
{
// 规则常量（资源预算与护栏，不是配置）
struct ConsolidationRules
{
    static constexpr std::size_t kMaxMerges = 80;  // 模型一次最多给的合并条数（多的丢弃）
    static constexpr std::size_t kMaxRetires = 80; // 模型一次最多给的放下条数（多的丢弃）
};

// 待整理的一条：在用的、不是教导的做法
struct ConsolidationEntry
{
    std::int64_t id = 0;
    bool scoped = false; // 早先写的、只在某个群里算（prompt 里只说“只在某个群”，不给群号）
    std::string text;
    int held = 0;        // 检验记录（ADR-040）
    int failed = 0;
};

struct ConsolidationInput
{
    std::string soul; // 她的人格原文（可空）
    std::vector<ConsolidationEntry> entries;
    // 部署者教的（编号 + 正文）：不参与整理，只供对照
    std::vector<std::pair<std::int64_t, std::string>> taught;
};

struct ConsolidationMerge
{
    std::vector<std::int64_t> from;
    std::string text;
    std::string searchText;
    std::string why;
};

struct ConsolidationRetire
{
    std::int64_t id = 0;
    std::string why;
};

struct ConsolidationOutput
{
    std::vector<ConsolidationMerge> merges;
    std::vector<ConsolidationRetire> retires;
};

// 方案里的一处（给部署者看的）：sources 是被动到的旧条目（编号 + 原文）；retire 为真 = 放下，否则是
// 合并（多于一条）或改写（只有一条）成 text
struct ProposalItem
{
    std::vector<std::pair<std::int64_t, std::string>> sources;
    std::string text;
    std::string why;
    bool retire = false;
};

// 方案排成给部署者看的文字（代码排版，原样发给他，不经她转述）：每处写明动哪几条、原文、新的正文
std::string consolidationProposalText(const std::vector<ProposalItem> &items);

// 固定的整理提示（机制与写法，不写她该怎么做人）
std::string consolidationSystemPrompt();
// 用户侧：她是谁、待整理的认识（编号、范围、检验记录、正文）、部署者教的
std::string consolidationUserPrompt(const ConsolidationInput &input);

// 解析模型原文：只按 JSON 解析（去掉围栏与前后杂文），结构不对返回空、error 写原因。
// from 里不是正整数的丢掉，id 不是正整数的放下丢掉；超过上限的多余部分丢弃。形状与语义的核对在账本
std::optional<ConsolidationOutput> parseConsolidation(const std::string &raw, std::string &error);
} // namespace affect

#endif // AFFECT_CONSOLIDATION_H
