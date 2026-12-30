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
    CurrentValueRule currentValue = CurrentValueRule::LastWritten;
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
    // handling：构造后不变
    MemoryService(const std::string &dbPath, ConversationStore &conversationStore,
                  Dock &dock, const ModelRegistry &models, const Live<MemoryOptions> &config,
                  EndpointChainProvider modelChain = {}, LearningBacklog *backlog = nullptr,
                  ConversationIdOf conversationIdOf = noConversationId, WallClock clock = {},
                  MemoryHandling handling = {});
    // 学习积压里私聊长期记忆提取的种类；owner 是 QQ 号
    static constexpr const char *kBacklogKind = "memory";
    ~MemoryService();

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
    void clearUser(uint64_t user_id);
    void removeBySourceFrom(uint64_t user_id, int64_t firstSourceId);
    void shutdown();
    // 记忆库可用且当前 memory.enabled 为真
    bool isEnabled() const { return storeOpen && config.get()->enabled; }

    // 人物卡（ADR-032）：卡片存在事实表里（谓词前缀 card.），读写经记忆库自己的锁。代数在卡片可能变了的
    // 时候前进（写槽位、按人清除、按来源回滚），PersonCards 的缓存据此失效。批量提取不写这个前缀
    std::vector<SubjectSlot> cardSlots(uint64_t user_id);
    bool setCardSlot(uint64_t user_id, const std::string &predicate, const std::string &value,
                     const std::string &canonicalText, int64_t sourceId, const std::string &origin = {},
                     bool hasSourceRows = true);
    std::uint64_t cardGeneration() const { return cardGen.load(); }
    // 某个主体的一组事实（人物卡与群卡共用，ADR-036；见 MemoryStore::subjectSlots）。写入与清除同样让
    // 卡片代数前进，GroupCards 的缓存据此失效
    std::vector<SubjectSlot> subjectSlots(uint64_t owner, const std::string &subjectKey,
                                          const std::string &predicatePrefix);
    bool setSubjectSlot(uint64_t owner, const SubjectSlotWrite &write);
    std::size_t clearSubject(uint64_t owner, const std::string &subjectKey);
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
        bool hasSourceRows = true;
        uint64_t epoch = 0; // 见 currentEpoch
    };
    struct ReadyBatch
    {
        uint64_t user_id = 0;
        PendingBatch batch;
    };

    std::string recallWith(const MemoryOptions &options, uint64_t user_id,
                           const std::vector<std::string> &queries, std::size_t limit,
                           const std::vector<StructuredFactQuery> &factQueries,
                           int64_t excludeConversationId, RecallTrace *trace, const RecallReach &reach);
    void workerLoop();
    // 取出一批攒够了或闲置够久的；调用时已持 queueMutex
    std::optional<ReadyBatch> takeReadyBatch(const MemoryOptions &options);
    void processBatch(uint64_t user_id, PendingBatch batch, const std::string &modelName);
    // 按顺序换模型发一次（组合根的顺序，没给就只用 memory.model）
    ExtractionOutcome send(uint64_t user_id, const ExtractionRequest &request, const std::string &modelName);
    void applyMutations(uint64_t user_id, const std::vector<MemoryMutation> &mutations, uint64_t epoch,
                        bool hasSourceRows);
    // 原样重发一条到点的学习积压（ADR-037）；补上了返回真
    bool replayDue(const std::string &modelName);
    // 一批对话还作不作数：入队时记下当时的纪元，之后对不上就作废。重置让这个人的全部作废，
    // 撤回只让有原文行的作废。调用时已持 queueMutex
    uint64_t currentEpoch(uint64_t user_id, bool hasSourceRows);
    bool isEpochCurrent(uint64_t user_id, uint64_t epoch, bool hasSourceRows);

    MemoryStore store;
    ConversationStore &conversationStore;
    MemoryExtractor extractor;
    const Live<MemoryOptions> &config;
    const EndpointChainProvider modelChain; // 构造后不变（后台线程只读）
    LearningBacklog *const backlog;
    bool storeOpen = false; // 记忆库是否可用（构造时定，决定是否起后台线程）
    std::atomic<std::uint64_t> cardGen{0}; // 人物卡代数（见 cardGeneration）

    std::thread worker;
    std::mutex queueMutex;
    std::condition_variable queueChanged;
    const MemoryHandling handling;
    std::unordered_map<uint64_t, std::map<BatchKey, PendingBatch>> pending;
    std::unordered_map<uint64_t, uint64_t> resetEpoch; // 这个人重置过几次
    std::unordered_map<uint64_t, uint64_t> undoEpoch;  // 这个人撤回过几次
    bool stopping = false;
};

#endif // MEMORY_SERVICE_H
