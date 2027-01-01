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

ChatReply ChatService::reply(const ConversationScope &scope, const std::string &text, ReplyExtras extras)
{
    const ReplyConstraints *const constraints = extras.constraints;
    const bool historyIsReady = extras.readyHistory.has_value();
    ChatReply resultReply;
    // 1. 增量追加用户这句（内存 + SQLite 同步落盘）：上下文对所有用户开放。
    // 只落用户原文；请求级临时上下文（群背景）不经过本函数持久化。
    const int64_t userMessageId =
        scope.historyOf ? this->userSession.appendMessage(*scope.historyOf, "user", text, scope.id) : 0;
    resultReply.user_message_id = userMessageId;
    resultReply.source_id = scope.historyOf ? userMessageId : this->memoryService.latestSourceId();
    // 长期记忆按说话人找原文、按说话人撤回：历史记在别人名下、或没留历史时，这个行号对说话人来说不是自己的行
    const bool rowsBelongToSpeaker = scope.historyOf == scope.speaker;

    // 2. 构造请求包（USS 负责裁切、查模型、拼超参数）
    auto bundleOpt = this->userSession.buildChatRequest(
        RequestSources{scope.historyOf, scope.personaOf}, true,
        constraints == nullptr || constraints->serviceContract);
    if (!bundleOpt)
    {
        LOG_ERROR("ChatService::reply 模型未注册，user_id=" + std::to_string(scope.personaOf));
        return failedReply(std::move(resultReply), ReplyFailure::ModelNotRegistered);
    }
    auto &bundle = *bundleOpt;
    if (historyIsReady)
    {
        // 下面各处都往最后一条 user 消息上加东西：另起一条接住，现成的那份就不会被改
        bundle.request.history = std::move(*extras.readyHistory);
        bundle.request.history.push_back({"user", {}});
    }
    else if (!scope.historyOf)
        bundle.request.history.push_back({"user", text}); // 不带历史时，当前这句由这里放进请求

    // 滚动摘要（2026-11-08）：锚点这一轮前移时，把移出窗口的原文在锁外交杂务模型
    // 合并进摘要；失败或未注入 worker 时保留旧摘要，被移出的那段丢弃（此前行为）
    std::string contextDigest = bundle.digest_before;
    if (scope.historyOf && !bundle.evicted_lines.empty() && this->digestWorker)
    {
        const std::string merged = mergeDigest(this->digestWorker, kPrivateChatDigestSystem,
                                               contextDigest, bundle.evicted_lines, scope.id);
        if (!merged.empty())
        {
            contextDigest = merged;
            this->userSession.setContextDigest(*scope.historyOf, contextDigest);
        }
        else
        {
            LOG_WARNING("私聊上下文摘要合并失败（杂务模型无返回）：保留旧摘要，移出窗口的原文丢弃");
        }
    }

    // 请求级临时上下文只修改请求副本，不写会话历史、不参与召回/提取
    if (!extras.requestContext.empty() &&
        !appendTransientUserContext(bundle.request, extras.requestContext))
        LOG_WARNING("请求上下文注入失败：请求中没有 user 消息");

    // 单轮情境注记紧跟服务契约：行为约束归 system，先于后续工具规则注入
    if (!extras.situationNote.empty())
        bundle.request.system_prompt += extras.situationNote;
    // 计划的分寸注记（R1.c）紧跟情境注记；无约束时不改动
    if (constraints != nullptr)
        bundle.request.system_prompt += planNote(*constraints);

    const CurrentImageRoute imageRoute = routeCurrentImage(
        bundle.request, bundle.model, bundle.model_name, std::move(extras.currentImage));

    // 3. 塞入可用工具。使用规则由各工具自带（Tool::usageGuidance），经 composeToolGuidance
    // 按固定顺序组装：生产工具集下与此前手写的规则文本逐字节一致（system 前缀缓存稳定）
    // 计划收窄（R1.c）：工具表、使用规则与下方工具循环的开放名单用同一份过滤结果
    //（规则不提没开放的工具，免得诱导调用后被拒、白耗一趟工具轮）
    // 可用工具（Tool::available，如联网工具的启用开关）在这里取一次，工具表与使用规则用同一份
    // 工具适用场合（Tool::offeredIn）：群里被 @ 时才有 leave_topic 这类只在群里有意义的工具；
    // 管理员私聊里才有认识账本的工具（ADR-028）
    std::vector<std::string> offeredToolNames =
        this->tools.namesIn(venueOf(scope.sharedScopeId, scope.speaker, managerId));
    if (constraints != nullptr)
        offeredToolNames = filterToolNames(offeredToolNames, constraints->toolPolicy,
                                           constraints->allowedTools);
    bundle.request.tools.clear();
    for (const std::string &name : offeredToolNames)
        if (const std::optional<std::string> schema = this->tools.schemaFor(name))
            bundle.request.tools.push_back(*schema);
    bundle.request.system_prompt += composeToolGuidance(
        this->tools, offeredToolNames, GuidanceScene::Conversation, {localDateIsoOf(this->clock())});
    // 每轮互斥的路由指令必须注入消息尾部而不是 system：
    // system 位于前缀最前端，图片/文本交替会反复作废整个前缀缓存
    if (imageRoute == CurrentImageRoute::NativeMultimodal)
        appendNoteIfAny(bundle.request, imageNotes.attached);
    else if (imageRoute == CurrentImageRoute::ToolFallback)
        appendNoteIfAny(bundle.request, imageNotes.notAttached);
    // 调用方给的当轮尾部注记（R2.2 连发：后面还有哪几条、会各自单独回复）
    appendNoteIfAny(bundle.request, extras.tailNote);
    // 计划 v2 的本轮任务句（经历层 E1）：每轮都变，同样只进请求副本的尾部
    if (constraints != nullptr && !constraints->taskNote.empty())
        appendContextNote(bundle.request, constraints->taskNote);

    RecallTrace automaticTrace;
    const std::string automaticRecall = this->memoryService.recallForMessage(
        scope.speaker, text, userMessageId, &automaticTrace, scope.automaticReach);
    if (!automaticRecall.empty())
    {
        if (historyIsReady ? attachRecallAsBackground(bundle.request, automaticRecall)
                           : attachRecallContext(bundle.request, automaticRecall))
            resultReply.recalled = automaticTrace; // 真放进请求了才算她拿到（S3d）
        else
            LOG_WARNING("自动召回证据注入失败：请求中没有 user 消息");
    }
    // 早前对话摘要与召回证据同一注入点，后注入以位于召回块之前；只改请求副本
    if (!contextDigest.empty() && !attachDigestContext(bundle.request, contextDigest))
        LOG_WARNING("早前对话摘要注入失败：请求中没有 user 消息");
    // 没有只这一次用的东西，就不留空的一条：现成的历史原样发出，下一次才能接着用它的缓存
    if (historyIsReady && bundle.request.history.back().content.empty() &&
        bundle.request.history.back().images.empty())
        bundle.request.history.pop_back();

    // 4. 调用 LLM + 工具调用循环
    LOG_INFO("请求模型：" + scopeLabel(scope));
    bundle.request.usage_label = extras.usageLabel;
    bundle.request.conversation_id = scope.id;
    ChatResponse response = this->dock.RequestChat(bundle.model, bundle.model_name, bundle.request);
    if (response.cancelled)
        return resultReply;
    if (imageRoute == CurrentImageRoute::NativeMultimodal &&
        response.multimodal_unsupported)
    {
        const std::size_t removedImages = removeRequestImages(bundle.request);
        LOG_WARNING("当前主模型接口明确拒绝多模态内容，已移除 " +
                    std::to_string(removedImages) + " 张图片，改由看图工具查看");
        appendNoteIfAny(bundle.request, imageNotes.takenBack);
        response = this->dock.RequestChat(bundle.model, bundle.model_name, bundle.request);
        if (response.cancelled)
            return resultReply;
    }

    // 往后的各轮：工具结果之后、轮数到顶的收尾、不合格重说
    bundle.request.usage_label = followUpUsageLabel(extras.usageLabel);
    // 工具循环（Application/ToolLoop，与话题会话轮共用同一实现）：≤max_tool_rounds 轮，
    // 超限时追加收尾注再请求一次；terminal/出站消息结束循环
    ToolLoopHooks hooks;
    hooks.maxRounds = max_tool_rounds;
    hooks.request = [this, &bundle](const std::vector<ChatMessage> &)
    { return this->dock.RequestChat(bundle.model, bundle.model_name, bundle.request); };
    hooks.permitted = [this, &scope](const Tool &tool)
    { return !tool.requiresAdmin() || scope.speaker == managerId; };
    // 开放名单恒与工具表同一份：模型点了这一场合没给它的工具（如群里点认识账本）按“未开放”拒绝
    hooks.offered = [&offeredToolNames](const std::string &name)
    {
        return std::find(offeredToolNames.begin(), offeredToolNames.end(), name) !=
               offeredToolNames.end();
    };
    hooks.onRoundLimit = [this, &bundle](std::vector<ChatMessage> &history)
    {
        // 到达轮次上限不丢弃证据：让模型基于已有结果收尾作答
        LOG_WARNING("工具调用轮次超过上限，基于已有证据收尾作答");
        // 收尾指令作为 user 消息追加在尾部，tools 表原样保留：
        // 清空 tools 会改动前缀最前端，使该请求的全量历史缓存作废
        ChatMessage wrapUpNote;
        wrapUpNote.role = "user";
        wrapUpNote.content =
            "[系统注] 工具调用轮次已达上限，不得再调用任何工具。"
            "必须基于对话中已有的工具证据直接回答用户最初的问题，"
            "证据不足时明确说明具体缺了什么，不要请用户重试。";
        history.push_back(std::move(wrapUpNote));
        return this->dock.RequestChat(bundle.model, bundle.model_name, bundle.request);
    };
    ToolContext toolContext;
    toolContext.user_id = scope.speaker;
    toolContext.user_message_id = userMessageId;
    toolContext.user_text = text;
    toolContext.shared_scope_id = scope.sharedScopeId;
    toolContext.conversation_id = scope.id;
    toolContext.recall_reach = scope.toolReach;
    toolContext.has_source_rows = rowsBelongToSpeaker;
    toolContext.borrowed_source_id = rowsBelongToSpeaker ? 0 : resultReply.source_id;
    toolContext.model_name = bundle.model_name;
    toolContext.user_images_by_id_only = scope.speakerImagesByIdOnly;
    toolContext.readable_cards = scope.readableCards;
    toolContext.whole_cards = scope.wholeCards;
    toolContext.card_notes = scope.cardNotes;
    toolContext.echo_whole_cards = scope.echoWholeCards;
    toolContext.reminder_place_of = scope.reminderPlaceOf;
    ToolLoopResult loop = runToolLoop(bundle.request.history, std::move(response), &this->tools,
                                      toolContext, hooks);
    resultReply.outbound_messages = std::move(loop.outbound_messages);
    resultReply.toolRecalled = loop.recalled;
    if (loop.stop == ToolLoopStop::Cancelled || loop.stop == ToolLoopStop::ToolCancelled)
        return resultReply;
    resultReply.lookups = std::move(loop.lookups);
    resultReply.toolsSawPersonal = loop.personal;
    if (loop.stop == ToolLoopStop::RoundLimit)
    {
        LOG_WARNING("收尾请求仍然要求调用工具，强制结束");
        return failedReply(std::move(resultReply), ReplyFailure::ToolRoundsExhausted);
    }
    response = std::move(loop.response);
    const std::vector<std::string> &contextAnnotations = loop.context_annotations;
    const bool terminalToolResult = loop.stop == ToolLoopStop::Terminal;
    const bool suppressTerminalTextReply = loop.suppress_text_reply;
    const std::string &terminalToolContent = loop.terminal_content;

    // 5. 错误处理
    if (response.code != 200 && !terminalToolResult)
    {
        LOG_ERROR("模型服务报错：" + service_failure::forLog(response.code, response.error_message));
        return failedReply(std::move(resultReply), ReplyFailure::ModelServiceError);
    }

    std::string LLM_content = terminalToolResult ? terminalToolContent : response.content;
    if (LLM_content.empty())
    {
        // HTTP 200 的返回里也可能带着错误对象（见 Port/LLMPort.h）
        LOG_WARNING("模型没给内容：" + service_failure::forLog(response.code, response.error_message));
        resultReply.status = ReplyStatus::NoContent;
        return resultReply;
    }

    // 结构核对（经历层 E1“后核”，计划 v2 生效时）：落库之前核对她这句，不合格重说一次。
    // 重说的请求是副本：她那句作为 assistant 消息，再追加一条说明哪里不合格的 user 消息，工具表
    // 不动（前缀缓存）；第二次要工具、失败或没有文字时按第一次的文字下结论。工具的终态结果不是她的话，不核对
    const bool checking = constraints != nullptr && !constraints->lengthTier.empty();
    // 最后用的那句话的结束原因：重说成功后以第二次的为准
    std::string finishReason = response.finish_reason;
    if (checking && !terminalToolResult)
    {
        const affect::SettledReply settled = affect::checkWithRetry(
            LLM_content, affect::lengthTierOr(constraints->lengthTier),
            [this, &bundle, &LLM_content, &finishReason](const std::string &note) -> std::optional<std::string>
            {
                LOG_INFO("结构核对：回复不合格，重说一次");
                ChatRequest retry = bundle.request;
                retry.history.push_back({"assistant", LLM_content});
                retry.history.push_back({"user", "[系统注] " + note});
                const ChatResponse again =
                    this->dock.RequestChat(bundle.model, bundle.model_name, retry);
                if (again.cancelled || again.code != 200 || !again.tool_calls.empty() ||
                    utils::trim(again.content).empty())
                    return std::nullopt;
                finishReason = again.finish_reason;
                return again.content;
            });
        resultReply.checkDeviation = settled.deviation;
        if (!settled.deviation.empty())
            LOG_INFO("结构核对偏差：" + settled.deviation);
        if (!settled.send)
            return resultReply; // 不发（Silent）：不落 assistant 消息
        LLM_content = settled.text;
    }

    // 5. 增量追加助手回复（内存 + SQLite 同步落盘），并入长期记忆提取队列
    if (scope.historyOf)
    {
        std::string persistedAssistantContent = LLM_content;
        for (const auto &annotation : contextAnnotations)
            persistedAssistantContent += "\n" + annotation;
        const int64_t assistantMessageId = this->userSession.appendMessage(
            *scope.historyOf, "assistant", persistedAssistantContent, scope.id);
        this->memoryService.enqueueTurn(scope.speaker, text, LLM_content, userMessageId, assistantMessageId,
                                        scope.id, rowsBelongToSpeaker);
    }

    // 6. 回答被截断或拦下：她的话保持原样，这件事另外带出去
    std::optional<ReplyNotice> notice;
    if (finishReason == "length")
    {
        LOG_WARNING("该模型的回答长度超出了管理员设定的最大限制...");
        notice = ReplyNotice::Truncated;
    }
    else if (finishReason == "content_filter")
    {
        LOG_WARNING("该模型的回答内容被AI morality filter拦截...");
        notice = ReplyNotice::ContentFiltered;
    }

    LOG_INFO("模型回复：" + scopeLabel(scope) + "，" + log_text::charCount(LLM_content));
    if (!suppressTerminalTextReply)
    {
        resultReply.status = ReplyStatus::Spoke;
        resultReply.text = LLM_content;
        // 只有空白等于没说话，不单独发一条提示
        if (!utils::trim(LLM_content).empty())
            resultReply.notice = notice;
    }
    return resultReply;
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
