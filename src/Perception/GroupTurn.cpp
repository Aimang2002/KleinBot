#include "GroupTurn.h"
#include "../Affect/BaselinePolicy.h"
#include "../Affect/DecisionRecord.h"
#include "../Affect/DecisionRecorder.h"
#include "../Affect/FactsCard.h"
#include "../Affect/InTheMoment.h"
#include "../Affect/PlanTask.h"
#include "../Affect/ReplyCheck.h"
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

const char *const kRecallUsedLine = "（这个话题的上下文召回机会已经用掉了，基于现有材料判断。）";
const char *const kRecallAgainLine = "（换了话题，又有 1 次上下文召回机会。）";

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
