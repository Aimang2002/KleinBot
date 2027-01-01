#ifndef CONSOLIDATOR_H
#define CONSOLIDATOR_H

/*
 * 整理（经历层 S5，ADR-041）：把在用的、不是教导的做法（全局的与早先挂在某个群上的 habit）连同检验记录
 * 交给她理一遍，合并、改写成全局模板或放下；关于群、关于人的旧条目与教导的不动。没有自动调度，只由部署者
 * 经 tidy_guidance 触发。分两步，中间隔着部署者：
 *   1. 出方案（propose）：调模型、核对形状，方案只存在内存里，账本不动。模型没成或输出不可用时没有方案、不进积压；
 *   2. 执行（apply）：只有方案给部署者看过（show）、而且是在更晚的一轮对话里才执行——护栏在代码里，不靠她自觉。
 *      执行不调模型，直接把方案写进账本（一个事务、一个运行号）。
 * 执行过的那一次可以撤回（undoLast），只撤最近一次、只能撤一次。
 *
 * 线程：propose 在回想的工作线程上跑（由 ReflectionService 排队，一次只有一个），其余在调用方的线程上；
 * 方案自有一把锁，调模型与写账本都在锁外。
 */
#include "LearningModel.h"
#include "../Affect/AffectOptions.h"
#include "../Affect/KnowledgeLedger.h"
#include "../utils/Live.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class GroupContextStore;

namespace affect
{
class DecisionStore;
struct ConsolidationInput;

// 出方案或执行方案的结果（ADR-041；日志、工具回复与测试用，没有正文）
struct ConsolidationReport
{
    bool ran = false;         // 调过模型（只有出方案会调）
    std::string skipped;      // 没成的原因（空 = 出了方案 / 执行了）
    std::string runId;        // 执行时：账本里这次整理的运行号（按它可以单独撤回）
    std::string modelLabel;
    std::size_t entries = 0;  // 出方案时交给她看的条目
    std::size_t merged = 0;   // 合并、改写出来的新条目（出方案时是方案里的，执行时是写成的）
    std::size_t retired = 0;  // 放下的旧条目（并进新条目的 + 她直接放下的）
    std::size_t rejected = 0; // 没收的合并与放下
    long latencyMs = 0;
};

// 现在的方案（给部署者看的）
struct ProposalView
{
    enum class State
    {
        None,    // 没有方案
        Running, // 正在出（排着队或模型还没回）
        Ready,   // 有一份，text 是排好版的方案
        Failed   // 上一次没出成，text 是原因
    };
    State state = State::None;
    std::string text;
};

// 撤回上一次整理的结果
struct ConsolidationUndo
{
    bool found = false;      // 有可撤回的整理（执行过、还没撤过）
    std::size_t changed = 0; // 恢复 / 撤回的条目数
};

class Consolidator
{
public:
    // 上次执行的时刻与运行号存在 perception_meta 的这个键下（JSON：last_run、run_id；撤回后 run_id 清空）
    static constexpr const char *kMetaKey = "affect.consolidation";
    // 方案放这么久没执行就作废：账本可能早就变了
    static constexpr std::int64_t kProposalTtlSeconds = 24 * 3600;

    Consolidator(const DecisionStore &store, KnowledgeLedger &ledger, const GroupContextStore *groups,
                 const Live<AffectOptions> &affectOptions, LearningTargetResolver resolver,
                 std::function<std::int64_t()> clock);

    // 出一份方案，取代旧的；没出成时旧的也没了，原因留着给 show 说。soul 是她的人格原文（可空）
    ConsolidationReport propose(const std::string &soul);
    // 现在的方案；Ready 时记下“在哪一轮给部署者看的”（messageId = 那一轮用户消息的编号，0 = 认不出）
    ProposalView show(std::int64_t messageId);
    // 没有方案 / 没给部署者看过 / 就是给他看的那一轮（或认不出是哪一轮）时不执行，skipped 写原因
    ConsolidationReport apply(std::int64_t messageId);
    // 作废方案；返回有没有方案可作废
    bool discard();
    ConsolidationUndo undoLast();

private:
    // 只在内存里，重启就没了：账本的改动 + 给部署者看的文字
    struct Proposal
    {
        std::int64_t createdAt = 0;
        std::string modelLabel;
        std::vector<KnowledgeChange> changes;
        std::string text;
        bool shown = false;
        std::int64_t shownInMessage = 0;
    };

    bool enabled() const { return affectOptions.get()->enabled; }
    ConsolidationInput inputFrom(const std::string &soul) const;
    // 调模型、核对、排版；没成返回空，report.skipped 写原因
    std::optional<Proposal> draft(const std::string &soul, ConsolidationReport &report);
    // 取走可以执行的方案（取走就没了）；现在不能执行返回空，refused 写原因
    std::optional<Proposal> takeApproved(std::int64_t messageId, std::string &refused);
    void dropExpiredLocked();
    // 执行成了：数出写成了几条、放下了几条
    void countApplied(const std::vector<KnowledgeChange> &changes, const KnowledgeRunResult &result,
                      ConsolidationReport &report) const;
    std::vector<std::string> bufferNicknames() const; // 各个有过决策的群的缓冲里出现过的昵称（挡正文写人）

    const DecisionStore &store;
    KnowledgeLedger &ledger;
    const GroupContextStore *const groups;
    const Live<AffectOptions> &affectOptions;
    const LearningTargetResolver resolver;
    const std::function<std::int64_t()> clock;

    std::mutex mutex; // 护住下面两项
    std::optional<Proposal> proposal;
    std::string failure; // 上一次没出成方案的原因（出成了或作废后清空）
};
} // namespace affect

#endif // CONSOLIDATOR_H
