#include "../submodules/CloudMusicID/CloudMusicID.h"
#include "../utils/Utils.hpp"
#include "../utils/TextSplit.h"
#include "../utils/UniqueId.h"
#include "../Asset/ImageAssetStore.h"
#include "../Asset/ImagePlaceholder.h"
#include "../Application/ReplyContextRouting.h"
#include "../Application/TypingIndicator.h"
#include "../Perception/PerceptionChannel.h"
#include "../Perception/GroupContextService.h"
#include "../Affect/BaselinePolicy.h"
#include "../Affect/DecisionRecord.h"
#include "../Affect/DecisionRecorder.h"
#include "../Affect/FactsCard.h"
#include "../Affect/KnowledgeRecall.h"
#include "../Affect/PlanTask.h"
#include "../Perception/GroupLineFormat.h"
#include "../Port/UsageLabels.h"
#include "../Application/AtReplySituation.h"
#include "../Application/ReplyConstraints.h"
#include "../Application/ShadowDecision.h"
#include "../ChatService/ReplyStatusText.h"
#include "../utils/LocalDate.h"
#include "../Log/LogText.h"
#include "../utils/StepGuard.h"
#include "Message.h"
#include "ConversationReach.h"
#include "../Memory/GroupCard.h"
#include "../Memory/PersonCard.h"
#include "../Application/InboundDescription.h"
#include "../Port/RecallTrace.h"
#include "../Port/ToolNames.h"
#include <algorithm>
#include <thread>
#include <chrono>

namespace
{
std::string messageIdOf(const InboundMessage &message)
{
	return !message.message_id_raw.empty() ? message.message_id_raw : std::to_string(message.message_id);
}

// 日志里认出是哪条消息：哪个会话、谁发的、消息编号
std::string messageLabel(const InboundMessage &message)
{
	const std::string place = message.message_type == "group" ? "群 " + std::to_string(message.group_id) : "私聊";
	return place + "，用户 " + std::to_string(message.user_id) + "，消息 " + messageIdOf(message);
}

// 她这一轮说出口的话：有文字就是文字，用语音说的取原话，发了图只留一个标签
std::string spokenWords(const ChatReply &reply, bool textWillSend)
{
	if (textWillSend)
		return utils::trim(reply.text);
	std::string words;
	for (const OutboundMessage &outbound : reply.outbound_messages)
	{
		std::string part;
		if (const auto *text = std::get_if<TextMessage>(&outbound))
			part = text->content;
		else if (const auto *voice = std::get_if<VoiceMessage>(&outbound))
			part = voice->transcript;
		else if (std::holds_alternative<ImageMessage>(outbound))
			part = "[图片]";
		if (!part.empty())
			words += (words.empty() ? "" : "\n") + part;
	}
	return words;
}

// 那一刻离现在几天，按本地日历日算
std::string dayText(std::time_t then, std::time_t now)
{
	constexpr std::time_t kSecondsPerDay = 86400;
	// 加半天再除：夏令时那两天的零点相隔不是整 24 小时
	const std::time_t days = (localDayStart(now) - localDayStart(then) + kSecondsPerDay / 2) / kSecondsPerDay;
	if (days <= 0)
		return "今天";
	return days == 1 ? "昨天" : std::to_string(days) + " 天前";
}

const char *const kOwnConversationCommandInGroup = "这条命令动的是你和我的私聊，在群里不执行。私聊我再发一次就行。";
} // namespace

Message::Message(UserSessionService &userSession, ChatService &chatService,
                 MessageSenderPort &sender, ImageAssetStore &imageAssetStore,
                 CommandRegistry &registry, const Live<MessageOptions> &options,
                 const Live<AffectOptions> &affectOptions,
                 TypingIndicator *typingIndicator, PerceptionChannel *perception,
                 GroupContextService *groupContext,
                 affect::DecisionRecorder *decisionRecorder,
                 ImageAssetStore *sharedAssets,
                 affect::DecisionPolicy *decisionPolicy,
                 const affect::DeployerFacts *deployerFacts,
                 affect::KnowledgeLedger *knowledgeLedger, WallClock clock,
                 bool splitConversations)
    : userSession(userSession), chatService(chatService), sender(sender),
      imageAssetStore(imageAssetStore), registry(registry),
      options(options),
      typingIndicator(typingIndicator), perception(perception),
      groupContext(groupContext), decisionRecorder(decisionRecorder),
      decisionPolicy(decisionPolicy), affectOptions(affectOptions), deployerFacts(deployerFacts),
      knowledgeLedger(knowledgeLedger), sharedAssets(sharedAssets), clock(orSystemClock(std::move(clock))),
      splitConversations(splitConversations)
{
}

Message::Intent Message::classify(const InboundMessage &data)
{
	if (data.post_type != "message") // 明确为心跳包
	{
		return Intent::SystemEvent;
	}
	return Intent::Chat; // 正常聊天
}

bool Message::isCommand(const InboundMessage &data) const
{
	return data.post_type == "message" && this->registry.matches(data.plain_text);
}

ConversationScope Message::scopeFor(const InboundMessage &data, const std::vector<std::uint64_t> &present) const
{
	const bool isGroup = data.message_type == "group";
	ConversationScope scope;
	scope.id = isGroup ? conversationIdOf(ConversationKind::Multi, data.group_id)
					   : conversationIdOf(ConversationKind::Direct, data.user_id);
	scope.speaker = data.user_id;
	scope.historyOf = data.user_id;
	scope.personaOf = data.user_id;
	// 共享作用域（ADR-019）：群聊传群号，图片类工具据此先查群资产库
	scope.sharedScopeId = isGroup ? data.group_id : 0;
	// 两份召回范围默认不限：全部可见、不加称呼
	if (!splitConversations)
		return scope;

	// 卡片（ADR-052）：本人的事不受限；别人的，部署者来问来改也只到别人能知道的为止
	scope.wholeCards = {data.user_id};
	scope.cardNotes = cardNotesForOthers(conversationKindOf, scope.id);
	scope.echoWholeCards = !isGroup; // 群里别人也在听，本人私下的事不念出来
	if (!isGroup)
		return scope;

	// 群自己的边界（ADR-050）：背景是群缓冲，提问者的个人会话不读也不写。人格与她在群里主动开口时
	// 同一份（管理员那份），没配管理员时是 0，即默认的
	scope.historyOf.reset();
	scope.personaOf = options.get()->bot.managerId;
	scope.speakerImagesByIdOnly = true;
	scope.automaticReach = automaticReachInGroup(conversationKindOf, scope.id);
	scope.toolReach = toolReachInGroup(conversationKindOf, scope.id);
	scope.readableCards = present;
	scope.reminderPlaceOf = reminderPlacesInGroup(conversationKindOf, scope.id);
	return scope;
}

bool Message::isFirstTalk(const InboundMessage &data) const
{
	if (data.message_type == "group")
		return false;
	// #重置上下文 会删掉历史行，部署者不能因此变成没聊过的人
	const std::uint64_t managerId = options.get()->bot.managerId;
	const bool fromManager = managerId != 0 && data.user_id == managerId;
	if (fromManager || userSession.hasTalkedBefore(data.user_id))
		return false;
	// 会话拆分打开后，群里的来往不写进 TA 的会话，要另找依据：TA 在群里 @ 她时建过卡
	if (!splitConversations || personCards == nullptr)
		return true;
	// 卡没读成就不知道，当聊过：对熟人说“初次见面”比少一句招呼更糟
	const std::optional<PersonCard> card = personCards->read(data.user_id);
	return card && card->firstSeen.empty();
}

std::string Message::privateChatFact(const InboundMessage &data) const
{
	const std::optional<std::time_t> last =
		userSession.lastMessageTime(data.user_id, conversationIdOf(ConversationKind::Direct, data.user_id));
	if (!last)
		return {};
	std::string name = !data.card.empty() ? data.card : data.nickname;
	if (name.empty())
		name = "对方";
	return "你和 " + name + " 私聊过，最近一次是" + dayText(*last, clock()) + "。";
}

bool Message::usesContinuity(const InboundMessage &data, const AffectOptions &affect) const
{
	// 计划生效时提问与工具表逐轮变，接不成一条；主动接话也是同一个判断
	return continuity != nullptr && splitConversations && data.message_type == "group" && !affect.enforce &&
		   groupContext != nullptr && groupContext->observingGroup(data.group_id);
}

ContinuousAtReply Message::continuousAtReply(const AffectOptions &affect) const
{
	ContinuousAtReply::Sources sources;
	sources.continuity = continuity;
	sources.groupContext = groupContext;
	sources.bot = continuityBot;
	sources.personCards = personCards;
	sources.groupCards = groupCards;
	sources.knowledgeLedger = affect.enabled ? knowledgeLedger : nullptr;
	sources.digestWorker = continuityWorker;
	sources.conversationIdOf = conversationIdOf;
	sources.clock = clock;
	return ContinuousAtReply(std::move(sources));
}

ReplyMaterial Message::separateMaterial(const InboundMessage &data, const AffectOptions &affect,
										const std::string &sceneNote, const std::string &burstNote,
										std::string requestContext, std::vector<std::uint64_t> speakers) const
{
	ReplyMaterial material;
	material.background = requestContext;
	material.requestContext = std::move(requestContext);
	// 取用（经历层，ADR-029）：同样只在群聊、affect 开着且接了账本时有。现场的人 = 群背景里入选的
	// 群友 + 触发句的发送者（@ 路径唯一的回复候选）。表达请求的认识段并入尾注、接在现场事实之后
	// （本轮 user 侧，绝不进 system）；judge 的那一份经 card 放在它 prompt 的尾部
	// 说话方式（ADR-044）按现场里群友说的话带：这条路径的群背景由 assemble 选出、可能被压成摘要，拿不到
	// 与它一致的群友原文，所以不给（peerTexts 为空 = 不带说话方式），请求与没有说话方式时相同
	material.presentPeople = std::move(speakers);
	if (data.user_id != 0)
		material.presentPeople.push_back(data.user_id);
	material.knowledge = affect::knowledgeCardFor(affect.enabled, this->knowledgeLedger,
		{data.group_id, material.presentPeople},
		// 对照组的日子只带教导（评测期，ADR-042）
		affect::holdoutDay(data.group_id, localDateIsoOf(this->clock())));

	std::string &tailNote = material.tailNote;
	const auto append = [&tailNote](const std::string &section)
	{
		if (!section.empty())
			tailNote += (tailNote.empty() ? "" : "\n") + section;
	};
	append(burstNote);
	append(sceneNote);
	// 人物卡（ADR-032）：@ 她的人当场建卡；在场的人（触发句发送者 + 群背景里入选的群友）各一行，
	// 接在现场事实之后、她的认识之前（本轮 user 侧，绝不进 system）；判定器看同一份
	// 群卡（ADR-036）：关于这个群的事实，排在在场的人之前（本轮 user 侧，绝不进 system）；判定器看同一份
	if (this->groupCards != nullptr && this->groupCards->enabled())
	{
		material.groupCardLines = GroupCards::render(this->groupCards->load(data.group_id));
		const std::string section = this->groupCards->section(data.group_id);
		append(section);
		if (!section.empty())
			material.given.groupCards.push_back(data.group_id);
	}
	if (this->personCards != nullptr && this->personCards->enabled())
	{
		this->personCards->ensure(data.user_id, this->clock());
		std::vector<PersonPresent> people;
		people.push_back({data.user_id, !data.card.empty() ? data.card : data.nickname});
		if (this->groupContext != nullptr)
			for (const auto &[id, nickname] :
				 this->groupContext->nicknamesOf(data.group_id, material.presentPeople))
				people.push_back({id, nickname});
		material.peopleLines = this->personCards->groupLines(people, &material.given.personCards,
			scopeFor(data, {}).cardNotes);
		append(PersonCards::groupSection(material.peopleLines));
	}
	// 她看不到私聊的内容，但知道有没有私聊过：要不要去翻由她自己想（ADR-050）
	if (splitConversations)
		append(privateChatFact(data));
	append(material.knowledge.replySection);
	if (!material.knowledge.replySection.empty())
		material.given.knowledge = material.knowledge.replyIds;
	return material;
}

void Message::handleMessage(const InboundMessage &current_data, const std::string &burstNote)
{
	// 系统事件（心跳/通知/请求）：静默忽略
	if (classify(current_data) == Intent::SystemEvent)
		return;

	// 每条消息一份，不限频：哪条消息出了错都要留下记录
	StepGuard guard("处理消息");
	TurnProgress progress;
	const bool finished = guard.run("回应（" + messageLabel(current_data) + "）",
		[&] { respond(current_data, burstNote, progress); });
	if (finished || progress.settled)
		return;

	// 执行记录先落行、后投递，行已经在的话停在 queued，会被当成她说过这句：改记成没送到
	if (this->decisionRecorder != nullptr && !progress.executionId.empty())
		guard.run("改记执行记录", [&]
			{ this->decisionRecorder->onReceipt({progress.executionId, "failed", {}, 0, "投递前出异常"}); });
	guard.run("回出错提示", [&] { sendError(current_data, failureText(ReplyFailure::ModelServiceError)); });
}

void Message::respond(const InboundMessage &current_data, const std::string &burstNote, TurnProgress &progress)
{
	// 先走命令匹配
	if (splitConversations && current_data.message_type == "group" &&
		this->registry.changesOwnConversation(current_data.plain_text))
	{
		dispatch(current_data, TextMessage{kOwnConversationCommandInGroup}, true, {}, false);
		return;
	}
	CommandContext ctx{current_data.user_id, current_data.group_id, current_data.message_type, current_data};
	// 命令匹配用 plain_text：群聊 raw_message 带 [CQ:at,...] 前缀，精确匹配永远失败
	auto rs = this->registry.execute(current_data.plain_text, ctx);
	if (rs.has_value())
	{
		LOG_DEBUG("识别到命令");
		// 命令确认不是她的群聊发言：不进群内容缓冲、不算会话活动
		dispatch(current_data, rs->payload, true, {}, false);
		return;
	}

	// 未命中命令 → LLM 对话 / 图像识别
	const std::string triggerMessageId = messageIdOf(current_data);
	std::string imagePlaceholder; // 没有图、或图没取到时为空
	std::string inboundAssetId;
	std::optional<ChatImageContent> currentImage;
	const bool isGroup = current_data.message_type == "group";
	LOG_INFO("入站消息：" + messageLabel(current_data) + "，" +
			 log_text::charCount(current_data.plain_text));
	if (!current_data.message_data_url.empty())
	{
		std::optional<ImageAsset> asset;
		if (isGroup && this->sharedAssets != nullptr)
		{
			// 群聊（ADR-019）：图片进群资产库（24h，群内任何人可引用），不进发送者
			// 个人库。观察路径通常已先入库，按消息 ID 复用，避免重复下载
			asset = this->sharedAssets->findBySourceMessage(current_data.group_id,
				current_data.message_id);
			if (!asset)
				asset = this->sharedAssets->importFromUrl(current_data.group_id,
					current_data.message_data_url, current_data.message_id);
		}
		else
		{
			asset = this->imageAssetStore.importFromUrl(current_data.user_id,
				current_data.message_data_url, 0);
			if (asset)
				inboundAssetId = asset->asset_id; // 仅个人库资产挂到会话消息上
		}
		if (asset)
		{
			imagePlaceholder = formatImagePlaceholder(asset->asset_id, "inbound");
			const std::string base64 = this->imageAssetStore.readBase64(*asset);
			currentImage = ChatImageContent{
				asset->asset_id,
				asset->mime_type.empty() ? "image/jpeg" : asset->mime_type,
				base64};
		}
	}

	// 空 user 消息会让模型答非所问（"没有收到你的消息内容"之类），图片没取到也不能当成没发：
	// 整条消息如实写成一句，与群缓冲同一份规则
	const std::string conversationText = describeForReply(current_data, imagePlaceholder);

	// 群上下文注入（T7b）：内容层优先——按触发句相关性选择的原文块/摘要
	// （并行话题、他人反驳由此天然入选）；空选时退回关键词热点注记（T7）。
	// 数据注记只进请求副本（requestContext），不写会话历史、
	// 不参与记忆召回/提取；管理员前缀缓存仍保持逐字稳定
	std::string requestContext;
	// 取用的“现场的人”（ADR-029）：群背景里入选的群友；触发句的发送者另加
	std::vector<std::uint64_t> speakers;
	// 每条消息取一次 affect 快照（配置实时生效）：用哪种策略、影子与生效的判定、群里怎么拼都出自它
	const Live<AffectOptions>::Snapshot affectNow = this->affectOptions.get();
	const bool continuous = usesContinuity(current_data, *affectNow);
	if (current_data.message_type == "group")
	{
		// @ 硬激活（意志层 v2）：回答走下方既有回复路径；话题会话的
		// 开启/合并由 EngagementService 决定
		if (this->groupContext != nullptr)
			this->groupContext->onAtActivated(current_data.group_id, current_data.plain_text,
				triggerMessageId);

		if (continuous)
		{
			// 背景接在连续上下文后面，和资料一起读（见下）
		}
		else if (splitConversations)
		{
			// 没有个人历史兜着，背景要更全：没有检索词时也带最近几条，不退回一行热词
			if (this->groupContext != nullptr)
				requestContext = this->groupContext->assembleAround(current_data.group_id,
					{triggerMessageId, current_data.plain_text}, &speakers);
		}
		else
		{
			if (this->groupContext != nullptr)
				requestContext = this->groupContext->assemble(current_data.group_id,
					current_data.plain_text, &speakers);
			if (requestContext.empty() && this->perception != nullptr)
				requestContext = this->perception->topicNoteFor(current_data.group_id);
		}
	}

	// 上下文对所有用户开放（2026-09-19 缺陷修正）：每句都写入会话并进长期记忆，
	// 不再按管理员身份区分单轮/上下文

	// 只说事实，怎么开口由她自己定
	std::string situationNote;
	if (isFirstTalk(current_data))
		situationNote = "\n\n[系统注] 你和对方以前没有聊过，这是第一次。";
	// 人物卡（ADR-032）：私聊里对方的卡片——QQ 号、昵称、是不是部署者由程序给出，其余是她自己记下的。
	// 稳定文本，进 system（卡片改了才变一次）；长期记忆关着或没接线时不加，请求逐字不变
	// 可追溯（S3d，ADR-039）：回复前放进请求的条目；回复后并上自动召回与工具召回，写进执行记录
	RecallTrace recallBefore;
	if (current_data.message_type != "group" && this->personCards != nullptr)
	{
		const std::string privateCard = this->personCards->privateSection(current_data.user_id,
			current_data.nickname, this->clock());
		if (!privateCard.empty())
			recallBefore.personCards.push_back(current_data.user_id);
		situationNote += privateCard;
	}
	// 群聊收敛契约（T7b）：行为约束归 system（D13 分工）；静态常量保证
	// 管理员群聊请求的 system 前缀逐字稳定，不影响供应商缓存命中
	if (current_data.message_type == "group")
		situationNote += GroupContextService::groupConversationContract();

	// M1 影子记录：@/私聊回复路径与主动接话共用同一决策合同；
	// recorder 关闭时完全 no-op，不改变下面的实际请求。
	// R1 影子期（群聊 @ + 非基线策略 + enforce=false）：决策改在投递之后由策略产出，
	// 这里不写基线决策；请求、回复与投递与基线逐字相同（Application/ShadowDecision.h）
	std::string decisionId;
	// 记录开关问记录器（读 affect.enabled 活值，关着时不打开决策库）
	const bool recording = this->decisionRecorder != nullptr && this->decisionRecorder->enabled();
	affect::DecisionPolicy *const activePolicy = this->decisionPolicy != nullptr
		? &this->decisionPolicy->resolve(*affectNow) : nullptr;
	const bool policyDecides = recording && isGroup &&
		!affect::isBaselinePolicy(activePolicy);
	const bool enforcePlan = affectNow->enforce;
	const bool shadowPolicy = policyDecides && !enforcePlan;
	const bool enforcedPolicy = policyDecides && enforcePlan;
	// 事实卡（经历层 E0，ADR-026）：只在群聊、affect 开着且接了部署者事实时有。部署者事实段是
	// 稳定文本，接在群聊收敛契约之后进 system；现场事实每分钟都变，并入本轮尾注（请求副本）。
	// judge 的材料不带现场事实（它自己加“此刻”）
	const affect::FactsCard facts = isGroup
		? affect::factsCardFor(affectNow->enabled, this->deployerFacts, this->clock())
		: affect::FactsCard{};
	situationNote += facts.systemSection;
	if (continuous)
	{
		const std::vector<std::string> toolNames = this->chatService.toolNamesIn(ToolVenue::Group);
		situationNote += ContinuousAtReply::systemNote(
			std::find(toolNames.begin(), toolNames.end(), KleinRecallConversationToolName) != toolNames.end());
	}
	// 群里被 @ 时带的背景与资料；私聊只有连发注记
	std::optional<ContinuousTurn> continuousTurn;
	AtQuestion question;
	if (continuous)
	{
		question = {current_data.group_id, current_data.user_id,
			!current_data.card.empty() ? current_data.card : current_data.nickname, triggerMessageId,
			current_data.plain_text, conversationText, !imagePlaceholder.empty(), burstNote};
		if (this->personCards != nullptr && this->personCards->enabled())
			this->personCards->ensure(current_data.user_id, this->clock());
		continuousTurn = continuousAtReply(*affectNow).begin(question,
			scopeFor(current_data, {}).cardNotes, facts.sceneNote);
	}
	ReplyMaterial material;
	if (continuousTurn)
		material = std::move(continuousTurn->material);
	else if (isGroup)
		material = separateMaterial(current_data, *affectNow, facts.sceneNote, burstNote,
			std::move(requestContext), std::move(speakers));
	else
		material.tailNote = burstNote;
	recallBefore.merge(material.given);
	const ConversationScope scope = scopeFor(current_data, material.presentPeople);
	// judge 只看内存材料：群背景 + 触发句；card 只含派生字段
	const auto atCard = [&]()
	{
		affect::SituationCard card = atReplySituation(
			current_data,
			this->perception != nullptr ? this->perception->topicNoteFor(current_data.group_id)
										: std::string(),
			this->chatService.toolNamesIn(ToolVenue::Group), localTimeOf(this->clock()).tm_hour);
		card.knowledgeSection = material.knowledge.judgeSection;
		card.knowledgeIds = material.knowledge.judgeIds;
		card.peopleSection = material.peopleLines;
		card.groupCardSection = material.groupCardLines;
		return card;
	};
	const std::string judgeMaterial = policyDecides
		? material.background + "\n触发句：" + conversationText
		: std::string();
	// 计划 v2 的可回应消息（经历层 E1）：@ 路径只有触发句这一条（只在内存里交给 judge 与任务句）
	std::vector<affect::ReplyCandidate> atCandidates;
	if (policyDecides && !utils::trim(current_data.plain_text).empty())
		atCandidates.push_back({triggerMessageId,
			!current_data.card.empty() ? current_data.card : current_data.nickname,
			replyQuoteOf(current_data.plain_text), current_data.plain_text});
	// R1.c 生效期：judge 前置、决策在回复前记（与基线顺序一致）；动作只可能是 reply
	//（越界已在 JudgePolicy 回退），计划只约束分寸与工具
	ReplyConstraints constraints;
	std::string plannedAction;
	// 计划 v2 生效（经历层 E1）：不追加服务契约、尾插本轮任务句、回复经结构核对（ChatService 内
	// 重说一次）；judge 回退时是 v1 基线计划，照 R1 的生效路径
	if (enforcedPolicy)
	{
		const affect::SituationCard card = atCard();
		const affect::Decision decision = activePolicy->decideFor(card, judgeMaterial, atCandidates);
		plannedAction = decision.plan.action;
		constraints = fromPlan(decision.plan);
		const bool planInEffect = decision.plan.isV2();
		const std::string task = affect::planTaskSentence(decision.plan,
			affect::findCandidate(atCandidates, decision.plan.replyTo));
		if (planInEffect && !task.empty())
			constraints.taskNote = "本轮任务：" + task;
		decisionId = this->decisionRecorder->recordDecision(affect::makePolicyDecision(
			"at_reply", current_data.group_id, current_data.user_id, triggerMessageId,
			decision, *activePolicy, card));
	}
	else if (recording && !shadowPolicy)
	{
		affect::DecisionRecord decision = affect::makeBaselineDecision(
			current_data.message_type == "group" ? "at_reply" : "private_reply",
			current_data.message_type == "group" ? current_data.group_id : 0,
			current_data.user_id, triggerMessageId, "reply");
		decisionId = this->decisionRecorder->recordDecision(std::move(decision));
	}
	// 她有拒绝的权利（2026-11-22 部署者定规）：被 @ 时判定器可以选 no_reply。生效期就不请求表达模型、
	// 不发任何东西，执行记录 skipped（这条 @ 不写进她与对方的私聊会话；群缓冲里照样有）。想不想答由她
	//（判定器 + 她学到的认识）定，内置提示里没有“你可以不回答”这类话；回想时这也是一次经历
	if (enforcedPolicy && plannedAction == "no_reply")
	{
		progress.settled = true;
		affect::ExecutionRecord declined;
		declined.executionId = affect::DecisionRecorder::newExecutionId();
		declined.decisionId = decisionId;
		declined.status = "skipped";
		this->decisionRecorder->recordExecution(declined);
		LOG_INFO("被 @ 时她决定不回应（群 " + std::to_string(current_data.group_id) + "）");
		return;
	}

	// 私聊 LLM 调用前触发"正在输入"（能力位门控在 TypingIndicator 内部，fire-and-forget）
	if (typingIndicator != nullptr && current_data.message_type != "group")
		typingIndicator->begin(current_data.user_id);
	ReplyExtras extras;
	extras.currentImage = std::move(currentImage);
	extras.situationNote = situationNote;
	extras.requestContext = std::move(material.requestContext);
	extras.constraints = enforcedPolicy ? &constraints : nullptr;
	extras.tailNote = std::move(material.tailNote);
	extras.usageLabel = isGroup ? kGroupReplyUsageLabel : kPrivateReplyUsageLabel;
	extras.readyHistory = std::move(material.readyHistory);
	ChatReply chatReply = this->chatService.reply(scope, conversationText, std::move(extras));
	const std::string &llm_text = chatReply.text;
	const std::string programError = failureText(chatReply);
	// 群聊收敛契约（T7b）：模型判定无增量时输出 [不回应] 标记，静默不发
	const bool textSuppressed = current_data.message_type == "group" &&
		!llm_text.empty() && GroupContextService::isSuppressed(llm_text);
	const bool textWillSend = !llm_text.empty() && !textSuppressed;
	// 她选择不回应、程序正在停止：没有要发的，后面的记录步骤出错也不该冒出一句提示
	progress.settled = !textWillSend && chatReply.outbound_messages.empty() && programError.empty();
	if (continuousTurn)
		continuousAtReply(*affectNow).keepLookups(question, *continuousTurn, chatReply, conversationKindOf);

	// 执行记录先落行、后投递（R0.2）：协议端答复经回执把 queued 推进为
	// sent/failed/unknown 并回填真实 message_id，行必须先存在。
	// 影子期由 recordShadowAroundDelivery 在投递前落这一行（引用预分配的 decision_id）
	std::string executionId;
	affect::ExecutionRecord execution;
	if (!decisionId.empty() || shadowPolicy)
	{
		executionId = affect::DecisionRecorder::newExecutionId();
		execution.executionId = executionId;
		progress.executionId = executionId;
		execution.decisionId = decisionId;
		execution.status = (!textWillSend && chatReply.outbound_messages.empty())
			? "skipped" : "queued";
		execution.actualText = llm_text;
		// 可追溯（S3d，ADR-039）：回复前放进请求的（含自动召回）与她在工具里查到的
		RecallTrace given = recallBefore;
		given.merge(chatReply.recalled);
		execution.recallJson = recallJson(given, chatReply.toolRecalled);
		// 生效期：她没有开口（[不回应] 或空回复）即与 reply 计划不符
		const char *const actualAction =
			(textWillSend || !chatReply.outbound_messages.empty()) ? "reply" : "no_reply";
		if (!programError.empty())
			execution.deviationReason = affect::kProgramErrorMark;
		else if (enforcedPolicy && plannedAction != actualAction)
			execution.deviationReason = std::string("model_override:") + actualAction;
		if (!chatReply.checkDeviation.empty())
			execution.deviationReason +=
				(execution.deviationReason.empty() ? "" : ";") + chatReply.checkDeviation;
		if (!shadowPolicy)
			this->decisionRecorder->recordExecution(execution);
	}
	// 回执关联键：一轮只给一条出站——有文本回复给文本（主回复），否则给第一条
	// 出站消息。有记录器时 = execution_id；否则仅群聊需要（自消息 message_id 回填）
	std::string correlationPending = !executionId.empty()
		? executionId
		: (current_data.message_type == "group" && this->groupContext != nullptr
			? utils::uniqueId("dlv") : std::string());
	const auto deliver = [&]()
	{
		// 她这一轮确实开口了（文字或工具出站）：报给跟进那边记一句应答（ADR-024），
		// 一轮只报一次，分条发送不重复计
		if (isGroup && this->groupContext != nullptr &&
			(textWillSend || !chatReply.outbound_messages.empty()))
			this->groupContext->onAtAnswered(current_data.group_id);
		// 没留历史的一轮，她真的说出口了才送去提取长期记忆（[不回应]、出错、没给内容、核对没过的都不送）
		if (!scope.historyOf && programError.empty())
		{
			const std::string spoken = spokenWords(chatReply, textWillSend);
			if (!spoken.empty())
				this->chatService.rememberTurn(scope, conversationText, spoken, chatReply.source_id);
		}
		if (!inboundAssetId.empty())
			this->imageAssetStore.attachToConversation(current_data.user_id, inboundAssetId,
				chatReply.user_message_id);
		// 本轮第一条出站才带引用+@：被点名时第一句回应引用原消息，
		// 后续分条/多消息作为普通群消息直接发，避免每条都重复指向同一条 @
		bool replyContextPending = true;
		for (const auto &outbound : chatReply.outbound_messages)
		{
			dispatch(current_data, outbound, replyContextPending,
					 textWillSend ? std::string() : correlationPending);
			progress.settled = true;
			replyContextPending = false;
			if (!textWillSend)
				correlationPending.clear();
		}

		if (!programError.empty())
		{
			sendError(current_data, programError, replyContextPending);
			return;
		}

		if (llm_text.empty())
		{
			return;
		}

		// 抑制一律留日志：每次沉默都是可观测的决策，prompt 分寸靠它调
		if (textSuppressed)
		{
			LOG_INFO("群聊收敛：本轮判定无增量，静默不回应（群 " +
					 std::to_string(current_data.group_id) + "）");
			return;
		}

		// 文字回复。要用语音时她会调用 send_voice：语音是工具出站消息，已在上面随
		// outbound_messages 发出（合成失败时那条出站就是原话文字），这里不再有语音分支
		dispatchText(current_data, llm_text, progress, replyContextPending, correlationPending);
		// 她的话已经引用过原消息，这条不再重复
		if (chatReply.notice)
			sendError(current_data, noticeText(*chatReply.notice), false);
	};

	if (shadowPolicy)
	{
		// 投递之后还要等判定器：那时再出异常，这一轮该发的已经发完
		recordShadowAroundDelivery(*this->decisionRecorder, *activePolicy, atCard(),
			judgeMaterial, triggerMessageId, std::move(execution),
			[&] { deliver(); progress.settled = true; }, atCandidates);
	}
	else
	{
		deliver();
	}
}

void Message::dispatch(const InboundMessage &data, const OutboundMessage &msg,
					   bool withReplyContext, const std::string &correlationId,
					   bool observeOutbound)
{
	OutboundDelivery delivery;
	delivery.correlation_id = correlationId;
	if (data.message_type == "group")
	{
		delivery.target = GroupMessageTarget{std::to_string(data.group_id)};
		// 她的出站也是群内容（T7b）：入库后她下次被 @ 能接上自己说过的话；
		// 关联键随行入库，回执到达后补真实 message_id（R0.2）。
		// 命令确认/系统提示不是对话（observeOutbound=false）
		if (observeOutbound && this->groupContext != nullptr)
			this->groupContext->recordOutbound(data.group_id, msg, correlationId);
		// 指向性回复：本轮第一条出站被 @ 才引用+@ 回发起人；
		// 同一轮后续分条/多消息是裸消息，不再重复引用（固定行为，无配置开关）
		delivery.reply = buildReplyContext(data, options.get()->bot, withReplyContext);
		if (delivery.reply)
		{
			const bool quoteable = delivery.reply->message_id != 0 ||
								   !delivery.reply->message_id_raw.empty();
			LOG_INFO("群聊回应元数据：message_id=" + std::to_string(data.message_id) +
					 (quoteable ? "，引用+@" : "，仅@（原消息缺ID）"));
		}
	}
	else
	{
		delivery.target = DirectMessageTarget{std::to_string(data.user_id)};
	}
	delivery.message = msg;
	sender.deliver(std::move(delivery));
}

void Message::dispatchText(const InboundMessage &data, const std::string &text,
						   TurnProgress &progress, bool withReplyContext, const std::string &correlationId)
{
	// 群消息上限 5000 字节，私聊 4096 字符。一次回复就是一条消息：整段原样发出，
	// 换行和空行都保留，仅超协议上限才按 UTF-8 字符硬切。
	// 群聊先去掉首尾空白，只有空白时不发
	const bool is_group = (data.message_type == "group");
	const auto segments = is_group ? splitTextWhole(utils::trim(text), 5000)
								   : splitTextWhole(text, 4096);
	for (std::size_t index = 0; index < segments.size(); ++index)
	{
		// 只有第一段是"回复"（引用+@）；后续段直接发到群里，
		// 避免一次多段回答把同一条 @ 消息引用多次。
		// 关联键每段都带：首段裸键驱动执行记录状态，后续段 "键#序号" 只聚合 message_id
		std::string segmentCorrelation = correlationId;
		if (index > 0 && !correlationId.empty())
			segmentCorrelation += "#" + std::to_string(index);
		dispatch(data, TextMessage{segments[index]},
				 withReplyContext && index == 0, segmentCorrelation);
		progress.settled = true;
		// 硬切出的几段之间稍等，规避实现端风控
		if (index + 1 < segments.size())
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
	}
}

void Message::sendError(const InboundMessage &current_data, const std::string &text,
						bool withReplyContext)
{
	// 系统提示不是她的群聊发言
	dispatch(current_data, TextMessage{text}, withReplyContext, {}, false);
}

bool Message::messageFilter(const InboundMessage &data)
{
	// 只处理 message 事件（notice/request 已在 InboundHandler 分流，此处防御）
	if (data.post_type != "message")
	{
		return false;
	}

	if (data.message_type == "group")
	{
		// 一次过滤取一次快照：群聊开关实时生效，bot 身份保持运行值（决定 9）
		const Live<MessageOptions>::Snapshot current = options.get();
		if (!current->groupChatEnabled)
		{
			return false; // 群消息是否开启
		}

		// 触发门槛：消息段里明确 @ 了 bot（@全体成员是广播，解码器不记录）
		if (std::find(data.mentioned_ids.begin(), data.mentioned_ids.end(),
					  current->bot.id) == data.mentioned_ids.end())
		{
			return false;
		}
	}
	// 私聊直接放行
	return true;
}

Message::~Message()
{
}
