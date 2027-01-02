#include "ChatService.h"
#include "../Affect/ReplyCheck.h"
#include "../Application/RecallContextInjection.h"
#include "../Application/ReplyConstraints.h"
#include "../Application/ToolGuidance.h"
#include "../Application/ToolLoop.h"
#include "../Application/ToolPolicyFilter.h"
#include "../Health/ServiceFailure.h"
#include "../utils/LocalDate.h"
#include "../Memory/MemoryService.h"
#include "../Tool/ToolContext.h"
#include "../utils/Utils.hpp"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../ModelApiCaller/ModelFailover.h"
#include "../Port/UsageLabels.h"

namespace
{
ChatReply failedReply(ChatReply reply, ReplyFailure failure)
{
    reply.status = ReplyStatus::Failed;
    reply.failure = failure;
    return reply;
}

void appendNoteIfAny(ChatRequest &request, const std::string &note)
{
    if (!note.empty())
        appendContextNote(request, note);
}

std::string scopeLabel(const ConversationScope &scope)
{
    return "用户 " + std::to_string(scope.speaker) + (scope.id.empty() ? "" : "，会话 " + scope.id);
}
} // namespace

// 对方这句话记在哪
struct ChatService::StoredQuestion
{
    int64_t rowId = 0;    // 会话历史里的行号；没留历史时为 0
    int64_t sourceId = 0; // 记进长期记忆时的来源；没留历史时是借来的
    // 长期记忆按说话人找原文、按说话人撤回：历史记在别人名下、或没留历史时，这个行号对说话人来说不是自己的行
    bool belongsToSpeaker = false;
};

// 可以发出去的请求
struct ChatService::PreparedRequest
{
    ChatCallBundle call;
    std::vector<std::string> offeredTools; // 工具表、使用规则、工具循环的开放名单都是这一份
    CurrentImageRoute imageRoute = CurrentImageRoute::None;
    RecallTrace recalled; // 自动召回真放进请求的
};

// 工具循环跑完之后
struct ChatService::AskedModel
{
    ToolLoopResult loop;
    ChatCallBundle call; // 请求此时的样子，工具来回都在里面；不合格重说时接着它
};

namespace
{
// 这一轮的答复，还没核对
struct Answer
{
    std::string words;
    std::string finishReason;
    bool fromTool = false; // 工具的终态结果就是答复，不是她的话
};

Answer answerOf(const ToolLoopResult &loop)
{
    const bool fromTool = loop.stop == ToolLoopStop::Terminal;
    return {fromTool ? loop.terminal_content : loop.response.content, loop.response.finish_reason, fromTool};
}

bool wasCancelled(const ToolLoopResult &loop)
{
    return loop.stop == ToolLoopStop::Cancelled || loop.stop == ToolLoopStop::ToolCancelled;
}

std::optional<ReplyFailure> failureOf(const ToolLoopResult &loop)
{
    if (loop.stop == ToolLoopStop::RoundLimit)
    {
        LOG_WARNING("收尾请求仍然要求调用工具，强制结束");
        return ReplyFailure::ToolRoundsExhausted;
    }
    if (loop.response.code != 200 && loop.stop != ToolLoopStop::Terminal)
    {
        LOG_ERROR("模型服务报错：" + service_failure::forLog(loop.response.code, loop.response.error_message));
        return ReplyFailure::ModelServiceError;
    }
    return std::nullopt;
}

// 回答被截断或拦下：她的话保持原样，这件事另外带出去
std::optional<ReplyNotice> noticeOf(const std::string &finishReason)
{
    if (finishReason == "length")
    {
        LOG_WARNING("该模型的回答长度超出了管理员设定的最大限制...");
        return ReplyNotice::Truncated;
    }
    if (finishReason == "content_filter")
    {
        LOG_WARNING("该模型的回答内容被AI morality filter拦截...");
        return ReplyNotice::ContentFiltered;
    }
    return std::nullopt;
}

ChatMessage wrapUpNote()
{
    // 收尾指令作为 user 消息追加在尾部，tools 表原样保留：
    // 清空 tools 会改动前缀最前端，使该请求的全量历史缓存作废
    return {"user", "[系统注] 工具调用轮次已达上限，不得再调用任何工具。"
                    "必须基于对话中已有的工具证据直接回答用户最初的问题，"
                    "证据不足时明确说明具体缺了什么，不要请用户重试。"};
}
} // namespace

ChatReply ChatService::reply(const ConversationScope &scope, const std::string &text, ReplyExtras extras)
{
    const ReplyConstraints *const constraints = extras.constraints;
    const StoredQuestion question = storeQuestion(scope, text);
    ChatReply result;
    result.user_message_id = question.rowId;
    result.source_id = question.sourceId;

    std::optional<PreparedRequest> prepared = prepare(scope, text, question, std::move(extras));
    if (!prepared)
        return failedReply(std::move(result), ReplyFailure::ModelNotRegistered);
    result.recalled = prepared->recalled;

    LOG_INFO("请求模型：" + scopeLabel(scope));
    const ToolContext toolContext = toolContextFor(scope, text, question, prepared->call.model_name);
    const AskedModel asked = askWithTools(std::move(*prepared), toolContext);
    const ToolLoopResult &loop = asked.loop;
    result.outbound_messages = loop.outbound_messages;
    result.toolRecalled = loop.recalled;
    result.toolsUsed = loop.toolsUsed;
    if (wasCancelled(loop))
        return result;
    result.lookups = loop.lookups;
    result.toolsSawPersonal = loop.personal;
    if (const std::optional<ReplyFailure> failure = failureOf(loop))
        return failedReply(std::move(result), *failure);

    Answer answer = answerOf(loop);
    if (answer.words.empty())
    {
        // HTTP 200 的返回里也可能带着错误对象（见 Port/LLMPort.h）
        LOG_WARNING("模型没给内容：" + service_failure::forLog(loop.response.code, loop.response.error_message));
        result.status = ReplyStatus::NoContent;
        return result;
    }

    // 结构核对（经历层 E1“后核”，计划 v2 生效时）：落库之前核对她这句
    if (constraints != nullptr && !constraints->lengthTier.empty() && !answer.fromTool)
    {
        const affect::SettledReply settled =
            checkedWords(asked.call, constraints->lengthTier, answer.words, answer.finishReason);
        result.checkDeviation = settled.deviation;
        if (!settled.send)
            return result; // 不发（Silent）：不落 assistant 消息
        answer.words = settled.text;
    }

    storeAnswer(scope, text, question, answer.words, loop.context_annotations);

    const std::optional<ReplyNotice> notice = noticeOf(answer.finishReason);
    LOG_INFO("模型回复：" + scopeLabel(scope) + "，" + log_text::charCount(answer.words));
    if (loop.suppress_text_reply)
        return result;
    result.status = ReplyStatus::Spoke;
    result.text = answer.words;
    // 只有空白等于没说话，不单独发一条提示
    if (!utils::trim(answer.words).empty())
        result.notice = notice;
    return result;
}

ChatService::StoredQuestion ChatService::storeQuestion(const ConversationScope &scope, const std::string &text) const
{
    // 只落用户原文：请求级临时上下文（群背景）不经过这里
    StoredQuestion question;
    if (scope.historyOf)
        question.rowId = this->userSession.appendMessage(*scope.historyOf, "user", text, scope.id);
    question.sourceId = scope.historyOf ? question.rowId : this->memoryService.latestSourceId();
    question.belongsToSpeaker = scope.historyOf == scope.speaker;
    return question;
}

// 各段的先后就是请求里的先后，也决定前缀缓存能不能接上，不要调换
std::optional<ChatService::PreparedRequest> ChatService::prepare(const ConversationScope &scope,
                                                                 const std::string &text,
                                                                 const StoredQuestion &question,
                                                                 ReplyExtras extras) const
{
    const ReplyConstraints *const constraints = extras.constraints;
    // USS 负责裁切、查模型、拼超参数
    std::optional<ChatCallBundle> bundle =
        this->userSession.buildChatRequest(RequestSources{scope.historyOf, scope.personaOf}, true,
                                           constraints == nullptr || constraints->serviceContract);
    if (!bundle)
    {
        LOG_ERROR("ChatService::reply 模型未注册，user_id=" + std::to_string(scope.personaOf));
        return std::nullopt;
    }
    PreparedRequest prepared;
    prepared.call = std::move(*bundle);
    ChatRequest &request = prepared.call.request;
    request.usage_label = extras.usageLabel;
    request.conversation_id = scope.id;

    const bool historyIsReady = extras.readyHistory.has_value();
    if (historyIsReady)
    {
        // 下面各处都往最后一条 user 消息上加东西：另起一条接住，现成的那份就不会被改
        request.history = std::move(*extras.readyHistory);
        request.history.push_back({"user", {}});
    }
    else if (!scope.historyOf)
        request.history.push_back({"user", text}); // 不带历史时，当前这句由这里放进请求
    const std::string digest = currentDigest(scope, prepared.call);

    if (!extras.requestContext.empty() && !appendTransientUserContext(request, extras.requestContext))
        LOG_WARNING("请求上下文注入失败：请求中没有 user 消息");
    // 单轮情境注记紧跟服务契约：行为约束归 system，先于后续工具规则注入。计划的分寸注记（R1.c）跟在它后面
    request.system_prompt += extras.situationNote;
    if (constraints != nullptr)
        request.system_prompt += planNote(*constraints);

    prepared.imageRoute = routeCurrentImage(request, prepared.call.model, prepared.call.model_name,
                                            std::move(extras.currentImage));
    prepared.offeredTools = offeredToolsFor(scope, constraints);
    offerTools(request, prepared.offeredTools);

    appendTurnNotes(request, prepared.imageRoute, extras.tailNote, constraints);
    prepared.recalled = attachMemory(request, scope, text, question, historyIsReady);
    // 早前对话摘要挂在窗口的第一句上；只剩一句时和召回块同在一条，后注入才能排在它前面。只改请求副本
    if (!digest.empty() && !attachDigestContext(request, digest))
        LOG_WARNING("早前对话摘要注入失败：请求中没有 user 消息");
    // 没有只这一次用的东西，就不留空的一条：现成的历史原样发出，下一次才能接着用它的缓存
    if (historyIsReady && request.history.back().content.empty() && request.history.back().images.empty())
        request.history.pop_back();
    return prepared;
}

// 滚动摘要（2026-11-08）：锚点这一轮前移时，把移出窗口的原文在锁外交杂务模型合并进摘要；
// 失败时保留旧摘要，被移出的那段丢弃
std::string ChatService::currentDigest(const ConversationScope &scope, const ChatCallBundle &call) const
{
    if (!scope.historyOf || call.evicted_lines.empty() || !this->digestWorker)
        return call.digest_before;
    const std::string merged = mergeDigest(this->digestWorker, kPrivateChatDigestSystem, call.digest_before,
                                           call.evicted_lines, scope.id);
    if (merged.empty())
    {
        LOG_WARNING("私聊上下文摘要合并失败（杂务模型无返回）：保留旧摘要，移出窗口的原文丢弃");
        return call.digest_before;
    }
    this->userSession.setContextDigest(*scope.historyOf, merged);
    return merged;
}

// 先按场合（Tool::offeredIn）与可用性取，再按计划收窄（R1.c）
std::vector<std::string> ChatService::offeredToolsFor(const ConversationScope &scope,
                                                      const ReplyConstraints *constraints) const
{
    const std::vector<std::string> names =
        this->tools.namesIn(venueOf(scope.sharedScopeId, scope.speaker, managerId));
    if (constraints == nullptr)
        return names;
    return filterToolNames(names, constraints->toolPolicy, constraints->allowedTools);
}

// 工具表与使用规则用同一份名单：规则不提没开放的工具，免得诱导调用后被拒、白耗一趟工具轮
void ChatService::offerTools(ChatRequest &request, const std::vector<std::string> &names) const
{
    request.tools.clear();
    for (const std::string &name : names)
        if (const std::optional<std::string> schema = this->tools.schemaFor(name))
            request.tools.push_back(*schema);
    request.system_prompt += composeToolGuidance(this->tools, names, GuidanceScene::Conversation,
                                                 {localDateIsoOf(this->clock())});
}

// 每轮都变的话放在消息尾部而不是 system：system 在前缀最前端，一变整个前缀缓存就作废
void ChatService::appendTurnNotes(ChatRequest &request, CurrentImageRoute imageRoute, const std::string &tailNote,
                                  const ReplyConstraints *constraints) const
{
    if (imageRoute == CurrentImageRoute::NativeMultimodal)
        appendNoteIfAny(request, imageNotes.attached);
    else if (imageRoute == CurrentImageRoute::ToolFallback)
        appendNoteIfAny(request, imageNotes.notAttached);
    appendNoteIfAny(request, tailNote);
    if (constraints != nullptr)
        appendNoteIfAny(request, constraints->taskNote); // 计划 v2 的本轮任务句（经历层 E1）
}

// 自动召回。返回真放进请求的条目：没放进去就不算她拿到（S3d）
RecallTrace ChatService::attachMemory(ChatRequest &request, const ConversationScope &scope, const std::string &text,
                                      const StoredQuestion &question, bool historyIsReady) const
{
    RecallTrace trace;
    const std::string evidence =
        this->memoryService.recallForMessage(scope.speaker, text, question.rowId, &trace, scope.automaticReach);
    if (evidence.empty())
        return {};
    if (historyIsReady ? attachRecallAsBackground(request, evidence) : attachRecallContext(request, evidence))
        return trace;
    LOG_WARNING("自动召回证据注入失败：请求中没有 user 消息");
    return {};
}

ToolContext ChatService::toolContextFor(const ConversationScope &scope, const std::string &text,
                                        const StoredQuestion &question, const std::string &modelName)
{
    ToolContext context;
    context.user_id = scope.speaker;
    context.user_message_id = question.rowId;
    context.user_text = text;
    context.shared_scope_id = scope.sharedScopeId;
    context.conversation_id = scope.id;
    context.recall_reach = scope.toolReach;
    context.has_source_rows = question.belongsToSpeaker;
    context.borrowed_source_id = question.belongsToSpeaker ? 0 : question.sourceId;
    context.model_name = modelName;
    context.user_images_by_id_only = scope.speakerImagesByIdOnly;
    context.readable_cards = scope.readableCards;
    context.whole_cards = scope.wholeCards;
    context.card_notes = scope.cardNotes;
    context.echo_whole_cards = scope.echoWholeCards;
    context.reminder_place_of = scope.reminderPlaceOf;
    return context;
}

// 第一次请求。接口明确不收图片时撤掉图片再问一次
ChatResponse ChatService::askFirst(ChatCallBundle &call, CurrentImageRoute imageRoute) const
{
    ChatResponse response = this->dock.RequestChat(call.model, call.model_name, call.request);
    if (response.cancelled || imageRoute != CurrentImageRoute::NativeMultimodal || !response.multimodal_unsupported)
        return response;
    const std::size_t removedImages = removeRequestImages(call.request);
    LOG_WARNING("当前主模型接口明确拒绝多模态内容，已移除 " + std::to_string(removedImages) +
                " 张图片，改由看图工具查看");
    appendNoteIfAny(call.request, imageNotes.takenBack);
    return this->dock.RequestChat(call.model, call.model_name, call.request);
}

// 请求模型并跑工具循环（Application/ToolLoop，与话题会话轮共用同一实现）
ChatService::AskedModel ChatService::askWithTools(PreparedRequest prepared, const ToolContext &context) const
{
    ChatCallBundle call = std::move(prepared.call);
    ChatResponse first = askFirst(call, prepared.imageRoute);
    // 往后的各轮：工具结果之后、轮数到顶的收尾、不合格重说
    call.request.usage_label = followUpUsageLabel(call.request.usage_label);

    ToolLoopHooks hooks;
    hooks.maxRounds = max_tool_rounds;
    hooks.request = [this, &call](const std::vector<ChatMessage> &)
    { return this->dock.RequestChat(call.model, call.model_name, call.request); };
    hooks.permitted = [this, &context](const Tool &tool)
    { return !tool.requiresAdmin() || context.user_id == managerId; };
    // 模型点了这一场合没给它的工具（如群里点认识账本）按“未开放”拒绝
    hooks.offered = [&offered = prepared.offeredTools](const std::string &name)
    { return std::find(offered.begin(), offered.end(), name) != offered.end(); };
    hooks.onRoundLimit = [this, &call](std::vector<ChatMessage> &history)
    {
        // 到达轮次上限不丢弃证据：让模型基于已有结果收尾作答
        LOG_WARNING("工具调用轮次超过上限，基于已有证据收尾作答");
        history.push_back(wrapUpNote());
        return this->dock.RequestChat(call.model, call.model_name, call.request);
    };
    ToolLoopResult loop = runToolLoop(call.request.history, std::move(first), &this->tools, context, hooks);
    return {std::move(loop), std::move(call)};
}

// 核对她这句，不合格重说一次。重说的请求是副本：她那句作为 assistant 消息，再追加一条说明哪里不合格的
// user 消息，工具表不动（前缀缓存）；第二次要工具、失败或没有文字时按第一次的文字下结论。
// finishReason：重说成功后换成第二次的
affect::SettledReply ChatService::checkedWords(const ChatCallBundle &call, const std::string &lengthTier,
                                               const std::string &words, std::string &finishReason) const
{
    affect::SettledReply settled = affect::checkWithRetry(
        words, affect::lengthTierOr(lengthTier),
        [this, &call, &words, &finishReason](const std::string &note) -> std::optional<std::string>
        {
            LOG_INFO("结构核对：回复不合格，重说一次");
            ChatRequest retry = call.request;
            retry.history.push_back({"assistant", words});
            retry.history.push_back({"user", "[系统注] " + note});
            const ChatResponse again = this->dock.RequestChat(call.model, call.model_name, retry);
            if (again.cancelled || again.code != 200 || !again.tool_calls.empty() ||
                utils::trim(again.content).empty())
                return std::nullopt;
            finishReason = again.finish_reason;
            return again.content;
        });
    if (!settled.deviation.empty())
        LOG_INFO("结构核对偏差：" + settled.deviation);
    return settled;
}

// 她的话连同工具留下的注记写进历史，再送去提取长期记忆（那里只要她的话）
void ChatService::storeAnswer(const ConversationScope &scope, const std::string &text, const StoredQuestion &question,
                              const std::string &words, const std::vector<std::string> &annotations) const
{
    if (!scope.historyOf)
        return;
    std::string stored = words;
    for (const std::string &annotation : annotations)
        stored += "\n" + annotation;
    const int64_t rowId = this->userSession.appendMessage(*scope.historyOf, "assistant", stored, scope.id);
    this->memoryService.enqueueTurn(scope.speaker, text, words, question.rowId, rowId, scope.id,
                                    question.belongsToSpeaker);
}

std::string ChatService::toolGuidance(GuidanceScene scene, ToolVenue venue) const
{
    return composeToolGuidance(tools, tools.namesIn(venue), scene, {localDateIsoOf(clock())});
}

void ChatService::rememberTurn(const ConversationScope &scope, const std::string &text, const std::string &spoken,
                               int64_t sourceId)
{
    this->memoryService.enqueueTurn(scope.speaker, text, spoken, sourceId, sourceId, scope.id, false);
}

std::string ChatService::buildOnce(const std::string &systemPrompt, const std::string &userPrompt,
                                   const std::string &usageLabel, const std::string &conversationId)
{
    return buildOnceWith(ModelEndpointOptions{}, systemPrompt, userPrompt, 0, usageLabel, conversationId);
}

namespace
{
// 一次性调用的请求（buildOnceWith / buildOnceInOrder 共用）
ChatRequest onceRequest(const std::string &systemPrompt, const std::string &userPrompt, long timeoutMs,
                        const std::string &usageLabel, const std::string &conversationId)
{
    ChatRequest request;
    request.temperature = 0.3; // 判断/压缩类任务要稳定，不要创造性
    request.timeout_ms = timeoutMs;
    request.usage_label = usageLabel;
    request.conversation_id = conversationId;
    request.system_prompt = systemPrompt;
    request.history.push_back({"user", userPrompt});
    return request;
}

// 一次性调用没成的日志。504 是适配器把 libcurl 的超时映射出来的本地码，不是供应商回的：调用方给了
// 短超时（判定器 60 秒、回想 120 秒）到点掐掉是预期内的快速失败，调用方自己兜底（回退基线 / 退避重试），
// 记 WARNING 就够；ERROR 留给 503 与真正的 4xx/5xx（2026-11-22 部署者：ERROR 出现就该是要看的事）
void logOnceFailure(const std::string &caller, int code, long timeoutMs)
{
    const std::string message = caller + " 调用 LLM 失败：" + std::to_string(code);
    if (code == 504 && timeoutMs > 0)
        LOG_WARNING(message + "（本次超时上限 " + std::to_string(timeoutMs) + " ms，已到点掐掉）");
    else
        LOG_ERROR(message);
}
} // namespace

std::string ChatService::buildOnceWith(const ModelEndpointOptions &worker,
                                       const std::string &systemPrompt,
                                       const std::string &userPrompt,
                                       long timeoutMs, const std::string &usageLabel,
                                       const std::string &conversationId)
{
    // 本次调用的配置快照（ADR-023）：回退用的默认模型取这一份
    const Live<ChatOptions>::Snapshot chat = this->chatConfig.get();
    const ChatRequest request = onceRequest(systemPrompt, userPrompt, timeoutMs, usageLabel, conversationId);

    ChatResponse response;
    if (worker.configured())
    {
        // 杂务专用端点（调用方已按注册表解析）：与 drawing/vision 相同的直连模式
        response = this->dock.RequestChat(worker, request);
    }
    else
    {
        const std::optional<ChatModel> model = this->models.find(chat->defaultModel);
        if (!model)
        {
            LOG_ERROR("DEFAULT_MODEL 未在 ModelsName.json 注册：" + chat->defaultModel);
            return {};
        }
        response = this->dock.RequestChat(*model, chat->defaultModel, request);
    }
    if (response.cancelled)
        return {};
    if (response.code != 200)
    {
        logOnceFailure("ChatService::buildOnceWith", response.code, timeoutMs);
        return {};
    }
    return utils::trim(response.content);
}

ChatService::OnceAnswer ChatService::buildOnceInOrder(const EndpointChain &chain, const std::string &purpose,
                                                      const std::string &systemPrompt,
                                                      const std::string &userPrompt, long timeoutMs,
                                                      const std::string &conversationId)
{
    if (chain.empty())
        return {buildOnceWith(ModelEndpointOptions{}, systemPrompt, userPrompt, timeoutMs, purpose, conversationId),
                this->chatConfig.get()->defaultModel};
    const ChatRequest request = onceRequest(systemPrompt, userPrompt, timeoutMs, purpose, conversationId);
    const FailoverResult result = requestInOrder(chain, purpose,
                                                 [this, &request](const ModelEndpointOptions &endpoint)
                                                 { return this->dock.RequestChat(endpoint, request); });
    if (result.response.cancelled)
        return {{}, result.modelLabel};
    if (result.response.code != 200)
    {
        // 前面没成的已由 requestInOrder 记过“改用…”，这里只记最后一个
        logOnceFailure("ChatService::buildOnceInOrder", result.response.code, timeoutMs);
        return {{}, result.modelLabel};
    }
    return {utils::trim(result.response.content), result.modelLabel};
}

ChatResponse ChatService::requestInCharacter(uint64_t personaSourceId, const std::string &systemNote,
                                             const std::vector<ChatMessage> &history,
                                             const std::vector<std::string> &toolSchemas,
                                             bool serviceContract, const std::string &usageLabel,
                                             const std::string &conversationId)
{
    // 历史由调用方给定：不前移该用户的私聊锚点（trimWindow=false）
    auto bundleOpt = this->userSession.buildChatRequest(personaSourceId, false, serviceContract);
    if (!bundleOpt)
    {
        LOG_ERROR("ChatService::requestInCharacter 模型未注册，user_id=" +
                  std::to_string(personaSourceId));
        return {};
    }
    auto &bundle = *bundleOpt;

    // 人格与服务契约照常装配；历史与工具完全由调用方给定，不读会话镜像、
    // 不落库、不入长期记忆——话题会话是公共临时上下文，与任何真人会话无关
    bundle.request.history = history;
    bundle.request.tools = toolSchemas;
    bundle.request.system_prompt += systemNote;
    bundle.request.usage_label = usageLabel;
    bundle.request.conversation_id = conversationId;

    return this->dock.RequestChat(bundle.model, bundle.model_name, bundle.request);
}

std::string ChatService::replyInCharacter(uint64_t user_id, const std::string &prompt,
                                          const std::string &usageLabel,
                                          const std::string &conversationId)
{
    // 单轮、历史清空：不前移私聊锚点，也不注入私聊摘要（trimWindow=false）
    auto bundleOpt = this->userSession.buildChatRequest(user_id, false);
    if (!bundleOpt)
    {
        LOG_ERROR("ChatService::replyInCharacter 模型未注册，user_id=" + std::to_string(user_id));
        return {};
    }
    auto &bundle = *bundleOpt;

    // 单轮：人格与服务契约照常装配，历史清空、不带工具。
    // prompt 必须手动塞进 history——buildChatRequest 只装配会话镜像，
    // 这里不落库，不 append 就没有任何 user 消息
    bundle.request.history.clear();
    bundle.request.history.push_back({"user", prompt});
    bundle.request.tools.clear();
    bundle.request.system_prompt +=
        "\n\n刚才那条不是正式对话，是一个需要你随口回应的小场景：你输出的这句话"
        "会被原样发到QQ里，所以直接说那句话本身——口语、自然，不要前缀、引号、"
        "解释或任何确认语。";
    bundle.request.usage_label = usageLabel;
    bundle.request.conversation_id = conversationId;
    bundle.request.timeout_ms = kInCharacterTimeoutMs;

    ChatResponse response = this->dock.RequestChat(bundle.model, bundle.model_name, bundle.request);
    if (response.cancelled)
        return {};
    if (response.code != 200)
    {
        LOG_ERROR("ChatService::replyInCharacter 调用 LLM 失败：" + std::to_string(response.code));
        return {};
    }
    return utils::trim(response.content);
}
