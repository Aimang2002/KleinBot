#include "../utils/Utils.hpp"
#include "../utils/TextSplit.h"
#include "../utils/UniqueId.h"
#include "../Application/ReplyContextRouting.h"
#include "../Perception/PerceptionChannel.h"
#include "../Perception/GroupContextService.h"
#include "../Affect/BaselinePolicy.h"
#include "../Affect/FactsCard.h"
#include "../Affect/KnowledgeRecall.h"
#include "../Affect/PlanTask.h"
#include "../Affect/TurnRecord.h"
#include "../Perception/GroupLineFormat.h"
#include "../Port/UsageLabels.h"
#include "../Application/AtReplySituation.h"
#include "../Application/InboundDescription.h"
#include "../Application/ReplyConstraints.h"
#include "../ChatService/ReplyStatusText.h"
#include "../utils/LocalDate.h"
#include "../Log/LogText.h"
#include "../utils/StepGuard.h"
#include "Message.h"
#include "ConversationReach.h"
#include "IncomingWords.h"
#include "../Memory/GroupCard.h"
#include "../Memory/PersonCard.h"
#include <algorithm>
#include <thread>
#include <chrono>

namespace
{
std::string messageIdOf(const InboundMessage &message)
{
	return !message.message_id_raw.empty() ? message.message_id_raw : std::to_string(message.message_id);
}

std::string displayNameOf(const InboundMessage &message)
{
	return !message.card.empty() ? message.card : message.nickname;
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

// 尾注里的几段各占一行起，空的不占
void appendSection(std::string &tailNote, const std::string &section)
{
	if (!section.empty())
		tailNote += (tailNote.empty() ? "" : "\n") + section;
}

// 私聊里看对方最近几句话来定带不带说话方式（ADR-044）。和群里一轮看的条数（kTurnMaterialMessages）一样多，
// 两边用的是同样的门槛；少于七句时，用过一次就算“用得很密”，等于永远不带。
// 不按请求里的历史窗口取：隔一个小时再聊，窗口里只剩眼前这一句
constexpr std::size_t kPrivateWordsSeen = 30;

const char *const kOwnConversationCommandInGroup = "这条命令动的是你和我的私聊，在群里不执行。私聊我再发一次就行。";
} // namespace

struct Message::TurnProgress
{
	bool settled = false; // 已经发出过东西，或者本来就没有要发的：不再补出错提示
	std::optional<affect::TurnRecord> record; // 走到要记录的地方才有
};

// 对方这一句，连同这一轮里不再变的几样
struct Message::Turn
{
	const InboundMessage &message;
	const std::string &burstNote;
	const bool inGroup;
	const std::string messageId;
	// 每条消息取一次（配置实时生效）：用哪种策略、影子还是生效、群里怎么拼都出自它
	const Live<AffectOptions>::Snapshot affect;
	const bool continuous; // 接在连续上下文后面
	IncomingWords incoming;
};

struct Message::Background
{
	std::string text;
	std::vector<std::uint64_t> speakers; // 入选的群友
};

// 接在连续上下文后面的一轮，回复之后还要用它留下查到的
struct Message::Continued
{
	AtQuestion question;
	ContinuousTurn turn;
};

// 回复前准备好的全部资料
struct Message::Gathered
{
	std::string systemNote; // 接在服务契约后面
	ReplyMaterial material;
	std::optional<Continued> continuous;
};

// 计划怎么管这一轮；都空着就是没有计划，照常回
struct Message::Plan
{
	bool declines = false; // 计划是不回应
	std::optional<ReplyConstraints> constraints;
	affect::DecisionPolicy *judgeAfterSending = nullptr; // 影子期：发完再请它判
};

// 回复拿到手之后，要发什么
struct Message::Answered
{
	std::string error;         // 程序的报错，给用户看的固定句；空 = 没出错
	bool suppressed = false;   // 她写了 [不回应]
	bool textWillSend = false;
	bool sending = false;      // 文字或工具出站，有一样要发
};

Message::Message(UserSessionService &userSession, ChatService &chatService,
                 MessageSenderPort &sender, ImageAssetStore &imageAssetStore,
                 CommandRegistry &registry, const Live<MessageOptions> &options,
                 const Live<AffectOptions> &affectOptions,
                 TypingPort *typingIndicator, PerceptionChannel *perception,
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
	std::string name = displayNameOf(data);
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
		{data.group_id, material.presentPeople});

	std::string &tailNote = material.tailNote;
	appendSection(tailNote, burstNote);
	appendSection(tailNote, sceneNote);
	// 人物卡（ADR-032）：@ 她的人当场建卡；在场的人（触发句发送者 + 群背景里入选的群友）各一行，
	// 接在现场事实之后、她的认识之前（本轮 user 侧，绝不进 system）；判定器看同一份
	// 群卡（ADR-036）：关于这个群的事实，排在在场的人之前（本轮 user 侧，绝不进 system）；判定器看同一份
	if (this->groupCards != nullptr && this->groupCards->enabled())
	{
		material.groupCardLines = GroupCards::render(this->groupCards->load(data.group_id));
		const std::string section = this->groupCards->section(data.group_id);
		appendSection(tailNote, section);
		if (!section.empty())
			material.given.groupCards.push_back(data.group_id);
	}
	if (this->personCards != nullptr && this->personCards->enabled())
	{
		this->personCards->ensure(data.user_id, this->clock());
		std::vector<PersonPresent> people;
		people.push_back({data.user_id, displayNameOf(data)});
		if (this->groupContext != nullptr)
			for (const auto &[id, nickname] :
				 this->groupContext->nicknamesOf(data.group_id, material.presentPeople))
				people.push_back({id, nickname});
		material.peopleLines = this->personCards->groupLines(people, &material.given.personCards,
			scopeFor(data, {}).cardNotes);
		appendSection(tailNote, PersonCards::groupSection(material.peopleLines));
	}
	// 她看不到私聊的内容，但知道有没有私聊过：要不要去翻由她自己想（ADR-050）
	if (splitConversations)
		appendSection(tailNote, privateChatFact(data));
	appendSection(tailNote, material.knowledge.replySection);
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

	if (progress.record)
		guard.run("改记执行记录", [&] { progress.record->failedBeforeSending(); });
	guard.run("回出错提示", [&] { sendError(current_data, failureText(ReplyFailure::ModelServiceError)); });
}

void Message::respond(const InboundMessage &data, const std::string &burstNote, TurnProgress &progress)
{
	if (answeredAsCommand(data))
		return;

	LOG_INFO("入站消息：" + messageLabel(data) + "，" + log_text::charCount(data.plain_text));
	Turn turn = startTurn(data, burstNote);
	affect::TurnRecord &record = progress.record.emplace(this->decisionRecorder,
		affect::TurnPlace{turn.inGroup ? "at_reply" : "private_reply", turn.inGroup ? data.group_id : 0,
			data.user_id, turn.messageId});

	Gathered gathered = gather(turn);
	const ConversationScope scope = scopeFor(data, gathered.material.presentPeople);
	const Plan plan = planFor(turn, gathered.material, record);
	if (plan.declines)
	{
		progress.settled = true;
		affect::TurnOutcome declined;
		declined.action = "no_reply";
		record.aboutToSend(declined);
		LOG_INFO("被 @ 时她决定不回应（群 " + std::to_string(data.group_id) + "）");
		return;
	}

	// 私聊 LLM 调用前触发"正在输入"（平台做不到时什么都不做，见 TypingPort）
	if (typingIndicator != nullptr && !turn.inGroup)
		typingIndicator->begin(data.user_id);
	const ChatReply reply = this->chatService.reply(scope, turn.incoming.text, extrasFor(turn, gathered, plan));
	const Answered answered = readAnswer(reply, turn.inGroup);
	// 她选择不回应、程序正在停止：没有要发的，后面的记录步骤出错也不该冒出一句提示
	progress.settled = !answered.sending && answered.error.empty();
	if (gathered.continuous)
		continuousAtReply(*turn.affect).keepLookups(gathered.continuous->question, gathered.continuous->turn, reply,
			conversationKindOf);

	// 执行行先落、后投递（R0.2）
	const std::string key = receiptKey(record.aboutToSend(outcomeOf(reply, answered, gathered.material.given)),
		turn.inGroup);
	if (plan.judgeAfterSending == nullptr)
	{
		deliver(turn, scope, reply, answered, key, progress);
		return;
	}
	// 投递之后还要等判定器：那时再出异常，这一轮该发的已经发完
	record.sendThenDecide(*plan.judgeAfterSending, situationCard(turn, gathered.material),
		judgeMaterial(turn, gathered.material), candidatesIn(turn),
		[&] { deliver(turn, scope, reply, answered, key, progress); progress.settled = true; });
}

bool Message::answeredAsCommand(const InboundMessage &data)
{
	// 命令回复不是她的群聊发言：不进群内容缓冲、不算会话活动
	if (splitConversations && data.message_type == "group" && this->registry.changesOwnConversation(data.plain_text))
	{
		dispatch(data, TextMessage{kOwnConversationCommandInGroup}, true, {}, false);
		return true;
	}
	// 命令匹配用 plain_text：群聊 raw_message 带 [CQ:at,...] 前缀，精确匹配永远失败
	const std::optional<CommandResult> result = this->registry.execute(data.plain_text,
		CommandContext{data.user_id, data.group_id, data.message_type, data});
	if (!result)
		return false;
	LOG_DEBUG("识别到命令");
	dispatch(data, result->payload, true, {}, false);
	return true;
}

Message::Turn Message::startTurn(const InboundMessage &data, const std::string &burstNote)
{
	IncomingWords incoming = readIncoming(data, this->imageAssetStore, this->sharedAssets);
	const Live<AffectOptions>::Snapshot affect = this->affectOptions.get();
	return Turn{data, burstNote, data.message_type == "group", messageIdOf(data), affect,
		usesContinuity(data, *affect), std::move(incoming)};
}

// 群背景（T7b）：按触发句相关性选出的原文块或摘要，并行话题、他人反驳由此天然入选。
// 只进请求副本，不写会话历史、不参与记忆召回与提取
Message::Background Message::groupBackground(const Turn &turn) const
{
	const InboundMessage &data = turn.message;
	Background background;
	// 没有个人历史兜着，背景要更全：没有检索词时也带最近几条，不退回一行热词
	if (splitConversations)
	{
		if (this->groupContext != nullptr)
			background.text = this->groupContext->assembleAround(data.group_id, {turn.messageId, data.plain_text},
				&background.speakers);
		return background;
	}
	if (this->groupContext != nullptr)
		background.text = this->groupContext->assemble(data.group_id, data.plain_text, &background.speakers);
	if (background.text.empty() && this->perception != nullptr)
		background.text = this->perception->topicNoteFor(data.group_id);
	return background;
}

Message::Gathered Message::gather(const Turn &turn) const
{
	return turn.inGroup ? gatherInGroup(turn) : gatherInPrivate(turn);
}

Message::Gathered Message::gatherInPrivate(const Turn &turn) const
{
	const InboundMessage &data = turn.message;
	Gathered gathered;
	// 只说事实，怎么开口由她自己定
	if (isFirstTalk(data))
		gathered.systemNote = "\n\n[系统注] 你和对方以前没有聊过，这是第一次。";
	// 人物卡（ADR-032）：QQ 号、昵称、是不是部署者由程序给出，其余是她自己记下的。
	// 稳定文本，进 system（卡片改了才变一次）；长期记忆关着或没接线时不加
	if (this->personCards != nullptr)
	{
		const std::string card = this->personCards->privateSection(data.user_id, data.nickname, this->clock());
		gathered.systemNote += card;
		if (!card.empty())
			gathered.material.given.personCards.push_back(data.user_id);
	}
	// 她的认识每轮都带，同样进 system：每轮挂在这句话后面、发完就丢，下一轮的请求就不以这一轮的开头，缓存接不上
	const affect::KnowledgeCard knowledge = knowledgeInPrivate(turn);
	if (!knowledge.steadySection.empty())
		gathered.systemNote += "\n\n" + knowledge.steadySection;
	gathered.material.given.knowledge = knowledge.replyIds;
	// 下面几段偶尔才有，只进这一次的请求，每段占一行起
	std::string &tailNote = gathered.material.tailNote;
	appendSection(tailNote, turn.burstNote);
	appendSection(tailNote, knowledge.styleSection);
	return gathered;
}

// 取用（ADR-029）：和群聊同一个函数。群号 0、在场的只有对方，所以某个群的、关于别人的都取不到。
// 私聊没有判定器，调用方只用表达那一份
affect::KnowledgeCard Message::knowledgeInPrivate(const Turn &turn) const
{
	const InboundMessage &data = turn.message;
	constexpr std::uint64_t kNoGroup = 0;
	// 有的平台不给消息编号，所以再加上时刻；连发的几条时刻相同，所以不能只用时刻
	const std::string turnKey =
		std::to_string(data.user_id) + "|" + turn.messageId + "|" + std::to_string(this->clock());
	return affect::knowledgeCardFor(turn.affect->enabled, this->knowledgeLedger,
		{kNoGroup, {data.user_id}, wordsTypedLately(data), turnKey});
}

std::vector<std::string> Message::wordsTypedLately(const InboundMessage &data) const
{
	// 眼前这句还没写进历史，另外加上
	std::vector<std::string> lines = this->userSession.recentLines(data.user_id,
		conversationIdOf(ConversationKind::Direct, data.user_id), kPrivateWordsSeen - 1);
	std::vector<std::string> typed;
	for (const std::string &line : lines)
		typed.push_back(describesNoWords(line) ? std::string() : wordsBesideLabels(line));
	typed.push_back(data.plain_text);
	// 一个字都没打的不算一句
	typed.erase(std::remove_if(typed.begin(), typed.end(),
		[](const std::string &words) { return utils::trim(words).empty(); }), typed.end());
	return typed;
}

Message::Gathered Message::gatherInGroup(const Turn &turn) const
{
	const InboundMessage &data = turn.message;
	// @ 硬激活（意志层 v2）：这里只回答；话题会话的开启与合并由 EngagementService 决定
	if (this->groupContext != nullptr)
		this->groupContext->onAtActivated(data.group_id, data.plain_text, turn.messageId);

	// 连续上下文的背景和资料一起读，不在这里
	Background background = turn.continuous ? Background{} : groupBackground(turn);
	// 事实卡（经历层 E0，ADR-026）：部署者事实是稳定文本，进 system；现场事实每分钟都变，并入本轮尾注。
	// judge 的材料不带现场事实（它自己加“此刻”）
	const affect::FactsCard facts = affect::factsCardFor(turn.affect->enabled, this->deployerFacts, this->clock());
	Gathered gathered;
	// 群聊的 system 前缀要逐字稳定，供应商的缓存才命中得了
	gathered.systemNote = GroupContextService::groupConversationContract() + facts.systemSection;
	if (!turn.continuous)
	{
		gathered.material = separateMaterial(data, *turn.affect, facts.sceneNote, turn.burstNote,
			std::move(background.text), std::move(background.speakers));
		return gathered;
	}

	gathered.systemNote += ContinuousAtReply::systemNote() +
		this->chatService.toolGuidance(GuidanceScene::OutOfSight, ToolVenue::Group);
	if (this->personCards != nullptr && this->personCards->enabled())
		this->personCards->ensure(data.user_id, this->clock());
	const AtQuestion question{data.group_id, data.user_id, displayNameOf(data), turn.messageId, data.plain_text,
		turn.incoming.text, turn.incoming.image.has_value(), turn.burstNote};
	ContinuousTurn continued = continuousAtReply(*turn.affect).begin(question, scopeFor(data, {}).cardNotes,
		facts.sceneNote);
	gathered.material = std::move(continued.material);
	gathered.continuous = Continued{question, std::move(continued)};
	return gathered;
}

// 只含派生字段；群友与触发句的原文只在 judgeMaterial 里，不落库
affect::SituationCard Message::situationCard(const Turn &turn, const ReplyMaterial &material) const
{
	const std::string topicNote =
		this->perception != nullptr ? this->perception->topicNoteFor(turn.message.group_id) : std::string();
	affect::SituationCard card = atReplySituation(turn.message, topicNote,
		this->chatService.toolNamesIn(ToolVenue::Group), localTimeOf(this->clock()).tm_hour);
	card.knowledgeSection = material.knowledge.judgeSection;
	card.knowledgeIds = material.knowledge.judgeIds;
	card.peopleSection = material.peopleLines;
	card.groupCardSection = material.groupCardLines;
	return card;
}

std::string Message::judgeMaterial(const Turn &turn, const ReplyMaterial &material)
{
	return material.background + "\n触发句：" + turn.incoming.text;
}

// 计划 v2 的可回应消息（经历层 E1）：被 @ 时只有触发句这一条
std::vector<affect::ReplyCandidate> Message::candidatesIn(const Turn &turn)
{
	const InboundMessage &data = turn.message;
	if (utils::trim(data.plain_text).empty())
		return {};
	return {{turn.messageId, displayNameOf(data), replyQuoteOf(data.plain_text), data.plain_text}};
}

Message::Plan Message::planFor(const Turn &turn, const ReplyMaterial &material, affect::TurnRecord &record) const
{
	affect::DecisionPolicy *const policy =
		this->decisionPolicy != nullptr ? &this->decisionPolicy->resolve(*turn.affect) : nullptr;
	Plan plan;
	if (!record.recording() || !turn.inGroup || affect::isBaselinePolicy(policy))
	{
		record.decidedAsBaseline("reply");
		return plan;
	}
	if (!turn.affect->enforce)
	{
		record.willDecideAfterSending(); // 影子期不让对方等判定器
		plan.judgeAfterSending = policy;
		return plan;
	}

	const affect::SituationCard card = situationCard(turn, material);
	const std::vector<affect::ReplyCandidate> candidates = candidatesIn(turn);
	const affect::Decision decision = policy->decideFor(card, judgeMaterial(turn, material), candidates);
	record.decidedByPolicy(decision, *policy, card, true);
	// 她有拒绝的权利（2026-11-22 部署者定规）：不请求表达模型、不发任何东西。想不想答由她
	//（判定器 + 她学到的认识）定，内置提示里没有“你可以不回答”这类话；回想时这也是一次经历
	plan.declines = decision.plan.action == "no_reply";
	plan.constraints = fromPlan(decision.plan);
	const std::string task = affect::planTaskSentence(decision.plan,
		affect::findCandidate(candidates, decision.plan.replyTo));
	// judge 回退时是 v1 基线计划，没有任务句
	if (decision.plan.isV2() && !task.empty())
		plan.constraints->taskNote = "本轮任务：" + task;
	return plan;
}

// 图片、背景和现成的历史直接搬走，不再复制一份；判定器要看的几样留在 material 里
ReplyExtras Message::extrasFor(Turn &turn, Gathered &gathered, const Plan &plan)
{
	ReplyExtras extras;
	extras.currentImage = std::move(turn.incoming.image);
	extras.situationNote = gathered.systemNote;
	extras.requestContext = std::move(gathered.material.requestContext);
	extras.constraints = plan.constraints ? &*plan.constraints : nullptr;
	extras.tailNote = std::move(gathered.material.tailNote);
	extras.usageLabel = turn.inGroup ? kGroupReplyUsageLabel : kPrivateReplyUsageLabel;
	extras.readyHistory = std::move(gathered.material.readyHistory);
	return extras;
}

Message::Answered Message::readAnswer(const ChatReply &reply, bool inGroup)
{
	Answered answered;
	answered.error = failureText(reply);
	// 群聊收敛契约（T7b）：模型判定无增量时输出 [不回应] 标记，静默不发
	answered.suppressed = inGroup && !reply.text.empty() && GroupContextService::isSuppressed(reply.text);
	answered.textWillSend = !reply.text.empty() && !answered.suppressed;
	answered.sending = answered.textWillSend || !reply.outbound_messages.empty();
	return answered;
}

affect::TurnOutcome Message::outcomeOf(const ChatReply &reply, const Answered &answered, const RecallTrace &given)
{
	affect::TurnOutcome outcome;
	outcome.action = answered.sending ? "reply" : "no_reply";
	outcome.sending = answered.sending;
	outcome.text = reply.text;
	outcome.programError = !answered.error.empty();
	outcome.checkDeviation = reply.checkDeviation;
	outcome.given.merge(given);
	outcome.given.merge(reply.recalled);
	outcome.lookedUp = reply.toolRecalled;
	outcome.toolsUsed = reply.toolsUsed;
	return outcome;
}

// 有执行记录就用它的编号；没有时只有群里需要一个，回执回来时补上她那句的消息编号
std::string Message::receiptKey(const std::string &executionId, bool inGroup) const
{
	if (!executionId.empty())
		return executionId;
	return inGroup && this->groupContext != nullptr ? utils::uniqueId("dlv") : std::string();
}

void Message::deliver(const Turn &turn, const ConversationScope &scope, const ChatReply &reply,
					  const Answered &answered, const std::string &key, TurnProgress &progress)
{
	const InboundMessage &data = turn.message;
	noteSpoken(turn, scope, reply, answered);
	// 一轮只有第一条出站带引用+@，避免每条都指向同一条 @；回执的键也只给一条：有文字给文字，没有就给第一条
	bool first = true;
	for (const OutboundMessage &outbound : reply.outbound_messages)
	{
		dispatch(data, outbound, first, first && !answered.textWillSend ? key : std::string());
		progress.settled = true;
		first = false;
	}

	if (!answered.error.empty())
		sendError(data, answered.error, first);
	else if (answered.suppressed)
		// 抑制一律留日志：每次沉默都是可观测的决策，prompt 分寸靠它调
		LOG_INFO("群聊收敛：本轮判定无增量，静默不回应（群 " + std::to_string(data.group_id) + "）");
	else if (answered.textWillSend)
	{
		dispatchText(data, reply.text, progress, first, key);
		// 她的话已经引用过原消息，这条不再重复
		if (reply.notice)
			sendError(data, noticeText(*reply.notice), false);
	}
}

// 投递之前把这一轮告诉别处：跟进那边、长期记忆、图片库
void Message::noteSpoken(const Turn &turn, const ConversationScope &scope, const ChatReply &reply,
						 const Answered &answered)
{
	const InboundMessage &data = turn.message;
	// 一轮只报一次应答（ADR-024），分条发送不重复计
	if (turn.inGroup && this->groupContext != nullptr && answered.sending)
		this->groupContext->onAtAnswered(data.group_id);
	// 没留历史的一轮，她真的说出口了才送去提取长期记忆（[不回应]、出错、没给内容、核对没过的都不送）
	if (!scope.historyOf && answered.error.empty())
	{
		const std::string spoken = spokenWords(reply, answered.textWillSend);
		if (!spoken.empty())
			this->chatService.rememberTurn(scope, turn.incoming.text, spoken, reply.source_id);
	}
	if (!turn.incoming.personalAssetId.empty())
		this->imageAssetStore.attachToConversation(data.user_id, turn.incoming.personalAssetId, reply.user_message_id);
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
	// 上限群聊 5000、私聊 4096，都按字符算。一次回复就是一条消息：整段原样发出，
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
