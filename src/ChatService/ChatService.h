#ifndef CHATSERVICE_H
#define CHATSERVICE_H

#include "../ModelApiCaller/Dock.hpp"
#include "../ModelApiCaller/ModelEndpointOptions.h"
#include "../UserSession/UserSessionService.h"
#include "../ModelRegistry/ModelRegistry.h"
#include "../UserSession/ChatOptions.h"
#include "../Tool/ToolRegistry.h"
#include "../Port/OutboundMessage.h"
#include "../Port/ChatRequest.h"
#include "../Application/ContextDigest.h"
#include "../Application/CurrentImageRouting.h"
#include "../Application/ToolLoop.h"
#include "../utils/Live.h"
#include "../utils/WallClock.h"
#include "../Port/RecallTrace.h"
#include "ConversationScope.h"
#include <optional>
#include <string>
#include <vector>

class MemoryService;
namespace affect
{
struct SettledReply;
}
struct ReplyConstraints;

// 一次回复的结果（#25）。她的话和程序的状况分开给，调用方看状态，不用看文字猜
enum class ReplyStatus
{
    Spoke,     // 她说了话，在 ChatReply::text 里
    Silent,    // 没有文字要发，也没有出错：程序正在停止、工具发出的图片等就是答复、结构核对不让发
    Failed,    // 程序出错，种类在 ChatReply::failure 里
    NoContent, // 模型调用成功，但没给内容
};

enum class ReplyFailure
{
    ModelNotRegistered,  // 当前模型不在注册表里
    ToolRoundsExhausted, // 工具轮数用完，收尾那次仍要调用工具
    ModelServiceError,   // 模型服务报错（code != 200）；原因只进日志
};

// 她说了话，但还有一件事要让用户知道
enum class ReplyNotice
{
    Truncated,       // 回答到了长度上限，后面的没说完
    ContentFiltered, // 回答被模型服务的内容过滤拦下了一部分
};

struct ChatReply
{
    ReplyStatus status = ReplyStatus::Silent;
    std::string text;                    // 只放她的话：只有 Spoke 时非空
    std::optional<ReplyFailure> failure; // 只有 Failed 时有值；给用户看的句子见 ReplyStatusText.h
    std::optional<ReplyNotice> notice;   // 只有 Spoke 时可能有值；由调用方另发一条，不接在她的话后面
    std::vector<OutboundMessage> outbound_messages;
    int64_t user_message_id = 0; // 这句话在会话历史里的行号；没留历史时为 0
    int64_t source_id = 0;       // 这一轮记进长期记忆时的来源行号；没留历史时是借来的，交给 rememberTurn
    // 结构核对（经历层 E1，constraints->lengthTier 非空时）的偏差："reply_check:…"；空 = 无偏差。
    // 核对不发时 text 为空、这里写原因
    std::string checkDeviation;
    // 可追溯（S3d，ADR-039）：回复前自动召回放进请求的条目，与她在工具里查到的条目；调用方并进执行记录
    RecallTrace recalled;
    RecallTrace toolRecalled;
    std::vector<ToolUse> toolsUsed; // 这一轮用过的工具，取消、出错的那次也有；调用方并进执行记录
    // 这一轮查过什么、查到什么，要不要留给以后几轮由调用方定；程序停下来的那次没有
    std::vector<ToolLookup> lookups;
    bool toolsSawPersonal = false; // 有工具结果可能带着只该给说话人自己看的（ToolResult::personal）
};

// 除了对方这句话，这次回复还带什么；都不给 = 只有会话里的历史和这句话
struct ReplyExtras
{
    std::optional<ChatImageContent> currentImage;
    // 单轮情境注记（如“以前没有聊过”），追加在 system prompt 内——行为约束归 system 而非用户文本
    //（约束力更强）；仅影响注入的那一轮，供应商前缀缓存代价为该用户一次性 miss
    std::string situationNote;
    // 只进入本次模型请求的临时上下文（如群聊背景），追加在当前 user 消息尾部；不写会话历史/数据库，
    // 不参与记忆召回与提取
    std::string requestContext;
    // R1.c，affect.enforce=true 的 @ 路径。非空时分寸注记接在 situationNote 之后，工具表与工具循环的
    // 开放名单按 tool_policy 收窄为同一份。来自 v2 计划时（经历层 E1）：不追加服务契约；taskNote 接在
    // tailNote 之后尾插；模型回复在落库前经 affect::checkWithRetry 结构核对，不合格重说一次，结论与
    // 偏差见 ChatReply（不发时 status 为 Silent、text 为空）
    const ReplyConstraints *constraints = nullptr;
    // R2.2 连发注记等：经 appendContextNote 以 "[系统注]" 尾插到本轮最后一条 user 消息（请求副本，不落库）
    std::string tailNote;
    // 用途标签，由调用方起，只给用量统计分组用，不进请求体；第一次请求之后的各轮在它后面加“后续”。空 = 没标
    std::string usageLabel;
    // 现成的历史，对方这句已经写在里面：原样放进请求，一个字不改。只这一次用的（召回到的、附上的图片、
    // requestContext、tailNote 等）另起一条 user 消息放在它后面，没有就不起。要和 scope.historyOf 为空一起用
    std::optional<std::vector<ChatMessage>> readyHistory;
};

class ChatService
{
public:
    // chatConfig：活值（ADR-023），每次操作开头取一份快照，重载后下一次操作即用新值
    // clock：工具使用规则里的“今天”按它算；空 = 系统时钟
    ChatService(Dock &dock, UserSessionService &USS, const ModelRegistry &models,
                const ToolRegistry &tools, MemoryService &memoryService,
                const Live<ChatOptions> &chatConfig, uint64_t managerId, WallClock clock = {})
        : dock(dock), userSession(USS), models(models), tools(tools), memoryService(memoryService),
          chatConfig(chatConfig), managerId(managerId), clock(orSystemClock(std::move(clock))) {}
    // scope：这次回复的边界（谁在说话、历史与人格各取谁的），见 ConversationScope.h
    // 上下文对所有用户开放（2026-09-19）：每句原文都写入会话并进长期记忆队列。
    // 出错与没给内容时：用户那句已写进会话，但不写 assistant 消息、不进长期记忆队列
    // scope.historyOf 为空时两句都不写、不进长期记忆队列，请求里只有当前这一句（或 extras.readyHistory）
    ChatReply reply(const ConversationScope &scope, const std::string &text, ReplyExtras extras = {});
    // 把没留历史的一轮送去提取长期记忆。她说没说出口只有调用方知道，所以由调用方在确定之后调用；
    // spoken 是她说出口的话，sourceId 取 ChatReply::source_id。留了历史的一轮 reply 自己会送，不要再调
    void rememberTurn(const ConversationScope &scope, const std::string &text, const std::string &spoken,
                      int64_t sourceId);
    // 人格化单轮回应（T6）：与 reply() 相同的人格装配（用户人格 / soul 兜底 + 服务契约），
    // 但单轮、不带工具、不写会话不入长期记忆——戳一戳、欢迎、提醒转达等被动场景不值得进记忆。
    // 失败（含超过 kInCharacterTimeoutMs）返回空串，调用方决定降级，绝不把错误文案当回复发给用户
    // usageLabel、conversationId（下同）：用途标签与会话标识，同 reply() 的 usageLabel 与 scope.id
    static constexpr long kInCharacterTimeoutMs = 60000; // 到点还没写好，直发原文比继续等有用
    std::string replyInCharacter(uint64_t user_id, const std::string &prompt,
                                 const std::string &usageLabel = {},
                                 const std::string &conversationId = {});
    // 一次性调用（自定 system，低温度）：人格编译等后台任务用。
    // 不写历史、不入记忆队列、无工具；失败返回空串
    std::string buildOnce(const std::string &systemPrompt, const std::string &userPrompt,
                          const std::string &usageLabel = {},
                          const std::string &conversationId = {});
    // 指定杂务模型的一次性调用（话题判断/上下文压缩等后台苦力任务）：
    // worker 端点已配置则直连该端点，否则回退默认模型。失败（含超时）返回空串。
    // timeoutMs：本次 HTTP 超时（毫秒），0 = 适配器默认 300 秒；judge 用短超时快速失败
    std::string buildOnceWith(const ModelEndpointOptions &worker,
                              const std::string &systemPrompt, const std::string &userPrompt,
                              long timeoutMs = 0, const std::string &usageLabel = {},
                              const std::string &conversationId = {});
    // 按顺序换模型的一次性调用（ADR-037，回想用）：chain 依次试（见 ModelFailover.h），返回第一个
    // 成功的回复与它的模型名；都没成或取消时 text 为空、modelLabel 是最后试的那个。chain 为空时与
    // buildOnceWith 未配置端点相同，用默认对话模型。timeoutMs 是每个模型各自的超时。
    // purpose 是这次调用的用途：换模型时写进日志，同时作用途标签
    struct OnceAnswer
    {
        std::string text;
        std::string modelLabel;
    };
    OnceAnswer buildOnceInOrder(const EndpointChain &chain, const std::string &purpose,
                                const std::string &systemPrompt, const std::string &userPrompt,
                                long timeoutMs = 0, const std::string &conversationId = {});
    // 会话轮请求（群聊话题跟进）：人格 system（用户人格/soul 兜底 + 服务契约）
    // + systemNote 追加，history 与工具表由调用方给定，单次请求返回原始
    // ChatResponse（工具调用由调用方执行）。不落库、不入记忆、不写会话
    // serviceContract=false（经历层 E1，计划 v2 生效的会话轮）：人格之后不追加服务契约
    ChatResponse requestInCharacter(uint64_t personaSourceId, const std::string &systemNote,
                                    const std::vector<ChatMessage> &history,
                                    const std::vector<std::string> &toolSchemas,
                                    bool serviceContract = true,
                                    const std::string &usageLabel = {},
                                    const std::string &conversationId = {});
    // reply() 提供给模型的工具名（决策层情境卡的 available_tools）
    // 这次对话场合下开放的工具名（与 reply() 实际给模型的工具表同一口径）
    std::vector<std::string> toolNamesIn(ToolVenue venue) const { return tools.namesIn(venue); }
    // 这个场合下开放的工具自带的使用规则（Application/ToolGuidance）。Conversation 那份 reply() 自己会加
    std::string toolGuidance(GuidanceScene scene, ToolVenue venue) const;
    // 对方这一句带了图时当轮说的话，由图片工具那边给（Tool/ImageToolGuidance.h）。没给就什么都不说
    void setCurrentImageNotes(CurrentImageNotes notes) { this->imageNotes = std::move(notes); }
    // 私聊滚动摘要的杂务模型 seam（组合根用 makeWorkerSeam 适配，20 秒超时）。
    // 未注入时锚点前移照常发生，被移出的原文直接丢弃（2026-11-08 之前的行为）
    void setContextDigestWorker(DigestWorker worker) { this->digestWorker = std::move(worker); }

private:
    // reply() 的几段，前一段的产物交给后一段：记下问题 → 准备请求 → 请求并跑工具 → 核对 → 存下答复
    struct StoredQuestion;
    struct PreparedRequest;
    struct AskedModel;
    StoredQuestion storeQuestion(const ConversationScope &scope, const std::string &text) const;
    // 空 = 模型没注册
    std::optional<PreparedRequest> prepare(const ConversationScope &scope, const std::string &text,
                                           const StoredQuestion &question, ReplyExtras extras) const;
    AskedModel askWithTools(PreparedRequest prepared, const ToolContext &context) const;
    affect::SettledReply checkedWords(const ChatCallBundle &call, const std::string &lengthTier,
                                      const std::string &words, std::string &finishReason) const;
    void storeAnswer(const ConversationScope &scope, const std::string &text, const StoredQuestion &question,
                     const std::string &words, const std::vector<std::string> &annotations) const;

    // 准备请求时用的
    std::string currentDigest(const ConversationScope &scope, const ChatCallBundle &call) const;
    std::vector<std::string> offeredToolsFor(const ConversationScope &scope,
                                             const ReplyConstraints *constraints) const;
    void offerTools(ChatRequest &request, const std::vector<std::string> &names) const;
    void appendTurnNotes(ChatRequest &request, CurrentImageRoute imageRoute, const std::string &tailNote,
                         const ReplyConstraints *constraints) const;
    RecallTrace attachMemory(ChatRequest &request, const ConversationScope &scope, const std::string &text,
                             const StoredQuestion &question, bool historyIsReady) const;
    // 请求模型时用的
    static ToolContext toolContextFor(const ConversationScope &scope, const std::string &text,
                                      const StoredQuestion &question, const std::string &modelName);
    ChatResponse askFirst(ChatCallBundle &call, CurrentImageRoute imageRoute) const;

    Dock &dock;
    UserSessionService &userSession;
    const ModelRegistry &models;
    const ToolRegistry &tools;
    MemoryService &memoryService;
    const Live<ChatOptions> &chatConfig;
    uint64_t managerId;
    const WallClock clock;
    DigestWorker digestWorker;
    CurrentImageNotes imageNotes;

    static constexpr int max_tool_rounds = 5; // 防工具调用死循环
};

#endif // CHATSERVICE_H
