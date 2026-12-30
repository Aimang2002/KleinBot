#include "MemoryExtractor.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../ModelApiCaller/ModelFailover.h"
#include "../utils/JsonRead.h"
#include "../../Library/nlohmann/json.hpp"
#include <algorithm>
#include <utility>

namespace
{
constexpr const char *kPurpose = "长期记忆提取"; // 换模型的日志与用量统计都用它

double clampScore(double value)
{
    return std::max(0.0, std::min(1.0, value));
}

std::string jsonPayload(const std::string &content)
{
    const std::size_t start = content.find('{');
    const std::size_t end = content.rfind('}');
    if (start == std::string::npos || end == std::string::npos || end < start)
        return {};
    return content.substr(start, end - start + 1);
}
}

std::string commonOrigin(const std::vector<MemoryTurn> &turns)
{
    if (turns.empty())
        return {};
    for (const MemoryTurn &turn : turns)
        if (turn.origin != turns.front().origin)
            return {};
    return turns.front().origin;
}

EndpointChain MemoryExtractor::singleModel(const std::string &modelName) const
{
    const std::optional<ChatModel> model = models.find(modelName);
    if (!model)
    {
        LOG_ERROR("长期记忆模型未注册：" + modelName);
        return {};
    }
    ModelEndpointOptions endpoint;
    endpoint.model = modelName;
    endpoint.endpoint = model->endpoint;
    endpoint.apiKey = model->api_key;
    endpoint.apiStandard = model->api_standard;
    // 来源跟着地址与密钥一起拷：漏了它，同一个注册表端点在自检里会被当成两个对象
    endpoint.source = model->source;
    return EndpointChain{{endpoint, modelName}};
}

ExtractionOutcome MemoryExtractor::extract(uint64_t user_id, const std::vector<MemoryTurn> &turns,
                                           const EndpointChain &chain)
{
    if (turns.empty())
        return {ExtractionOutcome::Status::Done, {}};
    return send(user_id, buildRequest(user_id, turns), chain);
}

ExtractionRequest MemoryExtractor::buildRequest(uint64_t user_id, const std::vector<MemoryTurn> &turns,
                                                const ExtractionContext &known) const
{
    nlohmann::json conversation = nlohmann::json::array();
    int64_t sourceStartId = 0;
    int64_t sourceEndId = 0;
    bool hasSourceRows = true;
    bool hasUnsavedTurns = false;
    for (const auto &turn : turns)
    {
        conversation.push_back({{"user", turn.user_text}, {"assistant", turn.assistant_text}});
        if (sourceStartId == 0 || (turn.source_start_id > 0 && turn.source_start_id < sourceStartId))
            sourceStartId = turn.source_start_id;
        sourceEndId = std::max(sourceEndId, turn.source_end_id);
        // 提取结果分不清出自哪一轮：有一轮的行号是借来的就整批不当原文行用；来源同理，混着的当不知道
        hasSourceRows = hasSourceRows && turn.has_source_rows;
        hasUnsavedTurns = hasUnsavedTurns || isUnsaved(turn);
    }

    ExtractionRequest request;
    request.sourceStartId = sourceStartId;
    request.sourceEndId = sourceEndId;
    request.origin = commonOrigin(turns);
    request.hasSourceRows = hasSourceRows;
    request.hasUnsavedTurns = hasUnsavedTurns;
    request.systemPrompt =
        "你是长期记忆提取器。只提取未来对话仍可能有价值、且能从原文直接确认的信息。"
        "允许类型：profile、preference、relationship、event、state、decision、task、technical。"
        "忽略寒暄、一次性问题、助手推测和无法确认的信息。"
        "memory_key 必须稳定且简短，例如 preference.favorite_game、profile.city；同一事实变化时复用相同 key。"
        "事件类 key 应包含日期或唯一短标识，避免不同事件相互覆盖。"
        "search_text 要包含规范事实以及原文可能使用的同义表达和关键词，以空格分隔。"
        "对于可表示为实体当前属性的资料、偏好、关系状态、项目配置或设备信息，额外输出："
        "subject_key、subject_type、subject_name、subject_aliases、predicate、value_text。"
        "subject_key 必须是稳定且可读的实体标识，例如 user:self、project:kleinbot、person:林安；"
        "predicate 使用稳定的 snake_case 属性名；value_text 保存开放文本值，不要限制为枚举。"
        "复杂事件、长经历或无法稳定拆成实体属性的记忆可以省略这些结构化字段。"
        "若用户明确撤销或要求遗忘某项事实，action 使用 delete，否则使用 upsert。"
        "关于用户本人的事实 subject_key 一律用 user:self，关于助手（你自己）的一律用 assistant:self。"
        "用户消息里会先列出这个人已有的主体和与这段对话相关的已有记忆：写同一个主体就沿用它的 subject_key，"
        "它的新叫法写进 subject_aliases；说的是同一件事就沿用已有的 memory_key 与 predicate，值变了直接写新值"
        "（旧值会自动进历史），不要为同一件事另起新的 key 或 predicate。"
        "只输出 JSON，不要输出 Markdown。格式："
        R"({"memories":[{"action":"upsert","memory_key":"...","memory_type":"preference","canonical_text":"...","search_text":"...","subject_key":"user:self","subject_type":"user","subject_name":"用户本人","subject_aliases":["我","用户"],"predicate":"favorite_game","value_text":"塞尔达传说","importance":0.0,"confidence":0.0}]})";
    request.userPrompt = "用户ID仅用于隔离，不要写入记忆：" + std::to_string(user_id) + "\n";
    // 写之前先查（S3c，ADR-038）：已有的主体与相关的已有记忆列在对话之前
    if (!known.subjects.empty())
    {
        request.userPrompt += "这个人已有的主体（写同一个主体时沿用这里的 subject_key，新的叫法写进 subject_aliases）：\n";
        for (const KnownSubject &subject : known.subjects)
            request.userPrompt += "- " + subject.key + "｜" + subject.name +
                                  (subject.aliases.empty() ? std::string() : "｜别名：" + subject.aliases) + "\n";
    }
    if (!known.related.empty())
    {
        request.userPrompt +=
            "和这段对话相关的已有记忆（说的是同一件事就沿用这里的 memory_key 或 subject_key · predicate，值变了写新值）：\n";
        for (const KnownMemory &memory : known.related)
            request.userPrompt += "- " + memory.label + "：" + memory.text + "\n";
    }
    request.userPrompt +=
        "待分析对话：" + conversation.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return request;
}

ExtractionOutcome MemoryExtractor::send(uint64_t user_id, const ExtractionRequest &extraction,
                                        const EndpointChain &chain)
{
    if (chain.empty())
        return {ExtractionOutcome::Status::Failed, {}};
    ChatRequest request;
    request.temperature = 0.1;
    request.max_tokens = 1600;
    request.usage_label = kPurpose;
    request.conversation_id = conversationIdOf(ConversationKind::Direct, user_id);
    request.system_prompt = extraction.systemPrompt;
    request.history.push_back({"user", extraction.userPrompt});
    const int64_t sourceStartId = extraction.sourceStartId;
    const int64_t sourceEndId = extraction.sourceEndId;

    const FailoverResult result = requestInOrder(chain, kPurpose,
                                                 [this, &request](const ModelEndpointOptions &endpoint)
                                                 { return requester(endpoint, request); });
    const ChatResponse &response = result.response;
    if (response.cancelled)
        return {ExtractionOutcome::Status::Cancelled, {}};
    if (response.code != 200 || response.content.empty())
    {
        LOG_WARNING("长期记忆提取失败，模型返回码：" + std::to_string(response.code));
        return {ExtractionOutcome::Status::Failed, {}};
    }

    std::vector<MemoryMutation> mutations;
    try
    {
        nlohmann::json root = nlohmann::json::parse(jsonPayload(response.content));
        if (!root.contains("memories") || !root["memories"].is_array())
            return {ExtractionOutcome::Status::Done, std::move(mutations)};

        for (const auto &entry : root["memories"])
        {
            if (!entry.is_object())
                continue;
            MemoryMutation mutation;
            mutation.action = json_read::valueOr(entry, "action", "upsert");
            mutation.item.user_id = user_id;
            mutation.item.memory_key = json_read::valueOr(entry, "memory_key", "");
            mutation.item.memory_type = json_read::valueOr(entry, "memory_type", "event");
            mutation.item.canonical_text = json_read::valueOr(entry, "canonical_text", "");
            mutation.item.search_text = json_read::valueOr(entry, "search_text", mutation.item.canonical_text);
            mutation.item.subject_key = json_read::valueOr(entry, "subject_key", "");
            mutation.item.subject_type = json_read::valueOr(entry, "subject_type", "");
            mutation.item.subject_name = json_read::valueOr(entry, "subject_name", "");
            mutation.item.predicate = json_read::valueOr(entry, "predicate", "");
            mutation.item.value_text = json_read::valueOr(entry, "value_text", "");
            if (entry.contains("subject_aliases") && entry["subject_aliases"].is_array())
            {
                for (const auto &alias : entry["subject_aliases"])
                {
                    if (alias.is_string() && !alias.get<std::string>().empty())
                        mutation.item.subject_aliases.push_back(alias.get<std::string>());
                }
            }
            mutation.item.importance = clampScore(json_read::valueOr(entry, "importance", 0.5));
            mutation.item.confidence = clampScore(json_read::valueOr(entry, "confidence", 0.5));
            mutation.item.source_start_id = sourceStartId;
            mutation.item.source_end_id = sourceEndId;
            mutation.item.origin = extraction.origin;
            mutation.item.has_source_rows = extraction.hasSourceRows;

            const bool hasStructuredField = !mutation.item.subject_key.empty() ||
                                            !mutation.item.predicate.empty() ||
                                            !mutation.item.value_text.empty();
            const bool hasCompleteStructuredFact = !mutation.item.subject_key.empty() &&
                                                   !mutation.item.predicate.empty() &&
                                                   !mutation.item.value_text.empty();
            if (hasStructuredField && !hasCompleteStructuredFact)
            {
                mutation.item.subject_key.clear();
                mutation.item.subject_type.clear();
                mutation.item.subject_name.clear();
                mutation.item.subject_aliases.clear();
                mutation.item.predicate.clear();
                mutation.item.value_text.clear();
            }
            if (mutation.item.memory_key.empty() && hasCompleteStructuredFact)
                mutation.item.memory_key = mutation.item.subject_key + "." + mutation.item.predicate;
            if (mutation.item.memory_key.empty())
                continue;
            if (mutation.action != "delete" && mutation.item.canonical_text.empty())
                continue;
            mutations.push_back(std::move(mutation));
        }
    }
    catch (const std::exception &error)
    {
        // 整份读不出（如回复被截断）这批就不记，也不算没成：同样的输入重发多半还是读不出，
        // 而学习积压在模型恢复时把次数清零，进去了总重试次数没有上限
        LOG_ERROR("长期记忆 JSON 解析失败：" + log_text::reasonOf(error));
    }
    return {ExtractionOutcome::Status::Done, std::move(mutations)};
}
