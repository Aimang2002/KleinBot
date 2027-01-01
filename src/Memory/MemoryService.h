#ifndef MEMORY_SERVICE_H
#define MEMORY_SERVICE_H

#include "MemoryExtractor.h"
#include "../Persistence/LearningBacklog.h"
#include "MemoryStore.h"
#include "../Persistence/ConversationStore.h"
#include "MemoryOptions.h"
#include "../utils/Live.h"
#include "../Port/RecallReach.h"
#include "../Port/RecallTrace.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// 待提取的对话怎么攒批（ADR-049）
enum class MemoryBatching
{
    PerPerson,       // 一个人的轮次攒在一起，不管来自哪个会话
    PerConversation, // 一个人在每个会话里的轮次各攒各的：一批只来自一个会话，来源总是明确的
};

// 一个人在几个会话里说的话怎么整理进长期记忆。默认 = 不分会话
struct MemoryHandling
{
    MemoryBatching batching = MemoryBatching::PerPerson;
    // 提取一批对话之前，列给模型参考的已有记忆里，来自 origin 的这一批看得到哪些；没给 = 都看得到。
    // 模型会把参考到的内容写进这一批的结果，结果却记成这一批的来源，所以要由调用方限定
    std::function<RecallReach(const std::string &origin)> knownTo;
};

// 后台线程的节奏。默认值就是线上用的；测试给得短，不用真的等
struct MemoryPacing
{
    std::chrono::milliseconds wakeEvery{500};           // 没人叫醒时，隔多久看一次有没有可提取的批次
    std::chrono::milliseconds checkBacklogEvery{30000}; // 隔多久看一次学习积压
};

class MemoryService
{
public:
    // config 是组合根的活值（ADR-023）：model、batch_turns、idle_minutes、recall_limit、enabled
    // 都在使用处取快照，改了下一次操作即用新值。后台线程在记忆库可用时始终启动（稳定外壳，
    // 运行时不创建也不销毁线程）；enabled 只在入队与召回处读：关掉后不再收新的轮次、召回不查
    // 长期记忆，已入队的批次照常处理完
    // modelChain（ADR-037）：提取用的换模型顺序，每批提取前取一次；没给或取到空 = 只用 memory.model、不换。
    // backlog（ADR-037）：学习积压，可空 = 没成的那批照旧丢掉；须比本对象活得久
    // conversationIdOf：给用量统计标明提取的是谁的对话。后台线程在构造时就起，所以从构造参数给
    // clock：交给记忆库，见 MemoryStore
    // handling、pacing：构造后不变
    MemoryService(const std::string &dbPath, ConversationStore &conversationStore,
                  Dock &dock, const ModelRegistry &models, const Live<MemoryOptions> &config,
                  EndpointChainProvider modelChain = {}, LearningBacklog *backlog = nullptr,
                  ConversationIdOf conversationIdOf = noConversationId, WallClock clock = {},
                  MemoryHandling handling = {}, MemoryPacing pacing = {});
    // 学习积压里私聊长期记忆提取的种类；owner 是 QQ 号
    static constexpr const char *kBacklogKind = "memory";
    ~MemoryService();

    // 测试观测：排着的、正在提取的都处理完了，结果也已经写进库。到点的学习积压不算在内
    bool idle();

    MemoryService(const MemoryService &) = delete;
    MemoryService &operator=(const MemoryService &) = delete;

    // origin：这一轮来自哪个会话，不透明，空 = 不知道。hasSourceRows：两个来源号是不是这个人自己在 conversations
    // 里的行；假 = 借来的号，只用来排先后。两样都只随记忆存下，不进提取请求
    void enqueueTurn(uint64_t user_id, const std::string &userText,
                     const std::string &assistantText, int64_t sourceStartId,
                     int64_t sourceEndId, const std::string &origin = {}, bool hasSourceRows = true);
    // 没有自己的会话行的轮次借用的来源行号：此刻用过的最大行号
    int64_t latestSourceId() const { return conversationStore.latestId(); }
    // trace（S3d 可追溯，ADR-039）：非空时把返回的条目（事实、记忆、原始对话）按返回的顺序接在后面
    // reach（ADR-049）：够不着的来源在取条数之前就排除，等于不存在；默认全部可见、不加称呼
    std::string recall(uint64_t user_id, const std::vector<std::string> &queries,
                       std::size_t limit,
                       const std::vector<StructuredFactQuery> &factQueries = {},
                       int64_t excludeConversationId = 0, RecallTrace *trace = nullptr,
                       const RecallReach &reach = {});
    std::string recallForMessage(uint64_t user_id, const std::string &text,
                                 int64_t currentMessageId = 0, RecallTrace *trace = nullptr,
                                 const RecallReach &reach = {});
    // 这个人的长期记忆与没补上的积压一起删；有一样没删成返回假
    bool clearUser(uint64_t user_id);
    // 撤回这个人来源号 ≥ firstSourceId 的轮次；0 = 被撤回的都没落库。没落库的轮次分不清先后，每次撤回都一并去掉。
    // 和被撤回的混在一批里的其余轮次重新排队提取
    void removeBySourceFrom(uint64_t user_id, int64_t firstSourceId);
    void shutdown();
    // 记忆库可用且当前 memory.enabled 为真
    bool isEnabled() const { return storeOpen && config.get()->enabled; }

    // 人物卡（ADR-032）：卡片存在事实表里（谓词前缀 card.），读写经记忆库自己的锁。代数在卡片可能变了的
    // 时候前进（写槽位、按人清除、按来源回滚），PersonCards 的缓存据此失效。批量提取不写这个前缀
    // 查询返回空 = 不知道（记忆库不可用或没读成），见 MemoryStore
    std::optional<std::vector<SubjectSlot>> cardSlots(uint64_t user_id);
    bool setCardSlot(uint64_t user_id, const std::string &predicate, const std::string &value,
                     const std::string &canonicalText, int64_t sourceId, const std::string &origin = {},
                     bool hasSourceRows = true);
    std::uint64_t cardGeneration() const { return cardGen.load(); }
    // 某个主体的一组事实（人物卡与群卡共用，ADR-036；见 MemoryStore::subjectSlots）。写入与清除同样让
    // 卡片代数前进，GroupCards 的缓存据此失效
    std::optional<std::vector<SubjectSlot>> subjectSlots(uint64_t owner, const std::string &subjectKey,
                                                         const std::string &predicatePrefix);
    bool setSubjectSlot(uint64_t owner, const SubjectSlotWrite &write);
    std::optional<std::size_t> clearSubject(uint64_t owner, const std::string &subjectKey);
    // 见 MemoryStore::predicatesInUse（群卡的跨群项名，S3c）；记忆库不可用时为空
    std::vector<std::string> predicatesInUse(uint64_t owner, const std::string &subjectPrefix,
                                             const std::string &predicatePrefix);

private:
    // 一个人名下的哪一批。行号是借来的轮次单独成批：撤回只作废有原文行的那些，不能连累它们
    struct BatchKey
    {
        std::string conversation; // 按人攒时恒为空
        bool hasSourceRows = true;

        bool operator<(const BatchKey &other) const
        {
            if (conversation != other.conversation)
                return conversation < other.conversation;
            return hasSourceRows < other.hasSourceRows;
        }
    };
    struct PendingBatch
    {
        std::vector<MemoryTurn> turns;
        std::chrono::steady_clock::time_point lastUpdated;
    };
    // 正在提取的那一批，或正在重发的那条积压
    struct Extracting
    {
        uint64_t user_id = 0;
        std::vector<MemoryTurn> turns; // 重发积压时为空
        int64_t backlogId = 0;         // 0 = 不是重发积压
        int64_t knownSourceId = 0;     // 同 ExtractionRequest::knownSourceId
    };

    // 撤回时没能读出积压：分不出哪几条含有被撤回的内容，先记下，重发之前逐条核对
    struct UncheckedWithdrawal
    {
        uint64_t user_id = 0;
        int64_t firstSourceId = 0; // 同 removeBySourceFrom
        int64_t lastSourceId = 0;  // 撤回那时用过的最大行号：之后才说的话不在这次撤回里
    };

    std::string recallWith(const MemoryOptions &options, uint64_t user_id,
                           const std::vector<std::string> &queries, std::size_t limit,
                           const std::vector<StructuredFactQuery> &factQueries,
                           int64_t excludeConversationId, RecallTrace *trace, const RecallReach &reach);
    void workerLoop();
    // 放进这一轮该在的那一批；调用时已持 queueMutex
    void addToQueue(uint64_t user_id, MemoryTurn turn);
    // 取出一批攒够了或闲置够久的，记为正在提取；调用时已持 queueMutex
    std::optional<Extracting> takeReadyBatch(const MemoryOptions &options);
    void processBatch(uint64_t user_id, const std::vector<MemoryTurn> &turns, const std::string &modelName);
    // 按顺序换模型发一次（组合根的顺序，没给就只用 memory.model）
    ExtractionOutcome send(uint64_t user_id, const ExtractionRequest &request, const std::string &modelName);
    // 一批要么都写进去，要么都没写（返回假）
    bool applyMutations(uint64_t user_id, const std::vector<MemoryMutation> &mutations);
    // reason 写进日志：为什么存进来
    void storeInBacklog(uint64_t user_id, const ExtractionRequest &request, const std::string &reason);
    // 补一条到点的学习积压（ADR-037）：模型没回过的原样重发，回过、只是没写进库的只补写；补上了返回真
    bool replayDue(const std::string &modelName);
    // 重发、补写又没成：按重试规则排下一次
    void retryLater(const LearningBacklogEntry &entry, const std::string &what);
    // 模型回了却没写进库：把回答和请求存在一起，下次只补写
    void keepAnswer(const LearningBacklogEntry &entry, ExtractionRequest request, const std::string &answer);
    // 含有被撤回的内容、撤回时却没核对过
    bool withdrawnUnchecked(uint64_t user_id, const ExtractionRequest &request) const;
    // 该删没删成的积压再删一次
    void dropVoidBacklog();
    // 正在提取的还作不作数（撤回与重置会让它作废）
    bool stillExtracting();
    // 同上，并且从此不再有正在提取的
    bool finishExtracting();

    // 撤回的几步，调用时都已持 undoMutex。
    // 删掉含有被撤回轮次的积压，返回它们各自的来源范围；积压没读出来时记进 uncheckedWithdrawals
    std::vector<SourceSpan> dropWithdrawnBacklog(uint64_t user_id, int64_t firstSourceId);
    // 这些范围里没被撤回的轮次，从会话库读回来
    std::vector<MemoryTurn> readKeptTurns(uint64_t user_id, const std::vector<SourceSpan> &spans,
                                          int64_t firstSourceId);
    // 队列里和正在提取的里面去掉被撤回的，再放进要重新提取的
    void rebuildQueue(uint64_t user_id, std::vector<MemoryTurn> returning, int64_t firstSourceId);

    MemoryStore store;
    ConversationStore &conversationStore;
    MemoryExtractor extractor;
    const Live<MemoryOptions> &config;
    const EndpointChainProvider modelChain; // 构造后不变（后台线程只读）
    LearningBacklog *const backlog;
    bool storeOpen = false; // 记忆库是否可用（构造时定，决定是否起后台线程）
    std::atomic<std::uint64_t> cardGen{0}; // 人物卡代数（见 cardGeneration）

    std::thread worker;
    // 撤回、重置与后台线程的“写请求”“收结果”互斥：撤回做完之后，不会再有它之前的内容写进请求、记忆库或积压。
    // 等模型回复时不持有。锁的顺序：会话服务的锁 → undoMutex → queueMutex；各个库自己的锁在最里面
    std::mutex undoMutex;
    // 下面三样由 undoMutex 保护，只在库出错之后有东西
    std::set<int64_t> voidBacklog;                        // 含有被撤回的内容、却没删成的积压：不再重发
    std::vector<UncheckedWithdrawal> uncheckedWithdrawals;
    std::unordered_map<int64_t, std::string> keptAnswers; // 积压编号 → 模型的回答，没能和请求存在一起的
    std::mutex queueMutex; // 保护 pending、extracting、stopping；持有时不碰数据库
    std::condition_variable queueChanged;
    const MemoryHandling handling;
    const MemoryPacing pacing;
    std::unordered_map<uint64_t, std::map<BatchKey, PendingBatch>> pending;
    std::optional<Extracting> extracting; // 空 = 没有，或已被撤回、重置作废
    bool stopping = false;
};

#endif // MEMORY_SERVICE_H
