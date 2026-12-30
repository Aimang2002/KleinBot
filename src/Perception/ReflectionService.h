#ifndef REFLECTION_SERVICE_H
#define REFLECTION_SERVICE_H

/*
 * 回想服务（经历层 E3，ADR-030；设计 §6.0 学习观、§6.2）：定时把她最近的经历交给她自己想一遍，
 * 读法记成反馈、认识的增改记进账本。prompt 与解析在 Affect/Reflection（纯函数），这里管材料装配、
 * 调度与线程。
 *
 * 一次回想看什么（全部在内存里装配；换过的模型都没成时，这次的请求连同当时的群聊原样拷贝进学习积压，ADR-037）：该群游标之后、后续窗口（20 分钟）已关闭的决策，
 * 按（时刻，决策号）排序，至多 10 次——开口、沉默、离场都是经历（2026-11-21 部署者定规：她的每个动作都该回想）；每次带计划里的
 * 场合、动作与做法（影子期标出“没有生效”）、她说的话或“没开口”、之后至多 30 条现场（群缓冲里还在的）、
 * 已有的读法（当场察觉等）；再带一段她没参与的群聊（最后一次经历的现场之后、不是她说的，至多 60 条）、
 * 她现在的认识（本群范围内有效的，标出教导）、在场的人（材料里出现过的群友）、她的人格与关于她的事实、此刻。
 *
 * 游标不早于 24 小时前（群缓冲的保留期；更早的经历没有现场可看，第一次回想不从头翻旧账）：地板推过
 * 还没回想的经历时，这些经历作废，记一条 WARNING 并把推进后的游标存下（只在确有作废时写，所以只记一次）。
 * 换过的模型都没成时（ADR-037）：这次发给模型的请求原样存进学习积压，游标照常前移，之后原样重发（10 分钟一次、
 * 至多 3 次，用完等模型恢复后补，存满 7 天丢弃）。模型回了、但有一部分没写进库时同样存进去，另带上没写成的那部分
 * 回答：之后只补写这部分，不再问模型；写成了才删原件。形状不合格被挡掉的不算没写成。没接积压时（测试）照旧：游标不动，退避 30 分钟再自动试
 *（2026-11-22 真机：第一轮从 10 月底的决策翻起，另一群超时后每分钟重试）。
 * 调度（资源预算，代码常量 ReflectionRules；按积压，ADR-033）：pollingThread 每 3 秒调 pump，内部 60 秒
 * 节流；每群自动回想的条件是“待回想的经历攒够 10 次，或最早一次已等了 6 小时”且“距上次 ≥ 30 分钟”，
 * 没有当日次数上限——经历要在 24 小时地板之前被消化（2026-11-29 前按日历：每天至多 4 次、间隔 6 小时，
 * 积压时排不上的经历过了地板就无声丢掉，零点计数清零后积压的群连跑）。部署者在私聊里经 reflect_now 工具手动触发：
 * 不受间隔、批量与退避限制，仍要有待回想的经历——与自动调度同一判据（同样套 24 小时地板）；
 * 已排队或正在回想的群不重复入队，如实报给工具。进度游标与计数存 perception_meta（键
 * affect.reflection.<群号>，JSON），不新增表。游标是（时刻，决策号）：决策时刻只到秒，同一秒的决策
 * 可能多于一次回想的上限，所以记下最后看过的决策号，下次从同一秒里它之后的那条接着看；旧进度没有
 * 决策号时按“这一秒都看过了”处理。
 *
 * 线程（技术设计 §22.7）：本类拥有一条工作线程（start 起、shutdown 收），输入是一个按群去重的
 * 有界队列（每群至多排一次），pump / requestNow 入队后 notify 唤醒；runNow 在工作线程上执行，模型
 * 调用在所有锁外。shutdown 丢弃队列、置停止标志、join；进行中的模型调用随 running=false 由适配器
 * 取消，返回空后这次回想按“模型没返回”结束：不记读法、不写账本、游标不动，只在进度里写上退避截止
 *（retry_after）。同群不会并行（队列去重 + 线程只有一条），游标在读法与账本写完之后才前移，所以一次
 * 经历至多回想一次；进程中途退出最多丢这一次回想，下次重来。
 * 忘掉一个群（forgetGroup）：账本条目、群卡、这个群的学习积压一起删，游标越过此刻——之前的群聊不再回想，之后
 * 的照常；正在进行的回想与补积压作废，回来后什么都不写（ForgetGate：读材料前取 mark，写回结果整段在闸里）。
 * 失败只记日志（条数与 id，没有正文）。析构顺序：组合根在决策库、记录器、账本、群内容库之后构造本类，
 * 先于它们析构；pollingThread 在 shutdown 之后才 join，shutdown 后的 pump 是空操作。
 *
 * 开关：affect.enabled 当前为假时 pump 与 runNow 什么都不做、不打开账本；为真时按与账本工具同一判据打开。
 */
#include "../Affect/AffectOptions.h"
#include "../Persistence/LearningBacklog.h"
#include "../Affect/Reflection.h"
#include "../Port/BotIdentity.h"
#include "../utils/ForgetGate.h"
#include "../utils/Live.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

class GroupContextStore;
class GroupCards;

namespace affect
{
class DecisionRecorder;
class DecisionStore;
class DeployerFacts;
class KnowledgeLedger;

// 忘掉一个群的结果：各部分删掉几条（0 = 本来就没有）；空 = 那一部分没删成，再忘一次会接着删
struct GroupForgetResult
{
    std::optional<std::size_t> knowledge; // 账本条目
    std::optional<std::size_t> card;      // 群卡的项
    std::optional<std::size_t> backlog;   // 学习积压里等着重发的回想
    bool cardOff = false;                 // 长期记忆关着：群卡读不到也删不了，没有动
};

// 群卡的一项说话形态有没有足够的证据（ADR-044 原则二：证据到哪一层就记到哪一层），两步都过才写：
// 1. 材料够不够：群友的文字消息（按 messageKey 去重，只有图片、表情等占位的不算，见 hasWordsBesideLabels）
//    至少 ReflectionRules::kMinShapeEvidenceTexts 条，且来自至少 KnowledgeGuard::kStyleMinSpeakers 个群友
//    （与标记的多人证据同一个数），否则看不出大家通常怎么说话；
// 2. 几个人在用：值里用引号括起的每个标记都通过 KnowledgeGuard::markersHeard（与说话方式同一个核对）。
// utterances 没有值（不知道是谁说的：ADR-044 之前存下的学习积压）时两步都核对不了，不通过。不通过时 reason 写一句中文原因
bool speechShapeHeard(const std::string &value, const std::optional<std::vector<KnowledgeUtterance>> &utterances,
                      std::string &reason);

// 每群的进度（perception_meta 里的 JSON）
struct ReflectionProgress
{
    std::int64_t cursor = 0;    // 已回想到的决策 created_at（之前的不再看）
    // cursor 那一秒里最后看过的决策号（JSON 字段 cursor_decision）：同一秒里号更大的还没看。
    // 空 = cursor 那一秒的都看过了（旧进度没有这个字段，也按这样读）
    std::string cursorDecision;
    std::int64_t lastRun = 0;   // 上次回想（自动或手动，调过模型且有结果）的时刻；自动调度的最小间隔从它算
    std::int64_t retryAfter = 0; // 模型没返回后的退避截止；自动回想在此之前不再试（手动不受限）
};

// 一次手动请求的结果（reflect_now 的回复用）
struct ReflectionRequest
{
    std::size_t scheduled = 0; // 这次新排上的群
    std::size_t running = 0;   // 正在回想的群（这次没再排）
    std::size_t waiting = 0;   // 已在队列里等着的群（这次没再排；那一次升级成手动）
    bool unavailable = false;  // affect 关着、账本打不开或服务已停：什么都没看
};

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
    std::size_t frozenChecks = 0;  // 冻结期内没落账本的检验（模型给了几条就是几条，ADR-042）
    std::size_t frozenChanges = 0; // 冻结期内没落账本的增改
    long latencyMs = 0;
    std::int64_t backlogId = 0; // 没成时存进学习积压的编号，或这次补上的那一条（ADR-037）
};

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

// 一次出方案请求的结果（tidy_guidance 的回复用）
struct ConsolidationRequest
{
    bool scheduled = false;   // 这次排上了
    bool busy = false;        // 已经有一次排着或正在进行（这次没再排）
    bool unavailable = false; // affect 关着、账本打不开、工作线程没起或服务已停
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

class ReflectionService
{
public:
    // 一次模型调用的结果：text 空 = 没成；modelLabel 是实际回答的模型（按顺序换模型时可能不是
    // 首选，ADR-037），空 = 就是 Target 里的那个
    struct Answer
    {
        std::string text;
        std::string modelLabel;
    };
    // purpose 说明这次是回想还是整理，给日志与用量统计用，不进提示词
    using Worker = std::function<Answer(const std::string &systemPrompt, const std::string &userPrompt,
                                        const std::string &purpose)>;
    struct Target
    {
        Worker worker;
        std::string modelLabel; // 首选的模型名，不含端点/密钥
    };
    // 每次回想开头调用一次：按当前配置（memory.model → chat.default_model → models.worker、注册表）
    // 解析调用目标。groupId 是这次处理的群，只用来给用量统计标明会话；整理不挂群，是 0
    using TargetResolver = std::function<Target(std::uint64_t groupId)>;
    using TextSource = std::function<std::string()>;

    // store / recorder / ledger 由组合根持有、须比本对象活得久；groups 可空（观察通道关着：没有现场，
    // 回想只看她的话与已有读法）。clock 空 = 系统时钟
    ReflectionService(DecisionStore &store, DecisionRecorder &recorder, KnowledgeLedger &ledger,
                      const GroupContextStore *groups, const Live<AffectOptions> &affectOptions,
                      const Live<BotIdentity> &bot, TargetResolver resolver,
                      std::function<std::int64_t()> clock = {});
    ~ReflectionService();

    ReflectionService(const ReflectionService &) = delete;
    ReflectionService &operator=(const ReflectionService &) = delete;

    // 她的人格 / 关于她的事实（与判定器同一来源，每次回想现读）；空 = 不加
    void setSoulSource(TextSource source) { soulSource = std::move(source); }
    void setFactsSource(TextSource source) { factsSource = std::move(source); }
    // 群卡（ADR-036）：回想时看这个群现在的群卡，并可写进去（同一套护栏）。可空 = 没有群卡，
    // 回想照旧只写读法与认识。组合根在启动期、线程启动前接线一次；cards 须比本对象活得久
    void setGroupCards(GroupCards *cards) { groupCards = cards; }
    // 学习积压（ADR-037）：可空 = 没成时照旧游标不动、退避 30 分钟。组合根在线程启动前接线一次；须比本对象活得久
    void setBacklog(LearningBacklog *store) { backlog = store; }
    // 评测期冻结（ADR-042）：默认取 ReflectionRules::kLearningFrozen。只给测试用——被冻住的那段逻辑
    // （检验改强度、增改写账本、执行整理）恢复时还要原样可用，它的回归测试靠这里解冻后照旧跑；
    // 组合根不调它
    void setLearningFrozen(bool frozen) { learningFrozen = frozen; }
    // 学习积压里群聊回想的种类；owner 是群号
    static constexpr const char *kBacklogKind = "reflection";

    // 起工作线程（组合根接线完成后调用一次）；shutdown 丢弃队列并 join，之后 pump / requestNow 空操作
    void start();
    void shutdown();

    // pollingThread 每 3 秒：60 秒节流，把到期的群入队
    void pump(std::int64_t now);
    // 手动触发（reflect_now 工具）：groupId=0 表示所有有过决策的群。已排队或正在回想的群不重复入队、
    // 分别计数；其余的群有待回想经历（与自动调度同一判据，套 24 小时地板）才入队
    ReflectionRequest requestNow(std::uint64_t groupId);

    // 同步执行一次回想（工作线程调用；测试直接调）。manual 只影响日志里的“手动 / 自动”
    ReflectionReport runNow(std::uint64_t groupId, bool manual);
    // 原样重发一条到点的学习积压（工作线程调用；测试直接调）：用存下的提示词与上下文，不再读群聊缓冲
    ReflectionReport replayDue();

    // 忘掉一个群（forget_guidance 调，见文件头）。各部分互不影响：一部分没删成，其余照删
    GroupForgetResult forgetGroup(std::uint64_t groupId);

    // 整理（经历层 S5，ADR-041）：把在用的、不是教导的做法（全局的与早先挂在某个群上的 habit）连同检验记录
    // 交给她理一遍，合并、改写成全局模板或放下；关于群、关于人的旧条目与教导的不动。没有自动调度，只由部署者
    // 经 tidy_guidance 触发。分两步，中间隔着部署者：
    //   1. 出方案（requestConsolidation 排队 → 工作线程 proposeNow）：调模型、核对形状，方案只存在内存里，
    //      账本不动。模型没成或输出不可用时没有方案、不进积压；
    //   2. 执行（applyProposal）：只有方案给部署者看过（showProposal）、而且是在更晚的一轮对话里才执行——
    //      护栏在代码里，不靠她自觉。执行不调模型，直接把方案写进账本（一个事务、一个运行号）。
    // 执行过的那一次可以撤回（undoLastConsolidation），只撤最近一次、只能撤一次。
    ConsolidationRequest requestConsolidation();
    // 同步出一份方案（工作线程调用；测试直接调）。新方案取代旧的
    ConsolidationReport proposeNow();
    // 现在的方案；Ready 时记下“在哪一轮给部署者看的”（messageId = 那一轮用户消息的编号，0 = 认不出）
    ProposalView showProposal(std::int64_t messageId);
    // 执行方案：没有方案 / 没给部署者看过 / 就是给他看的那一轮（或认不出是哪一轮）时不执行，skipped 写原因。
    // 评测期冻结时一律不执行（ADR-042），方案原样留着
    ConsolidationReport applyProposal(std::int64_t messageId);
    // 作废方案；返回有没有方案可作废
    bool discardProposal();
    ConsolidationUndo undoLastConsolidation();
    // 上次执行的时刻与运行号存在 perception_meta 的这个键下（JSON：last_run、run_id；撤回后 run_id 清空）
    static constexpr const char *kConsolidationMetaKey = "affect.consolidation";
    // 方案放这么久没执行就作废：账本可能早就变了
    static constexpr std::int64_t kProposalTtlSeconds = 24 * 3600;

    // 此刻该自动回想的群（测试观测；pump 用它）
    std::vector<std::uint64_t> dueGroups(std::int64_t now);
    ReflectionProgress progressOf(std::uint64_t groupId) const;

private:
    struct Job
    {
        std::uint64_t groupId = 0;
        bool manual = false;
        bool replay = false; // 补一条学习积压（不挂群，一次只排一个）
        bool consolidate = false; // 一次整理（不挂群，一次只排一个，ADR-041）
    };
    // 一次回想发给模型的东西与处理结果要用的；没成时原样存进学习积压（ADR-037）
    struct Prepared
    {
        std::string systemPrompt;
        std::string userPrompt;
        std::vector<std::string> decisionIds;
        std::vector<std::string> material; // 全部现场原文：挡照抄用
        // 材料里群友说的话，带说话人、按消息去重（说话方式与说话形态的证据，ADR-044）。没有值 = ADR-044 之前存下的学习积压，
        // 不知道是谁说的：那次重发写的说话方式与群卡的说话形态一条都不收，其余照旧
        std::optional<std::vector<KnowledgeUtterance>> utterances;
        std::vector<std::string> nicknames;
        std::set<std::uint64_t> presentUsers;
        std::size_t experiences = 0;
        // 每次经历当时用着的认识（经历编号 → 认识编号）：检验只能针对它们（ADR-040）。
        // 旧的积压没有这一项：读出来是空的，那次重发的检验一条都不收
        std::map<std::string, std::vector<std::int64_t>> used;
        // 模型回过、还没写进去的那部分（reflectionOutputJson）与回答它的模型；空 = 还没有回答
        std::string answer;
        std::string answeredBy;
    };
    enum class QueueState
    {
        Added,   // 这次入队
        Waiting, // 已在队列里（manual 时把那一次升级成手动）
        Running, // 工作线程正在回想它
        Stopped  // 服务已停
    };

    bool enabled() const;
    QueueState enqueue(std::uint64_t groupId, bool manual);
    void enqueueReplay();
    // 调模型：换过模型时 report.modelLabel 记实际回答的那个；没成返回空
    std::string ask(std::uint64_t groupId, const Target &target, const Prepared &prepared, ReflectionReport &report);
    // 处理模型的回复：读法 → 反馈、检验与认识 → 账本、群卡（实时回想与补积压共用）。
    // 返回没写进库的那部分（空 = 都写成了；被护栏挡掉的不算）
    ReflectionOutput apply(std::uint64_t groupId, const std::string &raw, const Prepared &prepared,
                           ReflectionReport &report);
    // 模型返回之后要写的一切（结果、积压、进度），在 forgetGate 里调
    void settle(std::uint64_t groupId, const std::string &raw, Prepared &prepared, ReflectionProgress progress,
                const ReflectionProgress &scanned, std::int64_t now, bool manual, ReflectionReport &report);
    void settleReplay(const LearningBacklogEntry &entry, const std::string &raw, Prepared &prepared,
                      ReflectionReport &report);
    void storeForLater(std::uint64_t groupId, const Prepared &prepared, ReflectionProgress progress,
                       const ReflectionProgress &scanned, std::int64_t now, ReflectionReport &report);
    static void dropForgotten(std::uint64_t groupId, ReflectionReport &report);
    std::optional<std::size_t> forgetKnowledge(std::uint64_t groupId);
    std::optional<std::size_t> forgetGroupCard(std::uint64_t groupId);
    static std::string contextJson(const Prepared &prepared);
    static bool fromContextJson(const std::string &text, Prepared &prepared);
    bool isQueued(std::uint64_t groupId) const; // 已排队或正在回想
    // 游标地板：不早于 24 小时前；地板高于游标时清掉 cursorDecision。地板推过还没回想的决策时，
    // 它们作废：记 WARNING（条数）并把推进后的进度存下；没有作废的不写库
    // mark 要在读 progress 之前取
    void floorCursor(std::uint64_t groupId, ReflectionProgress &progress, std::int64_t now, ForgetGate::Mark mark);
    void workerLoop();
    ReflectionProgress loadProgress(std::uint64_t groupId) const;
    void saveProgress(std::uint64_t groupId, const ReflectionProgress &progress);
    void rememberProgress(std::uint64_t groupId, const ReflectionProgress &progress, bool saved);
    // 游标（progress 的 cursor 与 cursorDecision）之后、后续窗口已关闭的经历（至多 limit 次）；
    // scanned 带出扫过的最后一条决策的位置（cursor = 它的时刻，cursorDecision = 它的决策号），
    // 回想完把游标推到这里；没扫到决策时等于传入的游标
    std::vector<ReflectionExperience> pendingExperiences(std::uint64_t groupId, const ReflectionProgress &from,
                                                         std::int64_t now, std::size_t limit,
                                                         ReflectionProgress &scanned) const;

    DecisionStore &store;
    DecisionRecorder &recorder;
    KnowledgeLedger &ledger;
    const GroupContextStore *const groups;
    const Live<AffectOptions> &affectOptions;
    const Live<BotIdentity> &botIdentity;
    const TargetResolver resolver;
    const std::function<std::int64_t()> clock;
    TextSource soulSource;
    TextSource factsSource;
    GroupCards *groupCards = nullptr;
    LearningBacklog *backlog = nullptr;

    ForgetGate forgetGate; // 最外层的锁：持有时可以取账本、积压、群卡的锁，反过来不行

    // 没写进库的进度：以它为准，免得库写不进时每分钟重跑同一批、每次都问模型。写成一次就清掉
    mutable std::mutex progressMutex;
    std::map<std::uint64_t, ReflectionProgress> unsavedProgress;
    // 没写进库的积压上下文（带着模型的回答），同样的用处。只有补积压的线程用
    std::map<std::int64_t, std::string> unsavedContexts;

    bool learningFrozen = ReflectionRules::kLearningFrozen;
    std::int64_t lastPump = 0;
    mutable std::mutex queueMutex;
    std::condition_variable queueChanged;
    std::deque<Job> queue;
    std::set<std::uint64_t> queued;
    bool replayQueued = false; // 已排了一次补积压（还没跑完）
    bool consolidateQueued = false; // 已排了一次出方案（还没跑完）

    // 整理的方案（只在内存里，重启就没了）：账本的改动 + 给部署者看的文字
    struct Proposal
    {
        std::int64_t createdAt = 0;
        std::string modelLabel;
        std::vector<KnowledgeChange> changes;
        std::vector<std::size_t> sources; // 与 changes 一一对应：这处成了的话放下几条旧的
        std::string text;
        bool shown = false;
        std::int64_t shownInMessage = 0;
    };
    std::vector<std::string> bufferNicknames() const; // 各个有过决策的群的缓冲里出现过的昵称（挡正文写人）
    mutable std::mutex proposalMutex;
    std::optional<Proposal> proposal;
    std::string proposalFailure; // 上一次没出成方案的原因（出成了或作废后清空）
    std::thread worker;
    bool started = false;
    bool stopping = false;
};
} // namespace affect

#endif // REFLECTION_SERVICE_H
