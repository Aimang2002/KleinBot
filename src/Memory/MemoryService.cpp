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
}

MemoryService::MemoryService(const std::string &dbPath, ConversationStore &conversationStore,
                             Dock &dock, const ModelRegistry &models, const Live<MemoryOptions> &config,
                             EndpointChainProvider modelChain, LearningBacklog *backlog,
                             ConversationIdOf conversationIdOf, WallClock clock, MemoryBatching batching)
    : store(dbPath, std::move(clock)), conversationStore(conversationStore),
      extractor(dock, models, std::move(conversationIdOf)), config(config),
      modelChain(std::move(modelChain)), backlog(backlog), batching(batching)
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
    const std::string conversation = batching == MemoryBatching::PerConversation ? origin : std::string();
    PendingBatch &batch = pending[user_id][BatchKey{conversation, hasSourceRows}];
    batch.hasSourceRows = hasSourceRows;
    batch.epoch = currentEpoch(user_id, hasSourceRows);
    batch.lastUpdated = std::chrono::steady_clock::now();
    batch.turns.push_back({userText, assistantText, sourceStartId, sourceEndId, origin, hasSourceRows});
    queueChanged.notify_one();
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
    // 原始对话行没有记来源，一律按“不知道来源”处理；附在条目下面的原始对话证据也是这些行
    const std::string rawOrigin;
    const bool rawVisible = reach.canSee(rawOrigin);
    // 长期记忆关着时只查原始对话（与启动时关闭的行为相同）
    // 别名展开（S3c，ADR-038）：查询提到某个主体的名字或别名时，补上它的其他叫法一起查（记忆与原始对话）
    std::vector<std::string> expanded = queries;
    if (storeOpen && options.enabled)
    {
        const std::vector<std::string> extra =
            store.aliasExpansions(user_id, queries, MemoryWriteQualityRules::kMaxAliasExpansions, reach);
        expanded.insert(expanded.end(), extra.begin(), extra.end());
        facts = store.searchFacts(user_id, factQueries, candidateLimit, reach);
        memories = store.search(user_id, expanded, candidateLimit, reach);
    }
    std::vector<TimestampedMessage> rawMessages;
    if (rawVisible)
        rawMessages = conversationStore.searchMany(user_id, expanded, candidateLimit, excludeConversationId);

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
        return "没有找到与这些检索词相关的长期记忆或原始对话。";

    std::ostringstream output;
    output << "按相关性排序的记忆与原始历史：\n";
    RecallTrace found; // 返回了哪些条目（S3d 可追溯）
    const std::string rawTag = originTag(reach, rawOrigin);
    for (const auto &entry : ranked)
    {
        if (entry.kind == RecallKind::RawConversation)
        {
            const auto &message = rawMessages[entry.index];
            found.conversations.push_back(message.id);
            output << "- [原始对话/" << message.role << rawTag << "] " << message.content << "\n";
            continue;
        }

        if (entry.kind == RecallKind::StructuredFact)
        {
            const auto &fact = facts[entry.index];
            found.facts.push_back(factRef(user_id, fact.subject_key, fact.predicate));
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
            std::vector<TimestampedMessage> evidence;
            if (fact.has_source_rows && rawVisible)
                evidence = conversationStore.loadByIdRange(
                    user_id, fact.source_start_id, fact.source_end_id, 1);
            if (!evidence.empty())
            {
                output << "  原始对话证据" << rawTag << "：\n";
                for (const auto &message : evidence)
                {
                    if (message.id == excludeConversationId)
                        continue;
                    output << "  [" << message.role << "] " << message.content << "\n";
                }
            }
            continue;
        }

        const auto &memory = memories[entry.index];
        found.memories.push_back(memory.id);
        output << "- [长期记忆/" << memory.memory_type << originTag(reach, memory.origin) << "] "
               << memory.canonical_text << "\n";
        std::vector<TimestampedMessage> evidence;
        if (memory.has_source_rows && rawVisible)
            evidence = conversationStore.loadByIdRange(
                user_id, memory.source_start_id, memory.source_end_id, 1);
        if (!evidence.empty())
        {
            output << "  原始对话证据" << rawTag << "：\n";
            for (const auto &message : evidence)
            {
                if (message.id == excludeConversationId)
                    continue;
                output << "  [" << message.role << "] " << message.content << "\n";
            }
        }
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
    if (result == "没有找到与这些检索词相关的长期记忆或原始对话。")
        return {};
    return result;
}

void MemoryService::clearUser(uint64_t user_id)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        ++resetEpoch[user_id];
        pending.erase(user_id); // 这个人所有会话的批次
    }
    if (backlog != nullptr)
        backlog->clearOwner(kBacklogKind, user_id); // #重置上下文：这个人的学习积压一起删（ADR-037）
    store.clearUser(user_id);
    ++cardGen; // 这个人的卡片一起清掉了
}

void MemoryService::removeBySourceFrom(uint64_t user_id, int64_t firstSourceId)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        ++undoEpoch[user_id];
        if (const auto found = pending.find(user_id); found != pending.end())
        {
            std::map<BatchKey, PendingBatch> &batches = found->second;
            for (auto batch = batches.begin(); batch != batches.end();)
                batch = batch->first.hasSourceRows ? batches.erase(batch) : std::next(batch);
            if (batches.empty())
                pending.erase(found);
        }
    }
    store.deactivateBySourceFrom(user_id, firstSourceId);
    ++cardGen; // 按来源回滚可能撤回了卡片上的改动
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

std::optional<MemoryService::ReadyBatch> MemoryService::takeReadyBatch(const MemoryOptions &options)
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
            ReadyBatch ready{person->first, std::move(batch->second)};
            batches.erase(batch);
            if (batches.empty())
                pending.erase(person);
            return ready;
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
        // 这一份；配置换了，最迟下一轮（约 500 毫秒）起用新值，正在提取的批次不受影响
        const Live<MemoryOptions>::Snapshot options = config.get();
        std::optional<ReadyBatch> ready;
        {
            std::unique_lock<std::mutex> lock(queueMutex);
            queueChanged.wait_for(lock, std::chrono::milliseconds(500));
            if (stopping)
                return;
            ready = takeReadyBatch(*options);
        }

        if (ready && ready->user_id != 0)
        {
            guard.run("提取用户 " + std::to_string(ready->user_id) + " 的记忆",
                      [&] { processBatch(ready->user_id, std::move(ready->batch), options->model); });
            continue;
        }
        // 学习积压（ADR-037）：每 30 秒看一次——丢掉存满 7 天的，到点的原样重发一条；补上了下一轮接着补
        const auto now = std::chrono::steady_clock::now();
        if (backlog == nullptr || now - lastUpkeep < std::chrono::seconds(30))
            continue;
        lastUpkeep = now;
        guard.run("补学习积压", [&] {
            backlog->expire();
            if (replayDue(options->model))
                lastUpkeep = {};
        });
    }
}

void MemoryService::processBatch(uint64_t user_id, PendingBatch batch, const std::string &modelName)
{
    // 写之前先查（S3c，ADR-038）：把这个人已有的主体与和这批对话相关的已有记忆列给提取模型，同一件事沿用
    // 已有的名字，值变了才能正确取代旧值；代码不判断语义
    std::string batchText;
    for (const MemoryTurn &turn : batch.turns)
        batchText += turn.user_text + "\n" + turn.assistant_text + "\n";
    const ExtractionContext known = storeOpen ? store.extractionContext(user_id, batchText) : ExtractionContext{};
    const ExtractionRequest request = extractor.buildRequest(user_id, batch.turns, known);
    const ExtractionOutcome outcome = send(user_id, request, modelName);
    if (outcome.status == ExtractionOutcome::Status::Cancelled)
        return;
    if (outcome.status == ExtractionOutcome::Status::Failed)
    {
        // 换过的模型都没成（ADR-037）：把这次发给模型的请求原样存进学习积压，之后原样重发。在队列锁里确认
        // 这批还作数再存：不把刚被 #重置上下文 清掉的对话存回去
        std::lock_guard<std::mutex> lock(queueMutex);
        if (backlog == nullptr || currentEpoch(user_id, batch.hasSourceRows) != batch.epoch)
            return;
        const nlohmann::json context = {{"source_start_id", request.sourceStartId},
                                        {"source_end_id", request.sourceEndId},
                                        {"origin", request.origin},
                                        {"has_source_rows", request.hasSourceRows}};
        const std::int64_t id =
            backlog->store(kBacklogKind, user_id, request.systemPrompt, request.userPrompt, context.dump());
        if (id != 0)
            LOG_WARNING("长期记忆提取：用户 " + std::to_string(user_id) + " 换过的模型都没成，这次的请求原样存进积压（#" +
                        std::to_string(id) + "），" +
                        std::to_string(LearningBacklogRules::kRetryIntervalSeconds / 60) + " 分钟后重发");
        return;
    }
    applyMutations(user_id, outcome.mutations, batch.epoch, batch.hasSourceRows);
    if (backlog != nullptr)
        backlog->recovered(); // 学习调用成功一次 = 模型恢复了：积压全部重新排上（ADR-037）
}

ExtractionOutcome MemoryService::send(uint64_t user_id, const ExtractionRequest &request, const std::string &modelName)
{
    // 按顺序换模型（ADR-037）：组合根给了顺序就按它试；没给或一个都解析不出时只用 memory.model
    EndpointChain chain = modelChain ? modelChain() : EndpointChain{};
    if (chain.empty())
        chain = extractor.singleModel(modelName);
    return extractor.send(user_id, request, chain);
}

void MemoryService::applyMutations(uint64_t user_id, const std::vector<MemoryMutation> &mutations, uint64_t epoch,
                                   bool hasSourceRows)
{
    if (!isEpochCurrent(user_id, epoch, hasSourceRows))
        return;
    for (const auto &mutation : mutations)
    {
        if (!isEpochCurrent(user_id, epoch, hasSourceRows))
            return;
        // 人物卡的谓词是保留的（ADR-032）：卡片只由 update_person_card 与程序写，批量提取不碰
        if (isPersonCardPredicate(mutation.item.predicate) ||
            isPersonCardPredicate(mutation.item.memory_key))
            continue;
        if (mutation.action == "delete")
            store.deactivate(user_id, mutation.item.memory_key);
        else
            store.upsert(mutation.item);
    }
    if (!mutations.empty())
        LOG_INFO("长期记忆已更新，用户：" + std::to_string(user_id) +
                 "，条目数：" + std::to_string(mutations.size()));
}

bool MemoryService::replayDue(const std::string &modelName)
{
    if (backlog == nullptr)
        return false;
    const std::optional<LearningBacklogEntry> entry = backlog->due(kBacklogKind);
    if (!entry)
        return false;
    const uint64_t user_id = entry->owner;
    // 原样重发存下的那份请求（ADR-037）；来源在上下文里，以前存的没有会话与原文行这两样，按默认算
    ExtractionRequest request;
    request.systemPrompt = entry->systemPrompt;
    request.userPrompt = entry->userPrompt;
    try
    {
        const nlohmann::json context = nlohmann::json::parse(entry->contextJson);
        request.sourceStartId = context.value("source_start_id", std::int64_t{0});
        request.sourceEndId = context.value("source_end_id", std::int64_t{0});
        request.origin = context.value("origin", std::string());
        request.hasSourceRows = context.value("has_source_rows", true);
    }
    catch (const std::exception &)
    {
    }
    uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (stopping)
            return false;
        epoch = currentEpoch(user_id, request.hasSourceRows);
    }
    const ExtractionOutcome outcome = send(user_id, request, modelName);
    if (outcome.status == ExtractionOutcome::Status::Cancelled)
        return false;
    const std::string head = "长期记忆提取：积压 #" + std::to_string(entry->id) + "（用户 " + std::to_string(user_id) + "）";
    if (outcome.status == ExtractionOutcome::Status::Failed)
    {
        const LearningBacklogEntry after = backlog->failedAgain(entry->id);
        if (after.id != 0)
            LOG_WARNING(head + "重发没成（连续第 " + std::to_string(after.failures) + " 次），" +
                        (after.retryAfter != 0 ? std::to_string(LearningBacklogRules::kRetryIntervalSeconds / 60) +
                                                     " 分钟后再试"
                                               : std::string("重试用完，等模型恢复后再补；存满 7 天丢弃")));
        return false;
    }
    applyMutations(user_id, outcome.mutations, epoch, request.hasSourceRows);
    backlog->done(entry->id);
    LOG_INFO(head + "补上了");
    backlog->recovered();
    return true;
}

uint64_t MemoryService::currentEpoch(uint64_t user_id, bool hasSourceRows)
{
    // 两个计数都只增不减，相加后任何一个动过都对不上
    return resetEpoch[user_id] + (hasSourceRows ? undoEpoch[user_id] : 0);
}

bool MemoryService::isEpochCurrent(uint64_t user_id, uint64_t epoch, bool hasSourceRows)
{
    std::lock_guard<std::mutex> lock(queueMutex);
    return currentEpoch(user_id, hasSourceRows) == epoch && !stopping;
}

std::vector<std::pair<std::string, std::string>> MemoryService::cardSlots(uint64_t user_id)
{
    if (!storeOpen)
        return {};
    return store.cardSlots(user_id);
}

bool MemoryService::setCardSlot(uint64_t user_id, const std::string &predicate, const std::string &value,
                                const std::string &canonicalText, int64_t sourceId, const std::string &origin)
{
    if (!storeOpen)
        return false;
    const bool ok = store.setCardSlot(user_id, predicate, value, canonicalText, sourceId, origin);
    ++cardGen;
    return ok;
}

std::vector<std::pair<std::string, std::string>> MemoryService::subjectSlots(uint64_t owner,
                                                                             const std::string &subjectKey,
                                                                             const std::string &predicatePrefix)
{
    if (!storeOpen)
        return {};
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

std::size_t MemoryService::clearSubject(uint64_t owner, const std::string &subjectKey)
{
    if (!storeOpen)
        return 0;
    const std::size_t removed = store.clearSubject(owner, subjectKey);
    ++cardGen;
    return removed;
}
