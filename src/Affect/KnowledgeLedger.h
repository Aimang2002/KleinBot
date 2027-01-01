#ifndef AFFECT_KNOWLEDGE_LEDGER_H
#define AFFECT_KNOWLEDGE_LEDGER_H

/*
 * 认识账本（经历层 E2，ADR-028；设计 §6.3）：她从经历里整理出的认识，当前值 + 只增不删的历史。
 * 照搬长期记忆结构化事实层的做法（memory_current_facts / memory_fact_history），存储归情感模块
 * 自己：表 affect_knowledge（当前）与 affect_knowledge_history（每次变化一行），与决策库同一个
 * SQLite 文件、独立连接。
 *
 * 延迟打开（ADR-023 稳定外壳，与 DecisionStore 同一做法）：对象始终构造，构造时不碰数据库；第一次
 * open() 才打开连接、建表。affect.enabled 为真时，账本工具、取用（KnowledgeRecall：群聊两条路径与判定器
 * 读认识时）与回想服务都会调用 open()；affect 没启用过就没有这两张表。打开失败只试一次。未打开时读写方法
 * 返回失败 / 空结果，不会自行打开。
 *
 * 状态三种（ADR-040）：active（在用）、retired（她自己在回想里放下的）、withdrawn（部署者撤回的）。
 * 强度的意思是“被检验过多少次”：回想对一次经历里用着的认识下结论，成立 +0.1（confirm）、不成立 −0.2
 *（contradict），上下限 0.1–1.0；强度不随时间变，也不因为低而自动改状态——不成立之后怎么办（收窄、改写、
 * 放下）由她在回想里定。
 *
 * 整理（ADR-041）：来源 consolidation 的一次运行只做两件事——merge（把几条做法合成一条全局的模板：新增
 * 一条，强度取被合并条目里最高的；被合并的记 retired，历史里记下去向 merged_into）与 retire。合并只收
 * 在用的、不是教导的 habit；关于群、关于人的旧条目与说话方式（style，ADR-044）不动。合成之后的正文和已有的某条一字不差时不另起一条：
 * 那条是被合并的之一就留下它，那条不在用就重新启用，是别的在用条目才不收。一次整理可以按运行号单独
 * 撤回（undoRun）。
 *
 * 写入只有一个入口 apply()：一次运行（一次回想、一次教导、一次整理）的若干条改动先经 KnowledgeGuard 的代码校验
 *（含依据核对，只读决策库；在取账本锁、开写事务之前做完，所以账本锁与库文件写锁不和决策库的锁嵌套），
 * 再在锁内按账本状态检查（教导过的认识回想不能动、作用域已满不再新增），合格的在一个事务里写入，带同一个
 * 运行号；不合格的单条丢弃并说明原因，其余照常写入。回滚只追加历史行，历史永不删除；唯一例外是按人、
 * 按群清除（forgetPerson / forgetGroup），与长期记忆的 clearUser 一样连同历史一起删。
 *
 * 隐私（设计 §8）：账本里只有她（或部署者教她）的派生文字与依据 id，没有群友原文；本类的日志只写
 * 条数与 id，不写正文。
 */
#include "../../Library/nlohmann/json.hpp"
#include "../Persistence/SqliteConnection.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace affect
{
// 账本的规则常量：资源预算与安全护栏（设计 §6.2 / §6.3），不是配置。
// 认识是永久的（ADR-034）：强度不随时间变，只在有证据时变（回想的检验、教导写入）；没有遗忘。
// 每作用域至多 200 条 active，满了拒绝新增，不自动淡掉旧的。
// 行为模板化（ADR-035）：新写的一律是全局的习惯或说话方式，正文写成“当…时，我…。”，可选再接“例：…”
struct KnowledgeRules
{
    static constexpr std::size_t kMaxTextCodepoints = 80;        // 认识正文（“例：”之前的部分）
    static constexpr std::size_t kMaxExampleCodepoints = 40;     // 正文后可选的“例：…”（ADR-035）
    static constexpr std::size_t kMaxSearchTextCodepoints = 120; // 检索词
    static constexpr std::size_t kMaxKeyBytes = 64;
    static constexpr std::size_t kMaxChangesPerRun = 8;  // 一次运行里她写的改动（add / modify / retire / withdraw …）
    static constexpr std::size_t kMaxChecksPerRun = 40;  // 一次运行里的检验（confirm / contradict），与上一项分开计数
    static constexpr std::size_t kMaxConsolidationChanges = 160; // 一次整理里的改动（merge / retire）：要过一遍全部条目，上限单独算
    static constexpr std::size_t kMaxMergeSources = 12;  // 一条合并至多并掉几条
    static constexpr std::size_t kMaxActivePerScope = 200;
    static constexpr double kUseThreshold = 0.15;    // 强度低于它不再取用（多次不成立的结果，不是时间）；状态不变，等她处理
    static constexpr double kTeachingStrength = 1.0; // 教导写入与改写的强度
    static constexpr double kReflectionStrength = 0.6; // 回想新增的初始强度
    static constexpr double kConfirmStep = 0.1;        // 检验成立一次（confirm）
    static constexpr double kContradictStep = 0.2;     // 检验不成立一次（contradict）：错的改得快
    static constexpr double kMinStrength = 0.1;        // 检验能把强度压到的下限
    static constexpr double kMaxStrength = 1.0;
    static constexpr double kReviewThreshold = 0.3;    // 有过不成立且强度低于它：下次回想单独列出来要她处理
};

// 当前表一行
struct KnowledgeEntry
{
    std::int64_t id = 0;     // 编号（账本工具的 id / replaces）
    std::string kind;        // habit / style / group / person（style 是说话方式，ADR-044；group、person 是旧条目）
    std::uint64_t scopeGroup = 0; // 0 = 全局
    std::uint64_t scopeUser = 0;  // 只有 person 非 0
    std::string key;         // 写入时定下，之后不变：改写只换正文，所以认同一句要比 text，不能比它
    std::string text;        // 第一人称的一句认识
    std::string searchText;  // 检索词（存着备用：取用眼下不做文本召回，不读它）
    double strength = 0.0;   // 0–1；不随时间变，取用直接看它
    std::string status;      // active / retired / withdrawn（旧库里可能还有 faded：读得出、不取用）
    int version = 0;
    std::int64_t createdAt = 0;
    std::int64_t updatedAt = 0;
    std::int64_t lastConfirmedAt = 0; // 上次写入、检验成立或改写的时刻：只用于显示与回滚，不参与计算
};

// 历史表一行：每次变化的结果状态
struct KnowledgeHistoryRow
{
    std::int64_t id = 0;
    std::int64_t knowledgeId = 0;
    int version = 0;
    std::string text;
    std::string searchText;
    double strength = 0.0;
    std::string status;
    // add / modify / confirm / contradict / retire / withdraw / strengthen（教导把同一句再教一遍）/
    // merge（整理合并出来的新条目）/ rollback；旧行里还有 weaken / fade（ADR-040 之前）
    std::string change;
    std::string origin; // reflection / teaching / consolidation / decay / rollback
    std::string evidenceJson = "{}";
    std::string runId;
    std::int64_t createdAt = 0;
};

// 取用池的一条（经历层取用，ADR-029）：当前值 + 作者是不是教导。
// 由 KnowledgeLedger::recallPool 读出，交给纯函数 selectKnowledge（KnowledgeRecall）挑选
struct RecalledKnowledge
{
    KnowledgeEntry entry;
    bool teaching = false;  // 当前起作用的作者是 teaching：取用时永远优先
    // 检验记录（ADR-040）：正文上次写定（新增、改写、回滚）以来成立、不成立各几次
    int held = 0;
    int failed = 0;
};

// 一条改动请求（回想的输出、教导工具都翻成它）
struct KnowledgeChange
{
    // add / modify / withdraw（部署者撤回，只有教导能用）/ retire（她自己放下，只有回想能用）/
    // confirm / contradict（回想的检验：按编号，evidence 是那一次经历的 decision:<id>）/
    // merge（只有整理能用：mergeFrom 的几条合成 text 这一条全局的习惯）
    std::string op;
    std::string kind;
    std::uint64_t scopeGroup = 0;
    std::uint64_t scopeUser = 0;
    std::string key;
    std::string text;
    std::string searchText;
    std::vector<std::string> evidence; // "decision:<id>" / "feedback:<id>"
    std::string why;
    // 非 0 时按编号找已有条目（教导改写、撤回某一条），kind/scope/key 取自那一条，这里写的 kind 不算数：
    // 护栏也按那一条自己的 kind 选规则（ADR-044）；那一条的作用域按本次所在的群再查一次（私聊里的教导与整理不查）
    std::int64_t targetId = 0;
    // merge：被合并的条目编号（1 到 kMaxMergeSources 条，不重复）
    std::vector<std::int64_t> mergeFrom;
};

// 本次材料里群友说的一条话（不含她自己），带说话人：说话方式与群卡说话形态（ADR-044）的证据要数
// “几个人、几条不同的消息”。只在内存与学习积压的上下文里，不落账本
struct KnowledgeUtterance
{
    std::string messageKey;    // 这条消息是哪一条：同一条被多次装进材料只算一条
    std::uint64_t speaker = 0; // 说话的群友
    std::string text;
};

// 一次运行的上下文
struct KnowledgeRunContext
{
    std::string origin;        // reflection / teaching / consolidation（整理：不挂群，改动不用带依据）
    std::uint64_t groupId = 0; // 本次所在的群；私聊教导与整理为 0
    // 本次材料里出现过的人（回想写 person 认识时必须在内）；教导不检查
    std::set<std::uint64_t> presentUsers;
    // 本次材料的原文（只在内存里，用来挡照抄）；教导为空
    std::vector<std::string> material;
    // 本次材料里群友说的话，带说话人（回想由装配方给；教导与整理不用）：回想写说话方式时核对“至少几个人、
    // 几条不同的消息里用过”（ADR-044）。没有值 = 不知道是谁说的（ADR-044 之前存下的学习积压），说话方式一律不收
    std::optional<std::vector<KnowledgeUtterance>> utterances;
    // 本次材料里出现过的人的昵称（回想由装配方给；教导为空）：行为不挂人，写正文、检索词时不得出现（ADR-035）
    std::vector<std::string> presentNicknames;
    // 依据 id 是否存在（回想接 evidenceCheckerFor(DecisionStore)）；空 = 没有核对器，带依据的改动一律不收。
    // apply 在取账本锁、开写事务之前调用它，核对器里可以放心读决策库
    std::function<bool(const std::string &)> evidenceExists;
    std::string runId;                                   // 空 = 由账本生成
    nlohmann::json note = nlohmann::json::object();      // 并入每行 evidence_json（如 by=部署者号）
};

struct RejectedChange
{
    std::size_t index = 0; // 在请求里的下标
    std::string reason;
};

struct KnowledgeRunResult
{
    bool ok = false;          // 账本可用且事务提交
    std::string error;
    std::string runId;
    std::vector<std::int64_t> written; // 与 applied 一一对应：写入的条目编号
    std::vector<std::string> applied;  // 实际记下的 change（add / modify / confirm …）
    std::vector<RejectedChange> rejected;
};

struct KnowledgeRollbackResult
{
    bool ok = false;
    bool runFound = true; // 按运行号回滚时：账本里有没有这次运行
    std::string error;
    std::string runId;    // 本次回滚自己的运行号
    std::size_t changed = 0;
};

// 查询条件：空 = 不限
struct KnowledgeQuery
{
    std::optional<std::string> kind;
    std::optional<std::uint64_t> scopeGroup;
    std::optional<std::uint64_t> scopeUser;
    bool includeWithdrawn = false;
};

// perception_meta 的一行
struct KnowledgeMeta
{
    std::string key;
    std::string value;
};

class KnowledgeLedger
{
public:
    explicit KnowledgeLedger(std::string dbPath, std::function<std::int64_t()> clock = {});

    KnowledgeLedger(const KnowledgeLedger &) = delete;
    KnowledgeLedger &operator=(const KnowledgeLedger &) = delete;

    // 打开连接并建表（幂等、线程安全）；返回是否可用
    bool open();
    bool isOpen() const;

    // 写入的唯一入口：代码校验（锁外）→ 取锁、开事务 → 账本状态检查 → 写入、提交
    KnowledgeRunResult apply(const std::vector<KnowledgeChange> &changes,
                             const KnowledgeRunContext &context);

    // 回滚：恢复到某一时刻（created_at ≤ at 的历史为准）/ 某次运行之前的状态。
    // 只追加 rollback 历史行；那时还不存在的条目记为 withdrawn
    KnowledgeRollbackResult rollbackTo(std::int64_t at);
    KnowledgeRollbackResult rollbackBefore(const std::string &runId);
    // 撤回一次运行（ADR-041，整理用）：只把这次运行动过的条目恢复到它动手之前的样子，别的条目不碰
    //（rollbackBefore 是整本账回到那一刻）。同样只追加 rollback 行；这次运行新增的条目记为 withdrawn。
    // 这些条目在那之后又有的改动也一并倒回去（历史都留着）。账本里没有这次运行时 runFound 为假
    KnowledgeRollbackResult undoRun(const std::string &runId);

    // 按人 / 按群清除（连同历史一起删，同长期记忆的 clearUser）。返回删掉的条目数（0 = 本来就没有）；
    // 没删成返回空，什么都没动。alongside 与删除在同一个事务里写进 perception_meta
    std::optional<std::size_t> forgetPerson(std::uint64_t userId);
    std::optional<std::size_t> forgetGroup(std::uint64_t groupId,
                                           const std::optional<KnowledgeMeta> &alongside = std::nullopt);

    // ---- 读 ----
    std::optional<KnowledgeEntry> find(std::int64_t id) const;
    std::vector<KnowledgeEntry> query(const KnowledgeQuery &query) const;
    // 某条的历史（新的在前）
    std::vector<KnowledgeHistoryRow> history(std::int64_t id) const;
    // 这次经历已经给这一条下过结论没有（成立或不成立）。一次经历只算一次：同一批经历重跑时靠它认出来
    bool alreadyChecked(std::int64_t id, const std::string &decisionId) const;
    // 当前起作用的作者：最近一次来自回想、教导或整理的改动的来源（遗忘行跳过，回滚行按它恢复到的那一版算）；
    // 没有为空串，回滚到“还不存在”为 rollback
    std::string authorOf(std::int64_t id) const;
    // 取用候选（设计 §7；现在只有测试调用，生产的取用走 recallPool + selectKnowledge）：全局习惯 + 本群的群认识与习惯 + 在场的人的认识
    //（说话方式 style 不在这条旧取用路径里，由 KnowledgeRecall 的 selectStyle 按现场信号带，ADR-044）
    //（person 的 scope_group 为 0 或本群），只取 active 且强度不低于 kUseThreshold；按强度降序。
    // 不做预算（取用的上限与排序在 KnowledgeRecall 的 selectKnowledge）
    std::vector<KnowledgeEntry> candidatesFor(std::uint64_t groupId,
                                              const std::vector<std::uint64_t> &people) const;

    // 取用池（经历层取用，ADR-029）：active 且 scope_group 为 0 或本群的全部条目（含说话方式），带“作者是不是教导”与检验记录。
    // 只读、不写库（判定在群聊热路径上）；按种类与在场的人过滤、阈值、上限与排序分别在各 select* 里
    std::vector<RecalledKnowledge> recallPool(std::uint64_t groupId) const;
    // 整理看的全部在用条目（ADR-041）：不分群、不分人，同样带作者与检验记录；按编号升序。含 style，
    // 由整理服务只取 habit（ADR-044）
    std::vector<RecalledKnowledge> allActive() const;

    // 回想进度（经历层 E3，ADR-030）：存在同一文件的 perception_meta 表（键 affect.reflection.<群号>），
    // 不新增表。未打开时读返回空串、写返回 false
    std::string readMeta(const std::string &key) const;
    bool writeMeta(const std::string &key, const std::string &value);

private:
    // 过了代码护栏的一条改动；rejected 非空 = 没过，写原因
    struct GuardedChange
    {
        KnowledgeChange change; // 按编号改的，kind 换成那一条自己的；不能长期保存的理由已经去掉
        std::string rejected;
    };

    std::int64_t now() const { return clock(); }
    // 锁外：代码校验与条数上限
    std::vector<GuardedChange> guard(const std::vector<KnowledgeChange> &changes, const KnowledgeRunContext &context,
                                     const std::string &runId) const;
    std::vector<GuardedChange> withOwnKinds(const std::vector<KnowledgeChange> &changes) const;
    // 锁内、事务内：逐条对照账本状态核对并写入（KnowledgeChanges）；返回 false = 库没写进去，要整次撤销
    bool writeLocked(const std::vector<GuardedChange> &guarded, const KnowledgeRunContext &context,
                     KnowledgeRunResult &result);

    const std::string path;
    const std::function<std::int64_t()> clock;
    SqliteConnection db;
    bool openAttempted = false;
    mutable std::mutex mutex;
};
} // namespace affect

#endif // AFFECT_KNOWLEDGE_LEDGER_H
