#ifndef REFLECTION_SERVICE_H
#define REFLECTION_SERVICE_H

/*
 * 回想服务（经历层 E3，ADR-030；设计 §6.0 学习观、§6.2）：定时把她最近的经历交给她自己想一遍，
 * 读法记成反馈、认识的增改记进账本。这里管调度、进度、积压与线程，其余各有各的地方：
 *   prompt 与解析 → Affect/Reflection（纯函数）；经历与现场从哪来 → ReflectionScene；怎么切成材料 → ReflectionMaterial；
 *   结果怎么落 → ReflectionWriter；整理（合并、放下旧认识）→ Consolidator，借用这里的工作线程。
 *
 * 一次回想看的是一个场合（ReflectionPlace）的经历。这里不分是哪种场合，随场合不同的都问 ReflectionScene 要；
 * 现在只接了群这一种（GroupReflectionScene），下面按群来说。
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
 * 见 progressKey，JSON），不新增表。游标是（时刻，决策号）：决策时刻只到秒，同一秒的决策
 * 可能多于一次回想的上限，所以记下最后看过的决策号，下次从同一秒里它之后的那条接着看；旧进度没有
 * 决策号时按“这一秒都看过了”处理。
 *
 * 线程（技术设计 §22.7）：本类拥有一条工作线程（start 起、shutdown 收），输入是一个按场合去重的
 * 有界队列（每处至多排一次），pump / requestNow 入队后 notify 唤醒；runNow 在工作线程上执行，模型
 * 调用在所有锁外。shutdown 丢弃队列、置停止标志、join；进行中的模型调用随 running=false 由适配器
 * 取消，返回空后这次回想按“模型没返回”结束：不记读法、不写账本、游标不动，只在进度里写上退避截止
 *（retry_after）。同一处不会并行（队列去重 + 线程只有一条），游标在读法与账本写完之后才前移，所以一次
 * 经历至多回想一次；进程中途退出最多丢这一次回想，下次重来。
 * 忘掉一处（forget）：账本条目、群卡、那里的学习积压一起删，游标越过此刻——之前的群聊不再回想，之后
 * 的照常；正在进行的回想与补积压作废，回来后什么都不写（ForgetGate：读材料前取 mark，写回结果整段在闸里）。
 * 失败只记日志（条数与 id，没有正文）。析构顺序：组合根在决策库、记录器、账本、群内容库之后构造本类，
 * 先于它们析构；pollingThread 在 shutdown 之后才 join，shutdown 后的 pump 是空操作。
 *
 * 开关：affect.enabled 当前为假时 pump 与 runNow 什么都不做、不打开账本；为真时按与账本工具同一判据打开。
 */
#include "Consolidator.h"
#include "LearningModel.h"
#include "ReflectionMaterial.h"
#include "ReflectionPlace.h"
#include "ReflectionWriter.h"
#include "../Affect/AffectOptions.h"
#include "../Affect/Reflection.h"
#include "../Persistence/LearningBacklog.h"
#include "../Port/BotIdentity.h"
#include "../utils/ForgetGate.h"
#include "../utils/Live.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace affect
{
class DecisionRecorder;
class DecisionStore;
class DeployerFacts;
class KnowledgeLedger;
class ReflectionScene;

// 忘掉一处的结果：各部分删掉几条（0 = 本来就没有）；空 = 那一部分没删成，再忘一次会接着删
struct GroupForgetResult
{
    std::optional<std::size_t> knowledge; // 账本条目
    std::optional<std::size_t> card;      // 群卡的项
    std::optional<std::size_t> backlog;   // 学习积压里等着重发的回想
    bool cardOff = false;                 // 长期记忆关着：群卡读不到也删不了，没有动
};

// 一处的进度（perception_meta 里的 JSON）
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
    std::size_t scheduled = 0; // 这次新排上几处
    std::size_t running = 0;   // 有几处正在回想（这次没再排）
    std::size_t waiting = 0;   // 有几处已在队列里等着（这次没再排；那一次升级成手动）
    bool unavailable = false;  // affect 关着、账本打不开或服务已停：什么都没看
};

// 一次出方案请求的结果（tidy_guidance 的回复用）
struct ConsolidationRequest
{
    bool scheduled = false;   // 这次排上了
    bool busy = false;        // 已经有一次排着或正在进行（这次没再排）
    bool unavailable = false; // affect 关着、账本打不开、工作线程没起或服务已停
};

class ReflectionService
{
public:
    using Answer = LearningAnswer;
    using Worker = LearningWorker;
    using Target = LearningTarget;
    using TargetResolver = LearningTargetResolver;
    using TextSource = std::function<std::string()>;

    // store / recorder / ledger 与 scenes 里的场合由组合根持有、须比本对象活得久；每种场合至多给一个，
    // 没给的那种不回想。clock 空 = 系统时钟
    ReflectionService(DecisionStore &store, DecisionRecorder &recorder, KnowledgeLedger &ledger,
                      std::vector<const ReflectionScene *> scenes, const Live<AffectOptions> &affectOptions,
                      const Live<BotIdentity> &bot, TargetResolver resolver,
                      std::function<std::int64_t()> clock = {});
    ~ReflectionService();

    ReflectionService(const ReflectionService &) = delete;
    ReflectionService &operator=(const ReflectionService &) = delete;

    // 她的人格 / 关于她的事实（与判定器同一来源，每次回想现读）；空 = 不加
    void setSoulSource(TextSource source) { soulSource = std::move(source); }
    void setFactsSource(TextSource source) { factsSource = std::move(source); }
    // 学习积压（ADR-037）：可空 = 没成时照旧游标不动、退避 30 分钟。组合根在线程启动前接线一次；须比本对象活得久
    void setBacklog(LearningBacklog *store) { backlog = store; }
    // 学习积压里群的回想的种类
    static constexpr const char *kBacklogKind = backlogKind(ConversationKind::Multi);

    // 起工作线程（组合根接线完成后调用一次）；shutdown 丢弃队列并 join，之后 pump / requestNow 空操作
    void start();
    void shutdown();

    // pollingThread 每 3 秒：60 秒节流，把到期的场合入队
    void pump(std::int64_t now);
    // 手动触发（reflect_now 工具）：空 = 所有有过决策的场合。已排队或正在回想的不重复入队、
    // 分别计数；其余的有待回想经历（与自动调度同一判据，套 24 小时地板）才入队
    ReflectionRequest requestNow(const std::optional<ReflectionPlace> &place);

    // 同步执行一次回想（工作线程调用；测试直接调）。manual 只影响日志里的“手动 / 自动”
    ReflectionReport runNow(const ReflectionPlace &place, bool manual);
    // 原样重发一条到点的学习积压（工作线程调用；测试直接调）：用存下的提示词与上下文，不再读群聊缓冲
    ReflectionReport replayDue();

    // 忘掉一处（forget_guidance 按群调，见文件头）。各部分互不影响：一部分没删成，其余照删
    GroupForgetResult forget(const ReflectionPlace &place);

    // 整理（ADR-041，规矩见 Consolidator）：出方案要调模型，排到工作线程上；其余当场做完
    ConsolidationRequest requestConsolidation();
    // 同步出一份方案（工作线程调用；测试直接调）。新方案取代旧的
    ConsolidationReport proposeNow() { return consolidator.propose(soulSource ? soulSource() : std::string()); }
    // 正在出方案时说正在出，不给旧的
    ProposalView showProposal(std::int64_t messageId);
    ConsolidationReport applyProposal(std::int64_t messageId) { return consolidator.apply(messageId); }
    bool discardProposal() { return consolidator.discard(); }
    ConsolidationUndo undoLastConsolidation() { return consolidator.undoLast(); }

    // 此刻该自动回想的场合（测试观测；pump 用它）
    std::vector<ReflectionPlace> duePlaces(std::int64_t now);
    ReflectionProgress progressOf(const ReflectionPlace &place) const;

private:
    using Gate = ForgetGateOf<ReflectionPlace>;
    struct Job
    {
        ReflectionPlace place; // 补积压与整理不用
        bool manual = false;
        bool replay = false; // 补一条学习积压（不挂场合，一次只排一个）
        bool consolidate = false; // 一次整理（不挂场合，一次只排一个，ADR-041）
    };
    // 一次回想从哪看起、看到哪：结果写成了（或存进积压了）才把进度推过去
    struct Pass
    {
        std::int64_t now = 0;
        bool manual = false;
        ReflectionProgress progress;
        ReflectionProgress scanned; // 只用 cursor 与 cursorDecision
    };
    struct DueBacklog
    {
        ReflectionPlace place;
        LearningBacklogEntry entry;
    };
    enum class QueueState
    {
        Added,   // 这次入队
        Waiting, // 已在队列里（manual 时把那一次升级成手动）
        Running, // 工作线程正在回想它
        Stopped  // 服务已停
    };

    bool enabled() const;
    // 没接这种场合时抛异常：那是组合根接漏了
    const ReflectionScene &sceneOf(const ReflectionPlace &place) const;
    std::vector<ReflectionPlace> knownPlaces() const; // 各种场合里有过决策的
    bool hasDueBacklog() const;
    std::optional<DueBacklog> dueBacklog() const;
    QueueState enqueue(const ReflectionPlace &place, bool manual);
    void enqueueReplay();
    std::string whyUnavailable(); // 现在不能回想的原因；空 = 能
    // 装配材料（全在内存里，不调模型）
    ReflectionMaterial prepare(const ReflectionPlace &place, std::vector<ReflectionExperience> experiences,
                               std::int64_t now) const;
    // 调模型；没成返回空，没接模型时另在 report.skipped 写明
    std::string ask(const ReflectionPlace &place, const ReflectionMaterial &material, ReflectionReport &report) const;
    // 模型返回之后要写的一切（结果、积压、进度），在 forgetGate 里调
    void settle(const ReflectionPlace &place, const std::string &raw, ReflectionMaterial &material, const Pass &pass,
                ReflectionReport &report);
    void settleReplay(const ReflectionPlace &place, const LearningBacklogEntry &entry, const std::string &raw,
                      ReflectionMaterial &material, ReflectionReport &report);
    void storeForLater(const ReflectionPlace &place, const ReflectionMaterial &material, const Pass &pass,
                       ReflectionReport &report);
    void retryLater(const ReflectionPlace &place, const LearningBacklogEntry &entry, const std::string &what,
                    const ReflectionReport &report);
    // 都写完、出了 forgetGate 之后：模型恢复了就把积压重新排上；被忘掉的说明一声
    void finish(const ReflectionPlace &place, bool settled, ReflectionReport &report);
    std::optional<std::size_t> forgetKnowledge(const ReflectionPlace &place);
    bool isQueued(const ReflectionPlace &place) const; // 已排队或正在回想
    // 游标地板：不早于 24 小时前；地板高于游标时清掉 cursorDecision。地板推过还没回想的决策时，
    // 它们作废：记 WARNING（条数）并把推进后的进度存下；没有作废的不写库
    // mark 要在读 progress 之前取
    void floorCursor(const ReflectionPlace &place, ReflectionProgress &progress, std::int64_t now, Gate::Mark mark);
    void workerLoop();
    ReflectionProgress loadProgress(const ReflectionPlace &place) const;
    void saveProgress(const ReflectionPlace &place, const ReflectionProgress &progress);
    void rememberProgress(const ReflectionPlace &place, const ReflectionProgress &progress, bool saved);
    // 游标（progress 的 cursor 与 cursorDecision）之后、后续窗口已关闭的经历（至多 limit 次）；
    // scanned 带出扫过的最后一条决策的位置（cursor = 它的时刻，cursorDecision = 它的决策号），
    // 回想完把游标推到这里；没扫到决策时等于传入的游标
    std::vector<ReflectionExperience> pendingExperiences(const ReflectionPlace &place, const ReflectionProgress &from,
                                                         std::int64_t now, std::size_t limit,
                                                         ReflectionProgress &scanned) const;

    DecisionStore &store;
    KnowledgeLedger &ledger;
    const std::vector<const ReflectionScene *> scenes;
    const Live<AffectOptions> &affectOptions;
    const Live<BotIdentity> &botIdentity;
    const TargetResolver resolver;
    const std::function<std::int64_t()> clock;
    TextSource soulSource;
    TextSource factsSource;
    ReflectionWriter writer;
    Consolidator consolidator;
    LearningBacklog *backlog = nullptr;

    Gate forgetGate; // 最外层的锁：持有时可以取账本、积压、群卡的锁，反过来不行

    // 没写进库的进度：以它为准，免得库写不进时每分钟重跑同一批、每次都问模型。写成一次就清掉
    mutable std::mutex progressMutex;
    std::map<ReflectionPlace, ReflectionProgress> unsavedProgress;
    // 没写进库的积压上下文（带着模型的回答），同样的用处。只有补积压的线程用
    std::map<std::int64_t, std::string> unsavedContexts;

    std::int64_t lastPump = 0;
    mutable std::mutex queueMutex;
    std::condition_variable queueChanged;
    std::deque<Job> queue;
    std::set<ReflectionPlace> queued;
    bool replayQueued = false; // 已排了一次补积压（还没跑完）
    bool consolidateQueued = false; // 已排了一次出方案（还没跑完）

    std::thread worker;
    bool started = false;
    bool stopping = false;
};
} // namespace affect

#endif // REFLECTION_SERVICE_H
