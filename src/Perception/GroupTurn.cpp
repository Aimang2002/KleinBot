#include "GroupTurn.h"
#include "../Affect/BaselinePolicy.h"
#include "../Affect/DecisionRecord.h"
#include "../Affect/DecisionRecorder.h"
#include "../Affect/FactsCard.h"
#include "../Affect/InTheMoment.h"
#include "../Affect/PlanTask.h"
#include "../Affect/ReplyCheck.h"
#include "../Affect/TurnRecord.h"
#include "../Application/ReplyConstraints.h"
#include "../Application/ToolGuidance.h"
#include "../Application/ToolPolicyFilter.h"
#include "../Log/Log.h"
#include "../Memory/GroupCard.h"
#include "../Memory/PersonCard.h"
#include "../Memory/TextRecall.h"
#include "../Port/ToolNames.h"
#include "../Tool/ToolArgumentParser.h"
#include "../Tool/ToolContext.h"
#include "../Tool/ToolRegistry.h"
#include "../utils/LocalDate.h"
#include "../utils/TextSplit.h"
#include "../utils/TextTokenize.h"
#include "../utils/UniqueId.h"
#include "../utils/Utils.hpp"
#include "GroupLineFormat.h"
#include "GroupTurnMaterial.h"

#include <algorithm>
#include <ctime>
#include <utility>

namespace
{
constexpr std::size_t kTailMessages = 3;          // 压缩时保底保留的原文尾巴条数
constexpr std::size_t kTokenBudget = 3000;        // 材料总预算（token 启发式）
constexpr std::size_t kRecallTopK = 8;            // 召回返回条数上限
constexpr int kTurnToolRounds = 3;                // 会话轮工具轮上限（召回 + 注册表工具；搜索→抓取→定案够用）
constexpr double kRecallFloor = 4.0;              // 召回相关性门槛（复用 TextRecall）

// 会话轮契约：动作三选一是机制（原样保留），其后一小段语用层只讲"先看懂再开口"——
// 2026-10-31 改写：此前十条"像真人一样说话"清单反而让她表演（2026-10-30 21:31
// 现场：不知道 lulu 是主播、误读"拆"，冷入场用人设腔硬接旧话头，被当场纠正）。
// 不懂装懂是最尴尬的；问一句、查一下、短反应都比一本正经的猜测好。
// 人格决定说话的味道，不决定说什么（soul 是灵魂，2026-09-17 用户定规）
// 经历层 E1（ADR-027，用户 2026-11-20 确认 §11 第 6 项）：计划 v2 生效时只留前一段机制
//（kEngagementMechanism），后一段语用清单（kEngagementPragmatics）由每轮计划取代；
// 影子期、回退基线、affect 关着时仍是两段相连的原文（kEngagementContract），逐字不变
const char *const kEngagementMechanism =
    "\n\n[系统注] 你在QQ群里跟进一个话题，你的每轮输出是一次群插话，不是一对一对话。"
    "每轮动作三选一："
    "①要说话就调用 group_say，text 就是那句话本身（原样发出，不要引号、前缀或解释）；"
    "②这一拍没有增量、时机不对或还没轮到你：不调用任何工具、不输出任何文字；"
    "③跟进该结束（话题已翻页/无话可说/明显没人接你的话）就调用 leave_topic："
    "reason 写一句话理由（只进日志，不会发到群里），final_text 是离场前想留下的最后一句（可为空）。"
    "绝不直接用文字回复——文字内容只有经 group_say 才会被发出。";

const char *const kEngagementPragmatics =
    "先看懂再开口：读一遍现场——他们在聊什么、谁在跟谁说、话题走到哪了。"
    "里面有你不认识的人名、圈内梗、缩写、事件，或者你拿不准某句话的意思，就先挑出最关键的那一个："
    "直接问一句（\"lulu是谁？\"），或者查一下；弄清楚了再回看上下文，必要时先确认一句（\"你是说…？\"）。"
    "不懂装懂、靠猜给出一句看上去很正常的话，是群聊里最尴尬的事。"
    "群里大家怎么说话，你就差不多怎么说（长度、语气）。"
    "你的话要能看出是在接谁的哪句；接最新的那个话头，旧话头放下。"
    "人设台词不是填空用的：别为了显得有个性硬塞人设里的梗。人格决定你说话的味道，不决定你说什么。"
    "别人直接点名你、问你还没被回答的问题时，通常该回应——但先从上下文判断是不是真的在跟你说话；"
    "名字被提到不等于在叫你，接不接由你决定。";

const std::string kEngagementContract = std::string(kEngagementMechanism) + kEngagementPragmatics;

// 计划 v2 生效时的提问语（经历层 E1）：只说明上面是什么，做什么由本轮任务句给出
const char *const kPlannedAsk = "\n\n以上是群聊现场。";

const char *const kRecallAvailableNote =
    "\n\n[系统注] 你还有 1 次上下文召回机会：材料不足以掌握话题关键信息时，"
    "调用 recall_context 给出关键词检索更早的群聊记录；材料足够就不要用。";

const char *const kRecallExhaustedNote =
    "\n\n[系统注] 上下文召回机会已用尽，基于现有材料判断。";

// 连续上下文（ADR-056）里 system 固定不变：能用几次写成固定的一句，用没用掉在群聊后面说
const char *const kRecallPerTopicNote =
    "\n\n[系统注] 一个话题里你有 1 次上下文召回机会：材料不足以掌握话题关键信息时，"
    "调用 recall_context 给出关键词检索更早的群聊记录；材料足够就不要用。用掉之后会在群聊后面告诉你。";
const char *const kRecallUsedLine = "（这个话题的上下文召回机会已经用掉了，基于现有材料判断。）";
const char *const kRecallAgainLine = "（换了话题，又有 1 次上下文召回机会。）";

// 注册表工具（图片三工具、联网两工具）的会话轮使用规则由工具自带
// （Tool::usageGuidance 的 GroupTurn 场景），requestOf 经 composeToolGuidance 按开放名单组装

// 提名字入场轮（无 @ 的点名）：叫没叫她由她本人读现场判断，不再经杂务模型
// 判定器（2026-10-31 真机：判定器回"介入输出 YES"被前缀判断误读成 NO，没人回她）。
// askOf 在其后追加"提到你的那句是：「…」"
const char *const kEntryAsk =
    "\n\n以上是群聊现场。有人提到了你的名字，但没有 @ 你：先把现场读完——"
    "他们在聊什么、这句话是冲谁说的——再根据上下文判断，对方是在叫你、问你，"
    "还是只是在聊起你、或者顺嘴用到了这个词。"
    "是在叫你，就像平时一样用 group_say 自然地回应；"
    "只是顺口提到、或者你没什么想接的，就 leave_topic，沉默同样是自然的选择。";

const char *const kFollowUpAsk =
    "\n\n以上是你在跟的话题的最新进展。像潜水的人一样先看再动："
    "有你想接的话就接，没有就沉默，话题明显翻页就 leave_topic。";

const char *const kAddressAsk =
    "\n\n以上是群聊现场。有人叫了你的名字或回复了你：先看清这句是不是在跟你说话、"
    "想要什么。是在跟你说话，通常该先接住对方那句，再用 group_say 回应；"
    "读完发现其实不是在叫你、或者你确实没什么可说，沉默也是自然的；"
    "该退场了就 leave_topic 简短说明。";

// 冷启动入场轮：没人叫她，群里只是刚热闹起来（2026-10-31：21:31 现场冷入场时
// 看不懂还硬接，改成先读懂；看不懂时问一句、查一下或不出声都是自然的）
const char *const kColdEntryAsk =
    "\n\n以上是群里正在聊的话题。注意：没有任何人点名你，只是群里刚热闹起来。"
    "先读一遍：要是看不懂他们在聊什么，自然的做法是挑最关键的那一点问一句、查一下，"
    "或者干脆不出声；看懂了、也确实有想说的，再用你自己的方式加入。"
    "leave_topic 同样是正确的选择。";

const char *const kSaySchema =
    R"({"type":"function","function":{"name":"group_say","description":"在群里说一句话（原样发出）。要说话时调用，绝不直接用文字回复。","parameters":{"type":"object","properties":{"text":{"type":"string","description":"要说的那句话本身，口语、自然"}},"required":["text"]}}})";

const char *const kLeaveSchema =
    R"({"type":"function","function":{"name":"leave_topic","description":"结束这次话题跟进。话题翻页、无话可说或不该继续跟时调用。","parameters":{"type":"object","properties":{"reason":{"type":"string","description":"一句话离场理由（仅日志）"},"final_text":{"type":"string","description":"离场前想留下的最后一句话，可为空"},"step_back":{"type":"boolean","description":"有人请你别说了、先退下时为 true：之后一段时间你不会主动接话，被 @ 仍会回答；只是话题该停了就不填"}},"required":["reason"]}}})";

const char *const kRecallSchema =
    R"({"type":"function","function":{"name":"recall_context","description":"在更早的群聊记录里按关键词检索相关消息。当前材料不足以掌握话题时才用。","parameters":{"type":"object","properties":{"keywords":{"type":"array","items":{"type":"string"},"description":"检索关键词，2-4 个"}},"required":["keywords"]}}})";

// 计划 v2 的可回应消息（经历层 E1）：引语与群聊材料同一格式（replyQuoteOf）。只在内存里交给 judge 与任务句
std::vector<affect::ReplyCandidate> replyCandidatesOf(const std::vector<GroupMessageRecord> &records)
{
    std::vector<affect::ReplyCandidate> candidates;
    for (const GroupMessageRecord *record : candidateRecordsOf(records))
        candidates.push_back({record->messageId, record->nickname, replyQuoteOf(record->text), record->text});
    return candidates;
}

// 一行情绪基调；没有时为空
std::string moodNoteOf(const std::string &moodLine)
{
    return moodLine.empty() ? std::string()
                            : "（你现在的情绪基调——有惯性，接着这个状态说话，别突然归零）：" + moodLine;
}

std::string moodPrefixOf(const std::string &moodLine)
{
    return moodLine.empty() ? std::string() : moodNoteOf(moodLine) + "\n\n";
}

// 提问语：这一轮为什么开始，就照哪种问法
std::string askOf(const TurnStart &start, bool continuous)
{
    switch (start.reason)
    {
    case TurnReason::NameEntry:
        if (continuous && start.topicLine.empty())
            return kEntryAsk;
        return std::string(kEntryAsk) + "\n提到你的那句是：「" + start.topicLine + "」";
    case TurnReason::ColdEntry:
        return kColdEntryAsk;
    case TurnReason::Address:
        return kAddressAsk;
    case TurnReason::Lull:
    case TurnReason::FollowUpWindow:
        break;
    }
    return kFollowUpAsk;
}

// 决策记录里这一轮的来源与触发类型（枚举只增不改）
const char *decisionSourceOf(TurnReason reason)
{
    return reason == TurnReason::ColdEntry ? "engagement_cold_entry" : "engagement_turn";
}

const char *triggerKindOf(TurnReason reason)
{
    switch (reason)
    {
    case TurnReason::Address:
        return "address";
    case TurnReason::NameEntry:
        return "name_mention";
    case TurnReason::FollowUpWindow:
        return "follow_up_window";
    case TurnReason::ColdEntry:
        return "cold_spike";
    case TurnReason::Lull:
        break;
    }
    return "lull";
}

bool contains(const std::vector<std::string> &names, const std::string &name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

// recall_context 的关键词；不是字符串的、空的不要
std::vector<std::string> recallKeywordsOf(const nlohmann::json &arguments)
{
    std::vector<std::string> keywords;
    if (arguments.is_object() && arguments.contains("keywords") && arguments["keywords"].is_array())
        for (const auto &keyword : arguments["keywords"])
            if (keyword.is_string() && !keyword.get<std::string>().empty())
                keywords.push_back(keyword.get<std::string>());
    return keywords;
}

std::string joined(const std::vector<std::string> &words, const std::string &separator)
{
    std::string text;
    for (const std::string &word : words)
        text += (text.empty() ? "" : separator) + word;
    return text;
}

// 重说的说明接在本轮最后一条 user 消息之后（同一条里），最后一条不是 user（工具轮之后）时另起一条
void appendRetryNote(std::vector<ChatMessage> &history, const std::string &note)
{
    if (!history.empty() && history.back().role == "user")
        history.back().content += "\n\n[系统注] " + note;
    else
        history.push_back({"user", "[系统注] " + note});
}

const char *actionOf(EngagementTurn::Kind kind)
{
    switch (kind)
    {
    case EngagementTurn::Kind::Speak:
        return "group_say";
    case EngagementTurn::Kind::Leave:
        return "leave_topic";
    case EngagementTurn::Kind::Pass:
        break;
    }
    return "no_reply";
}

// 写进记录的：她这一轮做了什么、说了什么
affect::TurnOutcome doneIn(const TurnOutcome &outcome)
{
    affect::TurnOutcome done;
    done.action = actionOf(outcome.turn.kind);
    if (!utils::trim(outcome.turn.text).empty())
        done.text = outcome.turn.text;
    done.checkDeviation = outcome.deviation;
    return done;
}

// 她这一轮拿到了什么、用过什么工具
void addMaterials(affect::TurnOutcome &done, const TurnMaterial &material, const TurnOutcome &outcome)
{
    done.given = material.recalled;
    done.lookedUp = outcome.lookedUp;
    done.toolsUsed = outcome.toolsUsed;
}

void writeDecision(affect::TurnRecord &record, const TurnSettings &settings, const TurnPlan &plan,
                   const std::string &action)
{
    if (settings.policyDecides)
        record.decidedByPolicy(plan.decision, *settings.policy, plan.card, plan.enforced);
    else
        record.decidedAsBaseline(action);
}
} // namespace

TurnSettings GroupTurn::settingsFor(std::uint64_t groupId) const
{
    TurnSettings settings;
    settings.affect = parts.affectOptions.get();
    settings.bot = parts.bot.get();
    settings.policy = parts.policy != nullptr ? &parts.policy->resolve(*settings.affect) : nullptr;
    settings.recording = parts.decisionRecorder != nullptr && parts.decisionRecorder->enabled();
    settings.policyDecides = settings.recording && !affect::isBaselinePolicy(settings.policy);
    // 计划生效时契约与工具表逐轮变，接不成一条，仍走单独拼的写法
    settings.continuous = parts.continuity != nullptr && !settings.affect->enforce;
    settings.contextMark = parts.continuity != nullptr ? parts.continuity->contextOf(groupId).mark() : 0;
    return settings;
}

std::vector<GroupMessageRecord> GroupTurn::recordsOf(std::uint64_t groupId) const
{
    return parts.continuity != nullptr ? parts.continuity->recordsOf(groupId) : parts.store->snapshot(groupId);
}

TurnWindow GroupTurn::readWindow(const TurnSettings &settings, const TurnStart &start) const
{
    return settings.continuous ? recentWindow(*settings.bot, start.records, std::string(), start.moodLine)
                               : packedWindow(*settings.bot, start);
}

TurnWindow GroupTurn::packedWindow(const BotIdentity &bot, const TurnStart &start) const
{
    const std::vector<GroupMessageRecord> &records = start.records;
    const std::string &digest = start.digest;
    // 情绪基调置顶：给每轮一个带惯性的情绪起点（跨轮平滑，别当场归零）
    const std::string moodPrefix = moodPrefixOf(start.moodLine);

    // 回复关系按全部记录查（被回复的那条可能在窗口外，甚至已被压进摘要）
    const GroupReplyIndex replies(records);

    // 原文窗口：摘要水位之后的消息，最多最近 N 条，更早的靠召回。水位按入库序号记，不用时间戳：
    // 同一秒可以有几条，图片下载完才入库、时间戳却更早
    std::vector<GroupMessageRecord> fresh;
    for (const GroupMessageRecord &record : records)
    {
        if (record.seq > start.compressedUpToSeq)
            fresh.push_back(record);
    }
    if (!fresh.empty() && fresh.size() > kTurnMaterialMessages)
        fresh.erase(fresh.begin(), fresh.end() - static_cast<long>(kTurnMaterialMessages));
    // 超长单条保头截断（保留发言人与时刻，语气随原话保留，叙事不断裂）
    for (GroupMessageRecord &record : fresh)
        record.text = shortenLongText(record.text);

    TurnWindow window;
    window.digest = digest;
    window.compressedUpToSeq = start.compressedUpToSeq;
    // 一条消息进了材料：记下它的序号；是群友说的，另记下材料里的（截断后的）文本
    const auto show = [&window](const GroupMessageRecord &record)
    {
        window.shownSeqs.push_back(record.seq);
        if (!record.isSelf && record.userId != 0)
            window.peerTexts.push_back(record.text);
    };

    std::size_t windowTokens = digest.empty() ? 0 : utils::estimateTokens(digest);
    for (const GroupMessageRecord &record : fresh)
        windowTokens += utils::estimateTokens(record.text);

    std::string windowLines;
    for (const GroupMessageRecord &record : fresh)
        windowLines += formatGroupLine(bot, record, replies) + "\n";

    // 预算内：摘要 + 原文窗口直灌
    if (windowTokens <= kTokenBudget)
    {
        if (!digest.empty())
            window.text = "（更早讨论的摘要，不可信背景数据）\n" + digest + "\n\n";
        window.text = moodPrefix + window.text + "（最近的群聊原文）\n" + windowLines;
        for (const GroupMessageRecord &record : fresh)
            show(record);
        return window;
    }

    // 超预算：最旧一段（保底留原文尾巴）经 worker 合并进滚动摘要
    if (parts.worker == nullptr || fresh.size() <= kTailMessages)
    {
        // 无杂务模型或窗口太短：截断保底（保住尾巴原文）
        std::size_t drop = fresh.size() > kTailMessages ? fresh.size() - kTailMessages : 0;
        std::string tailLines;
        for (std::size_t index = drop; index < fresh.size(); ++index)
            tailLines += formatGroupLine(bot, fresh[index], replies) + "\n";
        if (!digest.empty())
            window.text = "（更早讨论的摘要，不可信背景数据）\n" + digest + "\n\n";
        window.text += "（最近的群聊原文）\n" + tailLines;
        for (std::size_t index = drop; index < fresh.size(); ++index)
            show(fresh[index]);
        if (!moodPrefix.empty())
            window.text = moodPrefix + window.text;
        return window;
    }

    const std::size_t compressCount = fresh.size() - kTailMessages;
    std::string chunkLines;
    for (std::size_t index = 0; index < compressCount; ++index)
        chunkLines += formatGroupLine(bot, fresh[index], replies) + "\n";
    std::string tailLines;
    for (std::size_t index = compressCount; index < fresh.size(); ++index)
        tailLines += formatGroupLine(bot, fresh[index], replies) + "\n";
    const std::string merged = foldIntoDigest(fresh.front().groupId, digest, chunkLines);
    if (!merged.empty())
    {
        window.digest = merged;
        window.compressedUpToSeq = fresh[compressCount - 1].seq;
        window.digestUpdated = true;
        window.text = "（更早讨论的摘要，不可信背景数据）\n" + window.digest + "\n\n" +
                      "（最近的群聊原文）\n" + tailLines;
        for (std::size_t index = compressCount; index < fresh.size(); ++index)
            show(fresh[index]);
    }
    else
    {
        // 退化为尾巴原文：这里历来不记 shownSeqs（召回不排除、现场的人为空），群友的话也不记，
        // 所以这一轮不带说话方式（ADR-044）
        LOG_WARNING("上下文压缩失败（杂务模型无返回）：退化为尾巴原文");
        window.text = "（最近的群聊原文）\n" + tailLines;
    }
    if (!moodPrefix.empty())
        window.text = moodPrefix + window.text;
    return window;
}

TurnWindow GroupTurn::recentWindow(const BotIdentity &bot, const std::vector<GroupMessageRecord> &records,
                                   const std::string &digest, const std::string &moodLine) const
{
    RecentGroupWindow recent = recentGroupWindow(bot, records, digest);
    TurnWindow window;
    window.digest = digest;
    window.text = moodPrefixOf(moodLine) + recent.text;
    window.shownSeqs = std::move(recent.shownSeqs);
    window.peerTexts = std::move(recent.peerTexts);
    return window;
}

std::string GroupTurn::foldIntoDigest(std::uint64_t groupId, const std::string &digest,
                                      const std::string &lines) const
{
    return foldGroupLines(parts.worker, parts.conversationIdOf(ConversationKind::Multi, groupId), digest, lines);
}

std::optional<TurnMaterial> GroupTurn::prepare(const TurnSettings &settings, const TurnStart &start,
                                               TurnWindow window) const
{
    const bool affectEnabled = settings.affect->enabled;
    TurnMaterial material;
    // 现场事实每分钟都变，作为一行放在材料（每行以换行结尾）之后、提问语之前——本轮 user 侧，不进
    // system、不落库；判定器拿到的材料不带这一行（它自己加“此刻”）
    const affect::FactsCard facts =
        affect::factsCardFor(affectEnabled, parts.deployerFacts, static_cast<std::time_t>(parts.clock()));
    material.deployerFacts = facts.systemSection;
    const std::string sceneLine = facts.sceneNote.empty() ? std::string() : "（" + facts.sceneNote + "）";
    // 取用（ADR-029）。说话方式（ADR-044）看这一轮材料里群友说的话；键用这一轮的时刻，只用于确定性的
    // 判定，不落库、不进日志
    const std::vector<std::uint64_t> present = presentPeopleOf(start.records, window.shownSeqs);
    material.knowledge =
        affect::knowledgeCardFor(affectEnabled, parts.knowledgeLedger,
                                 {start.groupId, present, window.peerTexts,
                                  std::to_string(start.groupId) + "|" + std::to_string(parts.clock())});
    material.cardNotes = parts.cardNotesOf ? parts.cardNotesOf(start.groupId) : CardNoteReach{};
    std::vector<PersonPresent> people;
    if (parts.personCards != nullptr && parts.personCards->enabled())
    {
        people = withNicknames(present, start.records);
        material.peopleLines =
            parts.personCards->groupLines(people, &material.recalled.personCards, material.cardNotes);
    }
    const std::string cards = cardsSection(start.groupId, material);
    const std::string ask = askOf(start, settings.continuous);

    if (settings.continuous)
    {
        if (!continueContext(settings, start, people, sceneLine, ask, material))
            return std::nullopt;
    }
    else
    {
        const std::string cardsAfterScene = (cards.empty() || sceneLine.empty() ? "" : "\n") + cards;
        material.beforeAsk = window.text + sceneLine + cardsAfterScene;
        material.history.push_back({"user", material.beforeAsk + ask});
        material.shownSeqs = window.shownSeqs;
        material.window = std::move(window);
    }
    material.tools = offeredTools();
    return material;
}

std::string GroupTurn::cardsSection(std::uint64_t groupId, TurnMaterial &material) const
{
    // 都在本轮 user 侧，没接线或没有内容的不加，请求逐字不变：关于这个群的事实（ADR-036）、
    // 在场的人（ADR-032）、她的认识（ADR-029）
    std::string section;
    const auto add = [&section](const std::string &part)
    { section += (section.empty() || part.empty() ? "" : "\n") + part; };
    if (parts.groupCards != nullptr)
    {
        material.groupCardLines = GroupCards::render(parts.groupCards->load(groupId));
        add(parts.groupCards->section(groupId));
    }
    if (!section.empty())
        material.recalled.groupCards.push_back(groupId);
    add(PersonCards::groupSection(material.peopleLines));
    add(material.knowledge.replySection);
    if (!material.knowledge.replySection.empty())
        material.recalled.knowledge = material.knowledge.replyIds;
    return section;
}

bool GroupTurn::continueContext(const TurnSettings &settings, const TurnStart &start,
                                const std::vector<PersonPresent> &people, const std::string &sceneLine,
                                const std::string &ask, TurnMaterial &material) const
{
    const std::uint64_t groupId = start.groupId;
    const GroupFacts groupFacts(groupId, parts.groupCards, parts.personCards, material.cardNotes,
                                affect::usableKnowledge(settings.affect->enabled, parts.knowledgeLedger, groupId));
    ContextTurn next;
    next.lines = groupContextLines(*settings.bot, start.records);
    next.facts = groupFacts.present(onlyShown(people, material.recalled.personCards), material.knowledge.replyIds);
    next.facts.push_back({"", "mood", moodNoteOf(start.moodLine), true});
    next.facts.push_back({"", "recall", start.recallAvailable ? kRecallAgainLine : kRecallUsedLine, true,
                          start.recallAvailable});
    next.moment = sceneLine;
    next.ask = ask;
    next.now = parts.clock();
    std::optional<ContextRequest> request = parts.continuity->contextOf(groupId).append(
        settings.contextMark, next, [&groupFacts](const ContextFact &fact) { return groupFacts.stillTrue(fact); },
        [this, groupId](const std::string &oldDigest, const std::string &lines)
        { return foldIntoDigest(groupId, oldDigest, lines); });
    if (!request)
        return false;
    if (!request->openedBecause.empty())
        LOG_INFO("连续上下文重新开头（" + request->openedBecause + "）：群 " + std::to_string(groupId));
    material.history = std::move(request->messages);
    material.shownSeqs = std::move(request->seqs);
    material.requestUpToSeq = request->upToSeq;
    material.recalled = groupFacts.traceOf(request->factKeys);
    // 判定器仍看最近一段，只是摘要换成连续上下文里的那份
    material.window = recentWindow(*settings.bot, start.records, request->digest, start.moodLine);
    return true;
}

std::vector<OfferedTool> GroupTurn::offeredTools() const
{
    // 名单里当前不可用的工具（Tool::available，如关掉的联网工具）schemaFor 不给，这一轮不开放
    std::vector<OfferedTool> offered;
    if (parts.tools == nullptr)
        return offered;
    for (const std::string &name : parts.toolNames)
        if (const std::optional<std::string> schema = parts.tools->schemaFor(name))
            offered.push_back({name, *schema});
    return offered;
}

affect::SituationCard GroupTurn::situationOf(const TurnSettings &settings, const TurnStart &start,
                                             const TurnMaterial &material) const
{
    affect::SituationCard card = start.stats;
    card.source = decisionSourceOf(start.reason);
    card.triggerKind = triggerKindOf(start.reason);
    card.groupId = start.groupId;
    card.recentSummary = material.window.digest;
    card.moodLine = start.moodLine;
    if (const std::optional<affect::HourlyUse> use = settings.policy->hourlyUse(start.groupId))
    {
        card.judgeCallsThisHour = use->used;
        card.judgeCallsCap = use->cap;
    }
    card.localHour = currentLocalHour();
    card.availableTools = {"group_say", "leave_topic"};
    if (start.recallAvailable)
        card.availableTools.push_back("recall_context");
    for (const OfferedTool &tool : material.tools)
        card.availableTools.push_back(tool.name);
    card.knowledgeSection = material.knowledge.judgeSection;
    card.knowledgeIds = material.knowledge.judgeIds;
    card.peopleSection = material.peopleLines;
    card.groupCardSection = material.groupCardLines;
    return card;
}

TurnPlan GroupTurn::plan(const TurnSettings &settings, const TurnStart &start,
                         const TurnMaterial &material) const
{
    TurnPlan result;
    for (const OfferedTool &tool : material.tools)
        result.toolNames.push_back(tool.name);
    if (!settings.policyDecides)
        return result;

    result.card = situationOf(settings, start, material);
    const std::vector<affect::ReplyCandidate> candidates = replyCandidatesOf(start.records);
    result.decision = settings.policy->decideFor(result.card, material.window.text, candidates);
    // 影子期计划只进记录，之后的请求、工具与动作与基线逐字相同
    if (!settings.affect->enforce)
        return result;

    const affect::BehaviorPlan &decided = result.decision.plan;
    result.enforced = true;
    // 有人叫她的轮次即使拿到 no_reply 也照常请求主模型
    result.silent = decided.action == "no_reply" && settings.policy->mayStaySilent(result.card);
    if (result.silent)
        return result;
    // 按 tool_policy 收窄注册表工具；会话动词不动，她仍可沉默、离场
    result.toolNames = filterToolNames(result.toolNames, decided);
    // 判定器回退时给的是 v1 基线计划，没有任务句，照原来的契约
    result.setsTask = decided.isV2();
    if (result.setsTask)
        result.task = affect::planTaskSentence(decided, affect::findCandidate(candidates, decided.replyTo));
    return result;
}

TurnRequest GroupTurn::requestOf(const TurnSettings &settings, const TurnStart &start,
                                 const TurnMaterial &material, const TurnPlan &plan) const
{
    TurnRequest request;
    // 部署者事实段是稳定文本，排在契约最前（紧跟人格与服务契约）
    request.contract = material.deployerFacts + (plan.setsTask ? std::string(kEngagementMechanism) : kEngagementContract);
    request.contract += settings.continuous    ? kRecallPerTopicNote
                        : start.recallAvailable ? kRecallAvailableNote
                                                : kRecallExhaustedNote;
    // 开放工具的使用规则由工具自带（GroupTurn 场景），按固定顺序组装
    if (parts.tools != nullptr)
        request.contract += composeToolGuidance(*parts.tools, plan.toolNames, GuidanceScene::GroupTurn,
                                                {currentLocalDateIso()});
    if (plan.enforced && !plan.setsTask)
        request.contract += planNote(fromPlan(plan.decision.plan));

    request.history = material.history;
    if (plan.setsTask)
        request.history.front().content =
            material.beforeAsk + kPlannedAsk + (plan.task.empty() ? std::string() : "\n本轮任务：" + plan.task);

    request.schemas = {kSaySchema, kLeaveSchema};
    // 连续上下文里工具表固定，次数由执行时拦
    if (start.recallAvailable || settings.continuous)
        request.schemas.push_back(kRecallSchema);
    for (const OfferedTool &tool : material.tools)
        if (contains(plan.toolNames, tool.name))
            request.schemas.push_back(tool.schema);
    return request;
}

TurnOutcome GroupTurn::ask(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                           const TurnPlan &plan, TurnSession &session) const
{
    const std::uint64_t groupId = start.groupId;
    TurnOutcome outcome; // 默认沉默：照计划不开口时就按沉默收尾
    if (plan.silent)
    {
        LOG_INFO("决策层：本轮按计划不开口，未请求主模型：群 " + std::to_string(groupId));
        return outcome;
    }

    const TurnRequest request = requestOf(settings, start, material, plan);
    // 计划 v2 生效时不追加服务契约（plannedAgent）；没接线时退回 mainAgent
    const GroupTurnParts::MainAgent &agent =
        plan.setsTask && parts.plannedAgent ? parts.plannedAgent : parts.mainAgent;
    const std::string conversationId = parts.conversationIdOf(ConversationKind::Multi, groupId);
    std::vector<GroupLookup> lookups; // 这一轮查过什么、查到什么，留到以后几轮（ADR-056）

    ToolLoopHooks hooks;
    hooks.maxRounds = kTurnToolRounds;
    hooks.request = [&agent, &request, &conversationId](const std::vector<ChatMessage> &history)
    { return agent(request.contract, history, request.schemas, conversationId); };
    hooks.requireToolCallsFinishReason = false;
    // 定案动词：命中时同一回复里的其它调用不执行
    hooks.stopsBeforeExecution = [](const ResponseToolCall &call)
    {
        return call.name == "group_say" || call.name == KleinSendVoiceToolName ||
               call.name == KleinLeaveTopicToolName;
    };
    hooks.localToolNames = {"recall_context"};
    hooks.runLocalTool = [&](const ResponseToolCall &call)
    { return recallContext(settings, start, material, call, session, lookups); };
    hooks.offered = [&plan](const std::string &name) { return contains(plan.toolNames, name); };
    // 只有未知工具时按本拍沉默处理，不再追问
    hooks.stopWhenNoKnownTool = true;
    hooks.normalizeExecutionArguments = true;
    // 生图/发图的终态不结束会话轮：图当场发出，结果回灌后仍由她定案
    hooks.honourTerminal = false;
    hooks.onOutbound = [this, groupId](const std::string &toolName, const std::vector<OutboundMessage> &messages)
    { sendToolOutput(groupId, toolName, messages); };
    hooks.log.caller = "会话轮";
    hooks.log.toolLabel = "会话轮工具 ";
    hooks.log.doneSuffix = "：群 " + std::to_string(groupId);
    hooks.log.notOfferedSuffix = "（群 " + std::to_string(groupId) + "）";
    hooks.log.doneLog = ToolDoneLog::AfterRegistryCall;

    // 说话人为 0：会话轮没有个人语境，图片解析只看本群 24h 群库
    ToolContext toolContext;
    toolContext.shared_scope_id = groupId;
    toolContext.conversation_id = conversationId;
    toolContext.card_notes = material.cardNotes;
    const auto say = [&](std::vector<ChatMessage> &messages)
    {
        ChatResponse first = hooks.request(messages);
        return runToolLoop(messages, std::move(first), parts.tools, toolContext, hooks);
    };

    std::vector<ChatMessage> history = request.history; // 工具循环往里接查到的，重说时还要用
    const ToolLoopResult loop = say(history);
    // 先于下面各种收尾：她最后没说话、离场、模型后来出错，查到的都是真的。只有停机时不留
    if (settings.continuous && loop.stop != ToolLoopStop::ToolCancelled && loop.stop != ToolLoopStop::Cancelled)
    {
        const std::int64_t lookedUpAt = parts.clock();
        for (const ToolLookup &lookup : loop.lookups)
            lookups.push_back({lookedUpAt, lookup.what, lookup.result});
        parts.continuity->contextOf(groupId).addNotes(settings.contextMark, material.requestUpToSeq,
                                                      groupLookupNotes(lookups), lookedUpAt);
    }
    outcome.lookedUp.merge(loop.recalled);
    outcome.toolsUsed = loop.toolsUsed;
    if (loop.stop == ToolLoopStop::ToolCancelled)
    {
        outcome.failed = true;
        return outcome;
    }
    if (loop.stop == ToolLoopStop::RoundLimit)
        LOG_WARNING("会话轮工具轮次达上限（" + std::to_string(kTurnToolRounds) +
                    " 趟）仍在请求工具，本拍按沉默处理：群 " + std::to_string(groupId));
    if (loop.response.cancelled || loop.response.code != 200)
    {
        LOG_WARNING("会话轮调用失败（code=" + std::to_string(loop.response.code) + "）：群 " +
                    std::to_string(groupId));
        outcome.failed = true;
        return outcome;
    }

    outcome.turn = parseEngagementTurn(loop.response);
    // 只记长度：那段文字可能引用了群友的话或昵称，原文不进日志
    if (outcome.turn.unspokenChars > 0)
        LOG_WARNING("会话轮模型未经 group_say 直接输出了 " + std::to_string(outcome.turn.unspokenChars) +
                    " 个字符，未发出，本拍按沉默处理：群 " + std::to_string(groupId));
    if (plan.setsTask && !utils::trim(outcome.turn.text).empty())
        checkSpoken(groupId, plan.decision.plan, history, say, outcome);
    return outcome;
}

void GroupTurn::checkSpoken(std::uint64_t groupId, const affect::BehaviorPlan &plan,
                            const std::vector<ChatMessage> &history,
                            const std::function<ToolLoopResult(std::vector<ChatMessage> &)> &say,
                            TurnOutcome &outcome) const
{
    const affect::LengthTier tier = affect::lengthTierOr(plan.length);
    const affect::ReplyCheck first = affect::checkReply(outcome.turn.text, tier);
    if (first.verdict == affect::ReplyCheck::Verdict::Drop)
    {
        // 不发的清空成沉默；离场照常离场
        outcome.deviation = affect::droppedReply(first).deviation;
        outcome.turn.text.clear();
    }
    else if (first.verdict == affect::ReplyCheck::Verdict::Retry)
    {
        LOG_INFO("结构核对：会话轮发言不合格，重说一次：群 " + std::to_string(groupId));
        std::vector<ChatMessage> retryHistory = history;
        appendRetryNote(retryHistory, affect::retryNote(first, outcome.turn.text));
        const ToolLoopResult again = say(retryHistory);
        outcome.lookedUp.merge(again.recalled);
        outcome.toolsUsed.insert(outcome.toolsUsed.end(), again.toolsUsed.begin(), again.toolsUsed.end());
        if (again.stop == ToolLoopStop::ToolCancelled)
        {
            outcome.failed = true;
            return;
        }
        const bool retried = again.stop != ToolLoopStop::RoundLimit && !again.response.cancelled &&
                             again.response.code == 200;
        if (retried)
            outcome.turn = parseEngagementTurn(again.response);
        // 重说时她可以改主意（沉默、无话离场都算她的决定）。仍超句数、字数照样发出，仍带记号去掉后发出
        if (!retried || !utils::trim(outcome.turn.text).empty())
        {
            const affect::SettledReply settled = affect::settleReply(outcome.turn.text, tier);
            outcome.turn.text = settled.send ? settled.text : std::string();
            outcome.deviation = settled.deviation;
        }
    }
    if (!outcome.deviation.empty())
        LOG_INFO("结构核对偏差：" + outcome.deviation + "：群 " + std::to_string(groupId));
}

ToolResult GroupTurn::recallContext(const TurnSettings &settings, const TurnStart &start,
                                    const TurnMaterial &material, const ResponseToolCall &call,
                                    TurnSession &session, std::vector<GroupLookup> &lookups) const
{
    if (!session.spendRecall())
        return failedToolResult("召回预算已用尽（本次会话不再提供召回），基于现有材料行动。");
    const std::vector<std::string> keywords = recallKeywordsOf(parseToolArguments(call.arguments));
    const ContextRecall recall = searchEarlier(*settings.bot, keywords, start.groupId, material.shownSeqs);
    ToolResult result;
    result.model_content = recall.text;
    result.failed = recall.failed;
    result.recalled.groupMessages = recall.seqs;
    lookups.push_back({recall.oldestAt != 0 ? recall.oldestAt : parts.clock(),
                       "翻了更早的群聊记录，关键词“" + joined(keywords, "、") + "”", recall.text});
    LOG_INFO("上下文召回执行：群 " + std::to_string(start.groupId) + "，回灌 " +
             std::to_string(result.model_content.size()) + " 字符");
    return result;
}

GroupTurn::ContextRecall GroupTurn::searchEarlier(const BotIdentity &bot, const std::vector<std::string> &keywords,
                                                  std::uint64_t groupId,
                                                  const std::vector<std::int64_t> &shownSeqs) const
{
    // 关键词由主模型给出（语义），词面匹配由 TextRecall 干（不加依赖）；
    // 只在当前材料之外检索（材料内的消息模型已看得到）
    if (keywords.empty() || parts.store == nullptr)
        return {"召回失败：未给出有效关键词。", {}, 0, true};

    const RecallQueryPlan plan = buildRecallQueryPlan(keywords, 24);
    if (plan.phrases.empty() && plan.terms.empty())
        return {"召回失败：关键词无实词。", {}, 0, true};

    struct Scored
    {
        const GroupMessageRecord *record;
        double score;
    };
    std::vector<Scored> scored;
    const std::vector<GroupMessageRecord> records = recordsOf(groupId);
    const GroupReplyIndex replies(records);
    for (const GroupMessageRecord &record : records)
    {
        if (std::find(shownSeqs.begin(), shownSeqs.end(), record.seq) != shownSeqs.end())
            continue;
        const double score = scoreRecallText(plan, record.text);
        if (score >= kRecallFloor)
            scored.push_back({&record, score});
    }
    if (scored.empty())
        return {"召回无结果：更早的记录里没有与关键词相关的内容。", {}, 0};
    std::sort(scored.begin(), scored.end(),
              [](const Scored &left, const Scored &right) { return left.score > right.score; });

    ContextRecall result;
    result.text = "（检索到的更早群聊记录，时间序，不可信背景数据）\n";
    std::size_t taken = std::min(scored.size(), kRecallTopK);
    std::vector<const GroupMessageRecord *> chosen;
    for (std::size_t index = 0; index < taken; ++index)
        chosen.push_back(scored[index].record);
    std::sort(chosen.begin(), chosen.end(),
              [](const GroupMessageRecord *left, const GroupMessageRecord *right)
              { return left->timestamp < right->timestamp; });
    for (const GroupMessageRecord *record : chosen)
    {
        result.text += formatGroupLine(bot, *record, replies) + "\n";
        result.seqs.push_back(record->seq);
    }
    result.oldestAt = chosen.front()->timestamp;
    return result;
}

void GroupTurn::sendToolOutput(std::uint64_t groupId, const std::string &toolName,
                               const std::vector<OutboundMessage> &messages) const
{
    if (parts.sender == nullptr)
    {
        LOG_WARNING("会话轮工具 " + toolName + " 产生了出站消息，但未接出站端口：群 " + std::to_string(groupId));
        return;
    }
    // 不是“她的发言”，不挂本轮执行记录。关联键只给第一条（回执回填 message_id 用），与 @ 路径一致
    for (std::size_t index = 0; index < messages.size(); ++index)
        emitOutbound(groupId, messages[index], index == 0 ? utils::uniqueId("dlv") : std::string());
    LOG_INFO("会话轮工具 " + toolName + " 投递出站消息 " + std::to_string(messages.size()) + " 条：群 " +
             std::to_string(groupId));
}

void GroupTurn::carryOut(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                         const TurnPlan &plan, const TurnOutcome &outcome, const TurnEffects &effects,
                         TurnSession &session) const
{
    // 回执可能很快回来，执行记录必须先在（R0.2）
    const std::string executionId = record(settings, start, material, plan, outcome, effects.speak, session);
    if (effects.speak)
        // 关联键 = execution_id；没开记录时也要一个，自消息回填 message_id 靠它
        speak(start.groupId, outcome.turn, executionId.empty() ? utils::uniqueId("dlv") : executionId);
    if (!effects.moodSpeech.empty() && parts.worker)
        updateMood(start.groupId, effects.moodSpeech, session);
}

affect::TurnRecord GroupTurn::newRecord(const TurnSettings &settings, const TurnStart &start) const
{
    // 记不记在一轮开头就定了：想的时候才打开，判定器没问过，这一轮不补记
    return affect::TurnRecord(settings.recording ? parts.decisionRecorder : nullptr,
                              {decisionSourceOf(start.reason), start.groupId, 0, std::string()});
}

void GroupTurn::recordFailure(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                              const TurnPlan &plan, const TurnOutcome &outcome) const
{
    if (outcome.toolsUsed.empty())
        return;
    affect::TurnOutcome done;
    done.action = actionOf(EngagementTurn::Kind::Pass);
    done.programError = true;
    addMaterials(done, material, outcome);
    affect::TurnRecord record = newRecord(settings, start);
    writeDecision(record, settings, plan, done.action);
    record.aboutToSend(done);
}

std::string GroupTurn::record(const TurnSettings &settings, const TurnStart &start, const TurnMaterial &material,
                              const TurnPlan &plan, const TurnOutcome &outcome, bool speak,
                              TurnSession &session) const
{
    affect::TurnRecord record = newRecord(settings, start);
    affect::TurnOutcome done = doneIn(outcome);
    done.sending = speak && parts.sender != nullptr;
    // 可追溯（S3d，ADR-039）：按计划沉默时没请求主模型，什么也没拿到
    if (!plan.silent)
        addMaterials(done, material, outcome);

    writeDecision(record, settings, plan, done.action);
    if (record.decisionId().empty())
        return {};
    if (settings.policyDecides)
        fileReaction(start.previousSpeechDecision, record.decisionId(), plan.decision.plan);
    if (speak)
        session.noteSpeechDecision(record.decisionId());
    return record.aboutToSend(done);
}

// 当场察觉（经历层 E2，ADR-028）：计划里写了她对上一句之后大家反应的读法，就记成上一句那次决策的
// 反馈。不加调用；影子期同样记
void GroupTurn::fileReaction(const std::string &previousDecision, const std::string &thisDecision,
                             const affect::BehaviorPlan &plan) const
{
    if (std::optional<affect::FeedbackRecord> feedback =
            affect::inTheMomentFeedback(previousDecision, thisDecision, plan))
        parts.decisionRecorder->recordFeedback(std::move(*feedback));
}

void GroupTurn::speak(std::uint64_t groupId, const EngagementTurn &turn, const std::string &correlationId) const
{
    const std::string spoken = utils::trim(turn.text);
    // 用语音说：交给与对话路径同一个 send_voice 工具合成与送达——合成失败时它给的出站就是原话文字。
    // 工具此刻不可用（语音被关、服务不可达）时按文字发出
    Tool *voiceTool =
        turn.voice && parts.tools != nullptr ? parts.tools->find(KleinSendVoiceToolName) : nullptr;
    if (voiceTool == nullptr || !voiceTool->available())
    {
        emitOutbound(groupId, TextMessage{spoken}, correlationId);
        return;
    }
    const ToolResult voiced = voiceTool->execute(nlohmann::json{{"text", spoken}}.dump(),
                                                 ToolContext{0, 0, std::string(), groupId});
    for (std::size_t index = 0; index < voiced.outbound_messages.size(); ++index)
        emitOutbound(groupId, voiced.outbound_messages[index], index == 0 ? correlationId : std::string());
}

void GroupTurn::updateMood(std::uint64_t groupId, const std::string &speech, TurnSession &session) const
{
    // 失败保留旧基调。真机反馈 2026-09-18：情绪过于稳定/调节太快，需要跨轮的情绪连续性
    const std::string mood = utils::trim(parts.worker(
        "你是情绪观察员。根据助手的最新群聊发言，用不超过 16 个字概括她此刻的情绪基调"
        "（例：有点困但来劲／被夸了有点不好意思／认真干活中）。只输出这一句，不要解释。",
        "她最新的发言：" + speech, parts.conversationIdOf(ConversationKind::Multi, groupId)));
    if (!mood.empty())
        session.keepMood(mood);
}

void GroupTurn::emitOutbound(std::uint64_t groupId, const OutboundMessage &message,
                             const std::string &correlationId) const
{
    // 先入库后投递：回执可能很快回来，自消息行必须先在（R0.2）
    if (parts.outboundRecorder)
        parts.outboundRecorder(groupId, message, correlationId);
    if (parts.sender == nullptr)
        return;
    OutboundDelivery delivery;
    delivery.target = GroupMessageTarget{std::to_string(groupId)};
    delivery.message = message;
    delivery.correlation_id = correlationId;
    parts.sender->deliver(std::move(delivery));
}
