#ifndef MESSAGE_H
#define MESSAGE_H

#include "../Command/CommandRegistry.h"
#include "../UserSession/UserSessionService.h"
#include "../Port/Conversation.h"
#include "../Port/MessageSenderPort.h"
#include "../Port/InboundMessage.h"
#include "../Port/OutboundMessage.h"
#include "../Port/TypingPort.h"
#include "../ChatService/ChatService.h"
#include "../Asset/ImageAssetStore.h"
#include "ContinuousAtReply.h"
#include "MessageOptions.h"
#include "ReplyMaterial.h"
#include "../Affect/AffectOptions.h"
#include "../utils/Live.h"
#include "../utils/WallClock.h"
#include <cstdint>
#include <string>
#include <vector>

namespace affect
{
class DecisionPolicy;
class DecisionRecorder;
class DeployerFacts;
class KnowledgeLedger;
class TurnRecord;
struct ReplyCandidate;
struct SituationCard;
struct TurnOutcome;
}

// 消息类
class Message
{
public:
    // MessageSenderPort 由 main.cpp 装配并注入，Message 自身不负责生命周期
    // typingIndicator 可空：注入时私聊 LLM 路径触发"正在输入"（T5），测试可传 nullptr
    // perception 可空：注入时白名单群被 @ 的回复带上话题背景注记（T7），关闭时内部 no-op
    // groupContext 可空：注入时白名单群启用内容级上下文装配与收敛契约（T7b）
    // options / affectOptions 都是组合根的活值（ADR-023，只读）：
    // 群聊开关在每次过滤时取，affect（策略选择与 enforce）在每次决策时取一次；
    // decisionPolicy 是组合根的策略外壳，每条消息按快照 resolve 一次。
    // deployerFacts 可空（= 不加事实卡，经历层 E0）：非空且当条消息的 affect.enabled 为真时，群 @
    // 回复的部署者事实段接在群聊收敛契约之后（进 system），现场事实并入本轮尾注；私聊不加。
    // knowledgeLedger 可空（= 不取用，经历层取用 ADR-029）：非空且当条消息的 affect.enabled 为真时，
    // 从账本取认识，并入表达请求的尾注；群 @ 回复另给 judge 一份，私聊没有 judge。
    // 语音不在这里决定（2026-11-16）：她要用语音时调用 send_voice 工具，语音作为工具出站消息送达
    // clock：现场的日期与时刻、情境卡的钟点都按它算；空 = 系统时钟
    // splitConversations：群里被 @ 时用群自己的边界，不带提问者的私聊（ADR-050，见 ConversationSplit.h）。
    // 打开时要配 setConversationIdOf 与 setConversationKindOf，否则每条记忆都算来源不明
    explicit Message(UserSessionService &userSession, ChatService &chatService,
                     MessageSenderPort &sender, ImageAssetStore &imageAssetStore,
                     CommandRegistry &registry, const Live<MessageOptions> &options,
                     const Live<AffectOptions> &affectOptions,
                     TypingPort *typingIndicator = nullptr,
                     class PerceptionChannel *perception = nullptr,
                     class GroupContextService *groupContext = nullptr,
                     affect::DecisionRecorder *decisionRecorder = nullptr,
                     ImageAssetStore *sharedAssets = nullptr,
                     affect::DecisionPolicy *decisionPolicy = nullptr,
                     const affect::DeployerFacts *deployerFacts = nullptr,
                     affect::KnowledgeLedger *knowledgeLedger = nullptr,
                     WallClock clock = {}, bool splitConversations = false);

	/**
	 * @brief 消息过滤：群聊触发门槛与私聊放行
	 *
	 * 群消息必须显式 @ bot 才处理（成本与防骚扰的闸门）；
	 * 判断基于解码器解析的 mentioned_ids 结构化字段（v2.4.1 起替代
	 * 旧版 raw_message 的 CQ:at 字符串匹配，顺带消除"正文含 bot
	 * QQ 号数字即误触发"的缺陷）；私聊直接放行
	 *
	 * @param data 入站消息
	 *
	 */
	bool messageFilter(const InboundMessage &data);

	// 处理一条入站消息：分类 → 命令 / 普通对话，结果直接经由 sender 发出
	// burstNote（R2.2 私聊连发）：同一连发里这条之后还有哪些消息的事实性注记
	// （burstFollowUpNote 产出），只进本轮请求尾部；空 = 与此前逐字相同。
	// 每条消息仍各自一次回复（N 进 N 出），不改回复条数、分段与语音路径。
	// 群消息只在通过 messageFilter 之后才交进来。不抛异常：处理中出错而什么都没发出去时，回一句固定的出错提示
	void handleMessage(const InboundMessage &current_data, const std::string &burstNote = {});

	// 人物卡（ADR-032）：可空 = 不带。私聊里对方的卡片进 system（稳定文本）；群聊 @ 回复里在场的人
	// 各一行并入本轮尾注。cards 由组合根持有、须比本对象活得久；启动线程前设置一次
	void setPersonCards(class PersonCards *cards) { this->personCards = cards; }
	void setGroupCards(class GroupCards *cards) { this->groupCards = cards; }
	// 群聊的连续上下文（ADR-056），和 EngagementService 用同一个对象；可空 = 被 @ 时照旧单独拼一份。
	// bot 是名字会随配置更新的那份，worker 把太长的旧消息并成摘要。同样启动线程前设置一次
	void setContinuity(class GroupContinuity *continuity, const Live<BotIdentity> &bot, DigestWorker worker)
	{
		this->continuity = continuity;
		this->continuityBot = &bot;
		this->continuityWorker = std::move(worker);
	}
	// 会话标识的写法（Port/Conversation.h）：给用量统计标明每次回复属于哪个会话。同样启动线程前设置一次
	void setConversationIdOf(ConversationIdOf conversationIdOf) { this->conversationIdOf = std::move(conversationIdOf); }

	// 反方向：从会话标识看出是群还是私聊，召回按它分。同样启动线程前设置一次
	void setConversationKindOf(ConversationKindOf conversationKindOf) { this->conversationKindOf = std::move(conversationKindOf); }

	// 这条消息会不会被当作 #命令 处理（只匹配不执行）。组合根据此把命令消息排除在
	// 群内容缓冲与话题会话之外——命令往来是协议层对话，不是群聊内容（2026-10-28 修复：
	// 群里 "@她 #坏" 曾被会话当成点名而多回一句）
	bool isCommand(const InboundMessage &data) const;

	// 错误消息分发：直接构造 TextMessage 发回去（替代 main.cpp 旧的 isErrorTransfer 分支）。
	// withReplyContext=false：同一轮前面已经发过别的，不再重复引用+@
	void sendError(const InboundMessage &current_data, const std::string &text,
				   bool withReplyContext = true);

	~Message();

private:
	// 消息意图分类
	enum class Intent
	{
		Chat,
		SystemEvent
	};
	Intent classify(const InboundMessage &data);

	// 一轮走到哪了，中途出异常时据此善后
	struct TurnProgress;
	// 命令或对话，出错就抛。一条直线：命令 → 收拢资料 → 定计划 → 回复 → 记录 → 投递
	void respond(const InboundMessage &data, const std::string &burstNote, TurnProgress &progress);

	// respond 各段之间交接的东西，定义在 Message.cpp
	struct Turn;
	struct Background;
	struct Continued;
	struct Gathered;
	struct Plan;
	struct Answered;
	bool answeredAsCommand(const InboundMessage &data);
	Turn startTurn(const InboundMessage &data, const std::string &burstNote);
	Gathered gather(const Turn &turn) const;
	Gathered gatherInPrivate(const Turn &turn) const;
	Gathered gatherInGroup(const Turn &turn) const;
	// 私聊这一轮带上她的哪些认识
	affect::KnowledgeCard knowledgeInPrivate(const Turn &turn) const;
	// 对方最近在私聊里自己打的字，含眼前这句；我们写的说明和附件标签都去掉
	std::vector<std::string> wordsTypedLately(const InboundMessage &data) const;
	Background groupBackground(const Turn &turn) const;
	Plan planFor(const Turn &turn, const ReplyMaterial &material, affect::TurnRecord &record) const;
	static ReplyExtras extrasFor(Turn &turn, Gathered &gathered, const Plan &plan);
	static Answered readAnswer(const ChatReply &reply, bool inGroup);
	static affect::TurnOutcome outcomeOf(const ChatReply &reply, const Answered &answered, const RecallTrace &given);
	std::string receiptKey(const std::string &executionId, bool inGroup) const;
	void deliver(const Turn &turn, const ConversationScope &scope, const ChatReply &reply, const Answered &answered,
				 const std::string &key, TurnProgress &progress);
	void noteSpoken(const Turn &turn, const ConversationScope &scope, const ChatReply &reply, const Answered &answered);
	// 判定器看到的三样
	affect::SituationCard situationCard(const Turn &turn, const ReplyMaterial &material) const;
	static std::string judgeMaterial(const Turn &turn, const ReplyMaterial &material);
	static std::vector<affect::ReplyCandidate> candidatesIn(const Turn &turn);

	// 这次回复的边界：历史、人格、召回各取谁的，看得到谁的卡片，只在这里定（ADR-048、ADR-050）。
	// present 是这一轮在场的人，含说话人；私聊为空
	ConversationScope scopeFor(const InboundMessage &data, const std::vector<std::uint64_t> &present) const;
	// 这句私聊是不是对方和她说的第一句话。要在这句话写进会话之前问
	bool isFirstTalk(const InboundMessage &data) const;
	// 说话人和她私聊过时的一句事实（最近一次是哪天），没有就是空串
	std::string privateChatFact(const InboundMessage &data) const;

	// 被 @ 的这一轮接在连续上下文后面，还是照旧单独拼一份
	bool usesContinuity(const InboundMessage &data, const AffectOptions &affect) const;
	ContinuousAtReply continuousAtReply(const AffectOptions &affect) const;
	// 照旧单独拼一份：群背景、现场事实、群卡、在场的人、她的认识都写在这一次的请求里，用完就丢。
	// requestContext 与 speakers 是挑出来的群背景和里面的群友
	ReplyMaterial separateMaterial(const InboundMessage &data, const AffectOptions &affect,
								   const std::string &sceneNote, const std::string &burstNote,
								   std::string requestContext, std::vector<std::uint64_t> speakers) const;

	// 把 OutboundMessage 按 message_type 路由到 send_private / send_group。
	// withReplyContext=false 时不带引用+@（同一轮的第一条出站之后）。
	// correlationId 非空时该投递要回执（R0.2）。observeOutbound=false 时不把这条出站记为
	// 她的群聊发言（命令确认、系统错误提示都不是对话内容）
	void dispatch(const InboundMessage &data, const OutboundMessage &msg,
				  bool withReplyContext = true, const std::string &correlationId = {},
				  bool observeOutbound = true);

	// 文本超长自动分段发送（utf-8 安全切分）；群聊只有第一段带引用+@。
	// 关联键每段都带：首段用裸 correlationId（驱动执行记录状态），后续段用
	// "correlationId#序号"，回执到达后 message_id 都聚合到同一条执行记录——
	// 引用任意一段打反馈都能精确命中。发出第一段起 progress 就算有交代了
	void dispatchText(const InboundMessage &data, const std::string &text, TurnProgress &progress,
					  bool withReplyContext = true, const std::string &correlationId = {});
	// 在下面添加新的函数用于拓展其他内容...

private:
	UserSessionService &userSession;
	ChatService &chatService;
	MessageSenderPort &sender;
	ImageAssetStore &imageAssetStore;
	CommandRegistry &registry;
    const Live<MessageOptions> &options;
    TypingPort *typingIndicator = nullptr; // 可空：未注入则无输入状态提示
    class PerceptionChannel *perception = nullptr;    // 可空：未注入则无话题注记
    class GroupContextService *groupContext = nullptr; // 可空：未注入则无内容级群上下文
    affect::DecisionRecorder *decisionRecorder = nullptr; // 可空：M1 影子决策记录
    // 可空（= 基线）：R1 决策层。群聊 @ 且非基线策略时，影子期在投递之后跑 judge 并记录计划
    affect::DecisionPolicy *decisionPolicy = nullptr;
    const Live<AffectOptions> &affectOptions; // enforce：false = 影子期，计划只进记录
    const affect::DeployerFacts *deployerFacts = nullptr; // 可空：事实卡（经历层 E0）
    affect::KnowledgeLedger *knowledgeLedger = nullptr;    // 可空：取用（ADR-029）
    class PersonCards *personCards = nullptr;              // 可空：人物卡（ADR-032）
    class GroupCards *groupCards = nullptr;                // 可空：群卡（ADR-036）
    class GroupContinuity *continuity = nullptr;           // 可空：群聊的连续上下文（ADR-056）
    const Live<BotIdentity> *continuityBot = nullptr;
    DigestWorker continuityWorker;
    ConversationIdOf conversationIdOf = noConversationId;
    ConversationKindOf conversationKindOf = noConversationKind;
    // 可空：群资产库（ADR-019）。群聊的当前图片进这里（24h），不进发送者个人库；
    // 工具经 ToolContext.shared_scope_id 先查它
    ImageAssetStore *sharedAssets = nullptr;
    const WallClock clock;
    const bool splitConversations;
};

#endif // MESSAGE_H
