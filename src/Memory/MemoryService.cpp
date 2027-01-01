#include "MemoryService.h"
#include "PersonCard.h"
#include "../Log/Log.h"
#include "../utils/StepGuard.h"
#include "../../Library/nlohmann/json.hpp"
#include "MemoryQueryPlanner.h"
#include <algorithm>
#include <iterator>
#include <optional>
#include <cctype>
#include <sstream>

namespace
{
// 召回工具什么都没找到时给模型的一句。有库没读成就不能说“没有找到”：她会当成没聊过
constexpr const char *kNothingFound = "没有找到与这些检索词相关的长期记忆或原始对话。";
constexpr const char *kNotAllRead = "记忆与原始对话这次没能读全，没找到不等于没有，请稍后再试。";

enum class RecallKind
{
    StructuredFact,
    Memory,
    RawConversation
};

struct RankedRecall
{
    RecallKind kind = RecallKind::RawConversation;
    std::size_t index = 0;
    double relevance = 0.0;
    int64_t recency = 0;
};

bool coveredByMemory(const TimestampedMessage &message,
                     const std::vector<MemoryItem> &memories,
                     double minimumRelevance)
{
    if (message.id <= 0)
        return false;
    for (const auto &memory : memories)
    {
        if (memory.relevance < minimumRelevance || !memory.has_source_rows)
            continue;
        if (message.id >= memory.source_start_id && message.id <= memory.source_end_id)
            return true;
    }
    return false;
}

bool coveredByStructuredFact(const TimestampedMessage &message,
                             const std::vector<StructuredFactResult> &facts,
                             double minimumRelevance)
{
    if (message.id <= 0)
        return false;
    for (const auto &fact : facts)
    {
        if (fact.relevance + 40.0 < minimumRelevance || !fact.has_source_rows)
            continue;
        if (message.id >= fact.source_start_id && message.id <= fact.source_end_id)
            return true;
    }
    return false;
}

// 条目标签里的来源称呼；没有称呼时什么都不加
std::string originTag(const RecallReach &reach, const std::string &origin)
{
    const std::string name = reach.nameFor(origin);
    return name.empty() ? std::string() : "｜来自：" + name;
}

// 条目下面附的原话。前后各多取的一行可能是别处说的，所以来源逐行标；origins 接上写了的各行的来源
void writeEvidence(std::ostringstream &output, const std::vector<TimestampedMessage> &evidence,
                   int64_t excludeConversationId, const RecallReach &reach, std::vector<std::string> &origins)
{
    if (evidence.empty())
        return;
    output << "  原始对话证据：\n";
    for (const auto &message : evidence)
    {
        if (message.id == excludeConversationId)
            continue;
        origins.push_back(message.origin);
        output << "  [" << message.role << originTag(reach, message.origin) << "] " << message.content << "\n";
    }
}

// 这一轮在不在撤回的范围里；firstSourceId 的意思见 MemoryService::removeBySourceFrom
bool isWithdrawn(const MemoryTurn &turn, int64_t firstSourceId)
{
    if (!turn.has_source_rows)
        return false;
    return isUnsaved(turn) ||
           (firstSourceId > 0 && std::max(turn.source_start_id, turn.source_end_id) >= firstSourceId);
}

// 列给模型参考的已有记忆里有被撤回的，模型可能把它又写进结果
bool knewWithdrawn(int64_t knownSourceId, int64_t firstSourceId)
{
    return firstSourceId > 0 && knownSourceId >= firstSourceId;
}

// 存着的请求里有没有被撤回的内容。行号全是 0 = 整批都没落库
bool isWithdrawn(const ExtractionRequest &request, int64_t firstSourceId)
{
    if (!request.hasSourceRows)
        return false;
    return request.hasUnsavedTurns || request.sourceEndId <= 0 || knewWithdrawn(request.knownSourceId, firstSourceId) ||
           (firstSourceId > 0 && request.sourceEndId >= firstSourceId);
}

// 一轮里第一条落了库的行号：排先后、认出同一轮都用它
int64_t firstSavedId(const MemoryTurn &turn)
{
    return turn.source_start_id > 0 ? turn.source_start_id : turn.source_end_id;
}

bool earlier(const MemoryTurn &left, const MemoryTurn &right)
{
    return firstSavedId(left) < firstSavedId(right);
}

bool sameTurn(const MemoryTurn &left, const MemoryTurn &right)
{
    return firstSavedId(left) == firstSavedId(right);
}

// 把会话库的行配成轮次：同一个会话里，一句用户的话和随后的回答是一轮；没得到回答的那句当初也没进提取。
// origin 不为空时只要那个会话的
std::vector<MemoryTurn> pairTurns(const std::vector<TimestampedMessage> &rows, const std::string &origin)
{
    std::vector<MemoryTurn> turns;
    std::map<std::string, const TimestampedMessage *> waiting; // 会话 → 还没等到回答的那句
    for (const TimestampedMessage &row : rows)
    {
        if (!origin.empty() && row.origin != origin)
            continue;
        if (row.role == "user")
        {
            waiting[row.origin] = &row;
            continue;
        }
        const auto asked = waiting.find(row.origin);
        if (asked == waiting.end())
            continue;
        turns.push_back({asked->second->content, row.content, asked->second->id, row.id, row.origin, true});
        waiting.erase(asked);
    }
    return turns;
}

// 学习积压里随请求存下的来源；提示词另存
std::string backlogContext(const ExtractionRequest &request)
{
    return nlohmann::json{{"source_start_id", request.sourceStartId},
                          {"source_end_id", request.sourceEndId},
                          {"origin", request.origin},
                          {"has_source_rows", request.hasSourceRows},
                          {"has_unsaved_turns", request.hasUnsavedTurns},
                          {"known_source_id", request.knownSourceId},
                          {"answer", request.answer}}
        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace); // 回答是模型给的，可能有坏字节
}

// 存下的那份请求；以前存的没有后面几样来源，按默认算
ExtractionRequest storedRequest(const LearningBacklogEntry &entry)
{
    ExtractionRequest request;
    request.systemPrompt = entry.systemPrompt;
    request.userPrompt = entry.userPrompt;
    try
    {
        const nlohmann::json context = nlohmann::json::parse(entry.contextJson);
        request.sourceStartId = context.value("source_start_id", std::int64_t{0});
        request.sourceEndId = context.value("source_end_id", std::int64_t{0});
        request.origin = context.value("origin", std::string());
        request.hasSourceRows = context.value("has_source_rows", true);
        request.hasUnsavedTurns = context.value("has_unsaved_turns", false);
        request.knownSourceId = context.value("known_source_id", std::int64_t{0});
        request.answer = context.value("answer", std::string());
    }
    catch (const std::exception &)
    {
    }
    return request;
}
}

MemoryService::MemoryService(const std::string &dbPath, ConversationStore &conversationStore,
                             Dock &dock, const ModelRegistry &models, const Live<MemoryOptions> &config,
                             EndpointChainProvider modelChain, LearningBacklog *backlog,
                             ConversationIdOf conversationIdOf, WallClock clock, MemoryHandling handling,
                             MemoryPacing pacing)
    : store(dbPath, std::move(clock)), conversationStore(conversationStore),
      extractor(dock, models, std::move(conversationIdOf)), config(config),
      modelChain(std::move(modelChain)), backlog(backlog), handling(std::move(handling)), pacing(pacing)
{
    storeOpen = store.isOpen();
    if (storeOpen)
    {
        worker = std::thread(&MemoryService::workerLoop, this);
        if (config.get()->enabled)
            LOG_INFO("长期记忆服务已启动");
        else
            LOG_WARNING("长期记忆服务未启用（memory.enabled=false；后台线程常驻，打开后即生效）");
    }
    else
    {
        LOG_WARNING("长期记忆服务未启用：记忆库不可用");
    }
}

MemoryService::~MemoryService()
{
    shutdown();
}

void MemoryService::enqueueTurn(uint64_t user_id, const std::string &userText,
                                const std::string &assistantText, int64_t sourceStartId,
                                int64_t sourceEndId, const std::string &origin, bool hasSourceRows)
{
    // 开关在队列锁之外取（活值的锁不与 queueMutex 嵌套）
    if (!storeOpen || !config.get()->enabled || userText.empty() || assistantText.empty())
        return;

    std::lock_guard<std::mutex> lock(queueMutex);
    if (stopping)
        return;
    addToQueue(user_id, {userText, assistantText, sourceStartId, sourceEndId, origin, hasSourceRows});
    queueChanged.notify_one();
}

void MemoryService::addToQueue(uint64_t user_id, MemoryTurn turn)
{
    const std::string conversation =
        handling.batching == MemoryBatching::PerConversation ? turn.origin : std::string();
    PendingBatch &batch = pending[user_id][BatchKey{conversation, turn.has_source_rows}];
    batch.lastUpdated = std::chrono::steady_clock::now();
    batch.turns.push_back(std::move(turn));
}

std::string MemoryService::recall(uint64_t user_id, const std::vector<std::string> &queries,
                                  std::size_t limit,
                                  const std::vector<StructuredFactQuery> &factQueries,
                                  int64_t excludeConversationId, RecallTrace *trace,
                                  const RecallReach &reach)
{
    // 一次召回取一次配置快照
    const Live<MemoryOptions>::Snapshot options = config.get();
    return recallWith(*options, user_id, queries, limit, factQueries, excludeConversationId, trace, reach);
}

std::string MemoryService::recallWith(const MemoryOptions &options, uint64_t user_id,
                                      const std::vector<std::string> &queries, std::size_t limit,
                                      const std::vector<StructuredFactQuery> &factQueries,
                                      int64_t excludeConversationId, RecallTrace *trace,
                                      const RecallReach &reach)
{
    const std::size_t recallLimit = options.recallLimit;
    const std::size_t effectiveLimit = limit == 0 ? recallLimit : std::min(limit, recallLimit);
    const std::size_t candidateLimit = effectiveLimit * 3;
    std::vector<MemoryItem> memories;
    std::vector<StructuredFactResult> facts;
    bool readAll = true; // 有一样没读成，就不能说“没有找到”
    // 长期记忆关着时只查原始对话（与启动时关闭的行为相同）
    // 别名展开（S3c，ADR-038）：查询提到某个主体的名字或别名时，补上它的其他叫法一起查（记忆与原始对话）
    std::vector<std::string> expanded;
    for (const std::string &query : queries)
        expanded.push_back(recallSubject(query));
    if (storeOpen && options.enabled)
    {
        const std::vector<std::string> extra =
            store.aliasExpansions(user_id, queries, MemoryWriteQualityRules::kMaxAliasExpansions, reach);
        expanded.insert(expanded.end(), extra.begin(), extra.end());
        auto foundFacts = store.searchFacts(user_id, factQueries, candidateLimit, reach);
        auto foundMemories = store.search(user_id, expanded, candidateLimit, reach);
        readAll = foundFacts && foundMemories;
        if (foundFacts)
            facts = std::move(*foundFacts);
        if (foundMemories)
            memories = std::move(*foundMemories);
    }
    std::vector<TimestampedMessage> rawMessages;
    if (auto found = conversationStore.searchMany(user_id, expanded, candidateLimit, excludeConversationId, reach))
        rawMessages = std::move(*found);
    else
        readAll = false;

    std::vector<RankedRecall> ranked;
    ranked.reserve(facts.size() + memories.size() + rawMessages.size());
    for (std::size_t index = 0; index < facts.size(); ++index)
        ranked.push_back({RecallKind::StructuredFact, index, facts[index].relevance + 40.0,
                          facts[index].source_start_id});
    for (std::size_t index = 0; index < memories.size(); ++index)
    {
        bool duplicatesFact = false;
        for (const auto &fact : facts)
        {
            if (memories[index].source_start_id == fact.source_start_id &&
                memories[index].source_end_id == fact.source_end_id &&
                memories[index].canonical_text == fact.canonical_text)
            {
                duplicatesFact = true;
                break;
            }
        }
        if (!duplicatesFact)
            ranked.push_back({RecallKind::Memory, index, memories[index].relevance,
                              memories[index].updated_at});
    }
    for (std::size_t index = 0; index < rawMessages.size(); ++index)
    {
        if (coveredByStructuredFact(rawMessages[index], facts, rawMessages[index].relevance))
            continue;
        if (coveredByMemory(rawMessages[index], memories, rawMessages[index].relevance))
            continue;
        ranked.push_back({RecallKind::RawConversation, index, rawMessages[index].relevance,
                          static_cast<int64_t>(rawMessages[index].timestamp)});
    }

    std::sort(ranked.begin(), ranked.end(), [](const RankedRecall &left,
                                                const RankedRecall &right) {
        if (left.relevance != right.relevance)
            return left.relevance > right.relevance;
        if (left.kind != right.kind)
            return static_cast<int>(left.kind) < static_cast<int>(right.kind);
        return left.recency > right.recency;
    });
    if (ranked.size() > effectiveLimit)
        ranked.resize(effectiveLimit);

    if (ranked.empty())
        return readAll ? kNothingFound : kNotAllRead;

    std::ostringstream output;
    output << "按相关性排序的记忆与原始历史：\n";
    RecallTrace found; // 返回了哪些条目（S3d 可追溯）
    for (const auto &entry : ranked)
    {
        if (entry.kind == RecallKind::RawConversation)
        {
            const auto &message = rawMessages[entry.index];
            found.conversations.push_back(message.id);
            found.origins.push_back(message.origin);
            output << "- [原始对话/" << message.role << originTag(reach, message.origin) << "] " << message.content << "\n";
            continue;
        }

        if (entry.kind == RecallKind::StructuredFact)
        {
            const auto &fact = facts[entry.index];
            found.facts.push_back(factRef(user_id, fact.subject_key, fact.predicate));
            found.origins.push_back(fact.origin);
            output << "- [结构化事实/" << fact.temporal << originTag(reach, fact.origin) << "] "
                   << fact.subject_name << " (" << fact.subject_key << ")."
                   << fact.predicate << " = " << fact.value_text;
            if (fact.temporal != "current")
            {
                output << " [来源区间 " << fact.valid_from_source_id;
                if (fact.valid_to_source_id > 0)
                    output << " - " << fact.valid_to_source_id;
                output << "]";
            }
            output << "\n";
            if (fact.has_source_rows)
                writeEvidence(output, conversationStore.loadByIdRange(user_id, fact.source_start_id,
                                                                      fact.source_end_id, 1, reach),
                              excludeConversationId, reach, found.origins);
            continue;
        }

        const auto &memory = memories[entry.index];
        found.memories.push_back(memory.id);
        found.origins.push_back(memory.origin);
        output << "- [长期记忆/" << memory.memory_type << originTag(reach, memory.origin) << "] "
               << memory.canonical_text << "\n";
        if (memory.has_source_rows)
            writeEvidence(output, conversationStore.loadByIdRange(user_id, memory.source_start_id,
                                                                  memory.source_end_id, 1, reach),
                          excludeConversationId, reach, found.origins);
    }
    if (trace != nullptr)
        trace->merge(found);
    return output.str();
}

std::string MemoryService::recallForMessage(uint64_t user_id, const std::string &text,
                                            int64_t currentMessageId, RecallTrace *trace,
                                            const RecallReach &reach)
{
    if (text.empty())
        return {};
    const bool explicitRecall = hasExplicitRecallIntent(text);
    const bool factQuestion = looksLikeFactQuestion(text);
    if (!explicitRecall && !factQuestion)
        return {};

    // 一次召回取一次配置快照：开关与 recall_limit 出自同一份
    const Live<MemoryOptions>::Snapshot options = config.get();
    std::vector<StructuredFactQuery> factQueries;
    if (storeOpen && options->enabled)
        factQueries = store.planFactQueries(user_id, text, 5, reach);
    if (!explicitRecall && factQueries.empty())
        return {};

    // limit 传 0 = 按配置的 recall_limit
    const std::string result = recallWith(
        *options, user_id, {text}, 0, factQueries, currentMessageId, trace, reach);
    if (result == kNothingFound || result == kNotAllRead)
        return {};
    return result;
}

bool MemoryService::clearUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> undoing(undoMutex);
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        pending.erase(user_id); // 这个人所有会话的批次
        if (extracting && extracting->user_id == user_id)
            extracting.reset();
    }
    keptAnswers.clear(); // 里面可能有这个人的；别人的至多再问一次模型
    // #重置上下文：这个人的学习积压一起删（ADR-037）
    const bool backlogCleared = backlog == nullptr || backlog->clearOwner(kBacklogKind, user_id).has_value();
    const bool cleared = store.clearUser(user_id);
    ++cardGen; // 这个人的卡片一起清掉了
    return backlogCleared && cleared;
}

void MemoryService::removeBySourceFrom(uint64_t user_id, int64_t firstSourceId)
{
    std::lock_guard<std::mutex> undoing(undoMutex);
    std::vector<SourceSpan> cutSpans = dropWithdrawnBacklog(user_id, firstSourceId);
    // 停用之后就查不到了，所以先问
    const std::vector<SourceSpan> extracted = store.spansAcross(user_id, firstSourceId);
    cutSpans.insert(cutSpans.end(), extracted.begin(), extracted.end());
    store.deactivateBySourceFrom(user_id, firstSourceId);
    ++cardGen; // 按来源回滚可能撤回了卡片上的改动
    rebuildQueue(user_id, readKeptTurns(user_id, cutSpans, firstSourceId), firstSourceId);
}

std::vector<SourceSpan> MemoryService::dropWithdrawnBacklog(uint64_t user_id, int64_t firstSourceId)
{
    std::vector<SourceSpan> dropped;
    if (backlog == nullptr)
        return dropped;
    const std::optional<std::vector<LearningBacklogEntry>> entries = backlog->list(kBacklogKind);
    if (!entries)
    {
        uncheckedWithdrawals.push_back({user_id, firstSourceId, conversationStore.latestId()});
        LOG_ERROR("长期记忆提取：撤回时没读出积压，重发之前再核对有没有被撤回的内容");
        std::lock_guard<std::mutex> lock(queueMutex);
        if (extracting && extracting->user_id == user_id && extracting->backlogId != 0)
            extracting.reset(); // 正在重发的那条说不清，回答不要；原件还在，核对过再重发
        return dropped;
    }
    for (const LearningBacklogEntry &entry : *entries)
    {
        const ExtractionRequest request = storedRequest(entry);
        if (entry.owner != user_id || !isWithdrawn(request, firstSourceId))
            continue;
        keptAnswers.erase(entry.id);
        if (!backlog->done(entry.id))
        {
            voidBacklog.insert(entry.id);
            LOG_ERROR("长期记忆提取：积压 #" + std::to_string(entry.id) +
                      " 含有被撤回的内容，没删成；不再重发它，稍后再删");
        }
        dropped.push_back({request.sourceStartId, request.sourceEndId, request.origin});
        std::lock_guard<std::mutex> lock(queueMutex);
        if (extracting && extracting->backlogId == entry.id)
            extracting.reset();
    }
    return dropped;
}

std::vector<MemoryTurn> MemoryService::readKeptTurns(uint64_t user_id, const std::vector<SourceSpan> &spans,
                                                     int64_t firstSourceId)
{
    std::vector<MemoryTurn> kept;
    for (const SourceSpan &span : spans)
    {
        const int64_t last = firstSourceId > 0 ? std::min(span.end_id, firstSourceId - 1) : span.end_id;
        if (span.start_id > last)
            continue;
        const std::vector<MemoryTurn> turns =
            pairTurns(conversationStore.loadByIdRange(user_id, span.start_id, last, 0), span.origin);
        kept.insert(kept.end(), turns.begin(), turns.end());
    }
    return kept;
}

void MemoryService::rebuildQueue(uint64_t user_id, std::vector<MemoryTurn> returning, int64_t firstSourceId)
{
    const auto withdrawn = [firstSourceId](const MemoryTurn &turn) { return isWithdrawn(turn, firstSourceId); };
    std::lock_guard<std::mutex> lock(queueMutex);
    if (extracting && extracting->user_id == user_id)
    {
        std::vector<MemoryTurn> &turns = extracting->turns;
        if (std::any_of(turns.begin(), turns.end(), withdrawn) || knewWithdrawn(extracting->knownSourceId, firstSourceId))
        {
            returning.insert(returning.begin(), turns.begin(), turns.end());
            extracting.reset();
        }
        else
        {
            for (const MemoryTurn &running : turns)
                returning.erase(std::remove_if(returning.begin(), returning.end(), [&running](const MemoryTurn &turn)
                                               { return sameTurn(turn, running); }),
                                returning.end());
        }
    }
    for (MemoryTurn &turn : returning)
        addToQueue(user_id, std::move(turn));

    std::map<BatchKey, PendingBatch> &batches = pending[user_id];
    for (auto batch = batches.begin(); batch != batches.end();)
    {
        std::vector<MemoryTurn> &turns = batch->second.turns;
        if (batch->first.hasSourceRows)
        {
            turns.erase(std::remove_if(turns.begin(), turns.end(), withdrawn), turns.end());
            std::stable_sort(turns.begin(), turns.end(), earlier);
            turns.erase(std::unique(turns.begin(), turns.end(), sameTurn), turns.end());
        }
        batch = turns.empty() ? batches.erase(batch) : std::next(batch);
    }
    if (batches.empty())
        pending.erase(user_id);
}

void MemoryService::shutdown()
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping)
            return;
        stopping = true;
        pending.clear();
    }
    queueChanged.notify_all();
    if (worker.joinable())
        worker.join();
}

std::optional<MemoryService::Extracting> MemoryService::takeReadyBatch(const MemoryOptions &options)
{
    const std::chrono::minutes idleDelay(options.idleMinutes);
    const auto now = std::chrono::steady_clock::now();
    for (auto person = pending.begin(); person != pending.end(); ++person)
    {
        std::map<BatchKey, PendingBatch> &batches = person->second;
        for (auto batch = batches.begin(); batch != batches.end(); ++batch)
        {
            const bool batchReady = batch->second.turns.size() >= options.batchTurns;
            const bool idleReady = now - batch->second.lastUpdated >= idleDelay;
            if (!batchReady && !idleReady)
                continue;
            extracting = Extracting{person->first, std::move(batch->second.turns)};
            batches.erase(batch);
            if (batches.empty())
                pending.erase(person);
            return extracting;
        }
    }
    return std::nullopt;
}

void MemoryService::workerLoop()
{
    StepGuard guard("长期记忆线程"); // 一批出异常只跳过这一批
    std::chrono::steady_clock::time_point lastUpkeep{};
    while (true)
    {
        // 每一轮（挑一个批次并提取）开头取一次配置快照，在队列锁之外取：活值的锁不与
        // queueMutex 嵌套。本轮挑批次用的 batch_turns、idle_minutes 与提取用的 model 都出自
        // 这一份；配置换了，最迟下一轮（pacing.wakeEvery 之后）起用新值，正在提取的批次不受影响
        const Live<MemoryOptions>::Snapshot options = config.get();
        std::optional<Extracting> ready;
        {
            std::unique_lock<std::mutex> lock(queueMutex);
            queueChanged.wait_for(lock, pacing.wakeEvery);
            if (stopping)
                return;
            ready = takeReadyBatch(*options);
        }

        if (ready && ready->user_id != 0)
        {
            guard.run("提取用户 " + std::to_string(ready->user_id) + " 的记忆",
                      [&] { processBatch(ready->user_id, ready->turns, options->model); });
            finishExtracting(); // 出了异常的那一批也到此为止
            continue;
        }
        // 学习积压（ADR-037）：每隔 pacing.checkBacklogEvery 看一次——丢掉存满 7 天的，到点的原样重发一条；
        // 补上了下一轮接着补
        const auto now = std::chrono::steady_clock::now();
        if (backlog == nullptr || now - lastUpkeep < pacing.checkBacklogEvery)
            continue;
        lastUpkeep = now;
        guard.run("补学习积压", [&] {
            backlog->expire();
            if (replayDue(options->model))
                lastUpkeep = {};
        });
        finishExtracting();
    }
}

void MemoryService::processBatch(uint64_t user_id, const std::vector<MemoryTurn> &turns, const std::string &modelName)
{
    // 写之前先查（S3c，ADR-038）：把这个人已有的主体与和这批对话相关的已有记忆列给提取模型，同一件事沿用
    // 已有的名字，值变了才能正确取代旧值；代码不判断语义
    std::string batchText;
    for (const MemoryTurn &turn : turns)
        batchText += turn.user_text + "\n" + turn.assistant_text + "\n";
    const RecallReach reach = handling.knownTo ? handling.knownTo(commonOrigin(turns)) : RecallReach{};
    ExtractionRequest request;
    {
        std::lock_guard<std::mutex> undoing(undoMutex);
        if (!stillExtracting())
            return; // 刚取出来就被撤回或重置了
        request = extractor.buildRequest(user_id, turns, store.extractionContext(user_id, batchText, reach));
        std::lock_guard<std::mutex> lock(queueMutex);
        if (extracting)
            extracting->knownSourceId = request.knownSourceId;
    }
    const ExtractionOutcome outcome = send(user_id, request, modelName);

    std::lock_guard<std::mutex> undoing(undoMutex);
    const bool counts = finishExtracting();
    if (outcome.status == ExtractionOutcome::Status::Cancelled)
        return;
    if (outcome.status == ExtractionOutcome::Status::Failed)
    {
        if (counts)
            storeInBacklog(user_id, request, "换过的模型都没成");
        return;
    }
    if (outcome.status == ExtractionOutcome::Status::Unreadable)
    {
        // 不进积压：模型恢复时积压的次数会清零，进去了总重试次数没有上限。
        // 也不算模型恢复（不调 recovered）：把积压全排上，会一条条都换来读不出、都被删掉
        if (counts)
            LOG_ERROR("长期记忆提取：用户 " + std::to_string(user_id) + " 的这一批问了 2 次，回答都整份读不出，没有记下");
        return;
    }
    if (backlog != nullptr)
        backlog->recovered(); // 学习调用成功一次 = 模型恢复了：积压全部重新排上（ADR-037）
    if (counts && !applyMutations(user_id, outcome.mutations))
    {
        request.answer = outcome.answer;
        storeInBacklog(user_id, request, "模型回了但没写进库");
    }
}

void MemoryService::storeInBacklog(uint64_t user_id, const ExtractionRequest &request, const std::string &reason)
{
    // 把这次发给模型的请求原样存进学习积压，之后原样重发；模型已经回了的连同回答一起存，之后只补写（ADR-037）
    const std::int64_t id = backlog == nullptr ? 0
                                               : backlog->store(kBacklogKind, user_id, request.systemPrompt,
                                                                request.userPrompt, backlogContext(request));
    const std::string head = "长期记忆提取：用户 " + std::to_string(user_id) + " " + reason;
    if (id == 0)
        LOG_ERROR(head + "，也没能存进积压，这一批没有记下");
    else
        LOG_WARNING(head + "，这次的请求原样存进积压（#" + std::to_string(id) + "），" +
                    std::to_string(LearningBacklogRules::kRetryIntervalSeconds / 60) + " 分钟后再试");
}

ExtractionOutcome MemoryService::send(uint64_t user_id, const ExtractionRequest &request, const std::string &modelName)
{
    // 按顺序换模型（ADR-037）：组合根给了顺序就按它试；没给或一个都解析不出时只用 memory.model
    EndpointChain chain = modelChain ? modelChain() : EndpointChain{};
    if (chain.empty())
        chain = extractor.singleModel(modelName);
    return extractor.send(user_id, request, chain);
}

bool MemoryService::applyMutations(uint64_t user_id, const std::vector<MemoryMutation> &mutations)
{
    std::vector<MemoryMutation> allowed;
    for (const MemoryMutation &mutation : mutations)
    {
        // 人物卡的谓词是保留的（ADR-032）：卡片只由 update_person_card 与程序写，批量提取不碰
        if (!isPersonCardPredicate(mutation.item.predicate) && !isPersonCardPredicate(mutation.item.memory_key))
            allowed.push_back(mutation);
    }
    if (allowed.empty())
        return true;
    const std::string head = "长期记忆，用户 " + std::to_string(user_id) + "：";
    const std::optional<MemoryWriteCounts> counts = store.apply(allowed);
    if (!counts)
    {
        LOG_ERROR(head + "失败 " + std::to_string(allowed.size()) + " 条，整批都没写进去");
        return false;
    }
    LOG_INFO(head + "写入 " + std::to_string(counts->written) + " 条，忘掉 " + std::to_string(counts->forgotten) +
             " 条，要忘但没找到 " + std::to_string(counts->notFound) + " 条，说得比现在的早、没改 " +
             std::to_string(counts->unchanged) + " 条");
    return true;
}

bool MemoryService::replayDue(const std::string &modelName)
{
    if (backlog == nullptr)
        return false;
    std::optional<LearningBacklogEntry> entry;
    ExtractionRequest request;
    {
        std::lock_guard<std::mutex> undoing(undoMutex);
        dropVoidBacklog();
        entry = backlog->due(kBacklogKind);
        if (!entry || voidBacklog.count(entry->id) != 0)
            return false;
        request = storedRequest(*entry);
        if (withdrawnUnchecked(entry->owner, request))
        {
            keptAnswers.erase(entry->id);
            LOG_WARNING("长期记忆提取：积压 #" + std::to_string(entry->id) + " 含有被撤回的内容，不再重发");
            if (backlog->done(entry->id))
                return true;
            voidBacklog.insert(entry->id);
            return false;
        }
        if (const auto kept = keptAnswers.find(entry->id); kept != keptAnswers.end())
            request.answer = kept->second;
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping)
            return false;
        extracting = Extracting{entry->owner, {}, entry->id};
    }
    const uint64_t user_id = entry->owner;
    const bool answered = !request.answer.empty();
    const ExtractionOutcome outcome =
        answered ? MemoryExtractor::readAnswer(user_id, request, request.answer)
                 : send(user_id, request, modelName); // 原样重发存下的那份（ADR-037）
    const bool unreadable = outcome.status == ExtractionOutcome::Status::Unreadable;

    std::lock_guard<std::mutex> undoing(undoMutex);
    const bool counts = finishExtracting();
    if (outcome.status == ExtractionOutcome::Status::Cancelled)
        return false;
    if (outcome.status == ExtractionOutcome::Status::Failed)
    {
        retryLater(*entry, "重发没成");
        return false;
    }
    if (!answered && !unreadable)
        backlog->recovered(); // 只补写、没问模型的那次说明不了模型恢复了；读不出的也不算，理由见 processBatch
    if (!counts)
        return true;
    const std::string head = "长期记忆提取：积压 #" + std::to_string(entry->id) + "（用户 " + std::to_string(user_id) + "）";
    if (unreadable)
        LOG_ERROR(head + (answered ? "存下的回答" : "问了 2 次，回答都") + "整份读不出，没有记下，不再补");
    // 写进去了才删原件；读不出的没有可写的，直接删，不再重发。没删成就只留一份空的回答：下次只补删，不重问、不重写
    const bool written = applyMutations(user_id, outcome.mutations);
    if (!written || !backlog->done(entry->id))
    {
        keepAnswer(*entry, request, written ? R"({"memories":[]})" : outcome.answer);
        retryLater(*entry, written ? "处理完了，但没从积压里删掉" : "的结果没写进库");
        return false;
    }
    keptAnswers.erase(entry->id);
    if (unreadable)
        return false; // 不马上补下一条，免得模型不正常时把积压一口气耗光
    LOG_INFO(head + "补上了");
    return true;
}

void MemoryService::retryLater(const LearningBacklogEntry &entry, const std::string &what)
{
    const LearningBacklogEntry after = backlog->failedAgain(entry.id);
    if (after.id != 0)
        LOG_WARNING("长期记忆提取：积压 #" + std::to_string(entry.id) + "（用户 " + std::to_string(entry.owner) + "）" +
                    what + "（连续第 " + std::to_string(after.failures) + " 次），" +
                    (after.retryAfter != 0 ? std::to_string(LearningBacklogRules::kRetryIntervalSeconds / 60) +
                                                 " 分钟后再试"
                                           : std::string("重试用完，等模型恢复后再补；存满 7 天丢弃")));
}

void MemoryService::keepAnswer(const LearningBacklogEntry &entry, ExtractionRequest request, const std::string &answer)
{
    request.answer = answer;
    if (backlog->updateContext(entry.id, backlogContext(request)))
        keptAnswers.erase(entry.id);
    else
        keptAnswers[entry.id] = answer; // 库还写不进去：先记在进程里，免得每次都再问一遍模型
}

bool MemoryService::withdrawnUnchecked(uint64_t user_id, const ExtractionRequest &request) const
{
    return std::any_of(uncheckedWithdrawals.begin(), uncheckedWithdrawals.end(),
                       [&](const UncheckedWithdrawal &withdrawal)
                       {
                           // 行号读不出来（0）时分不清先后，宁可多丢一条，不把撤回的又写回来
                           const bool saidBefore =
                               withdrawal.lastSourceId == 0 || request.sourceEndId <= withdrawal.lastSourceId;
                           return withdrawal.user_id == user_id && saidBefore &&
                                  isWithdrawn(request, withdrawal.firstSourceId);
                       });
}

void MemoryService::dropVoidBacklog()
{
    for (auto id = voidBacklog.begin(); id != voidBacklog.end();)
        id = backlog->done(*id) ? voidBacklog.erase(id) : std::next(id);
}

bool MemoryService::idle()
{
    // 写库时一直持有 undoMutex，而 extracting 在写之前就清了：两把锁都要拿
    std::lock_guard<std::mutex> undoing(undoMutex);
    std::lock_guard<std::mutex> lock(queueMutex);
    return pending.empty() && !extracting;
}

bool MemoryService::stillExtracting()
{
    std::lock_guard<std::mutex> lock(queueMutex);
    return extracting.has_value();
}

bool MemoryService::finishExtracting()
{
    std::lock_guard<std::mutex> lock(queueMutex);
    const bool counts = extracting.has_value();
    extracting.reset();
    return counts;
}

std::optional<std::vector<SubjectSlot>> MemoryService::cardSlots(uint64_t user_id)
{
    if (!storeOpen)
        return std::nullopt;
    return store.cardSlots(user_id);
}

bool MemoryService::setCardSlot(uint64_t user_id, const std::string &predicate, const std::string &value,
                                const std::string &canonicalText, int64_t sourceId, const std::string &origin,
                                bool hasSourceRows)
{
    if (!storeOpen)
        return false;
    const bool ok = store.setCardSlot(user_id, predicate, value, canonicalText, sourceId, origin, hasSourceRows);
    ++cardGen;
    return ok;
}

std::optional<std::vector<SubjectSlot>> MemoryService::subjectSlots(uint64_t owner, const std::string &subjectKey,
                                                                    const std::string &predicatePrefix)
{
    if (!storeOpen)
        return std::nullopt;
    return store.subjectSlots(owner, subjectKey, predicatePrefix);
}

bool MemoryService::setSubjectSlot(uint64_t owner, const SubjectSlotWrite &write)
{
    if (!storeOpen)
        return false;
    const bool ok = store.setSubjectSlot(owner, write);
    ++cardGen;
    return ok;
}

std::vector<std::string> MemoryService::predicatesInUse(uint64_t owner, const std::string &subjectPrefix,
                                                        const std::string &predicatePrefix)
{
    if (!storeOpen)
        return {};
    return store.predicatesInUse(owner, subjectPrefix, predicatePrefix);
}

std::optional<std::size_t> MemoryService::clearSubject(uint64_t owner, const std::string &subjectKey)
{
    if (!storeOpen)
        return std::nullopt;
    const std::optional<std::size_t> removed = store.clearSubject(owner, subjectKey);
    ++cardGen;
    return removed;
}
