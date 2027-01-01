#include "AtReplyDump.h"

#include "ReplyStage.h"

#include "Affect/AffectOptions.h"
#include "Affect/FactsCard.h"
#include "Message/ConversationReach.h"
#include "Message/Message.h"
#include "Perception/EngagementService.h"
#include "Perception/GroupContextService.h"
#include "Perception/GroupContextStore.h"
#include "Perception/GroupContinuity.h"
#include "Perception/GroupListService.h"
#include "Perception/PerceptionChannel.h"
#include "Port/JoinedGroupsPort.h"
#include "Protocol/OneBot/OneBotEventTranslator.h"

#include <memory>
#include <vector>

namespace replay
{
namespace
{
using nlohmann::json;

// 导出不连协议端：拿不到群列表
class OfflineJoinedGroups final : public JoinedGroupsPort
{
public:
    std::optional<std::vector<JoinedGroup>> fetch() override { return std::nullopt; }
    std::string avatarUrl(std::uint64_t) const override { return {}; }
};

// @ 她时说的这一句。只发一个 @ 时是空串，但要写出来，免得漏写了看不出
std::string atTextOf(const json &at)
{
    const auto found = at.find("text");
    if (found == at.end() || !found->is_string())
        throw DumpError("at 要有 text；只发了一个 @ 时写空串");
    return found->get<std::string>();
}

// 与组合根同样的接法：群卡存在长期记忆的事实表里
GroupCardBackend groupCardBackend(MemoryService &memory)
{
    GroupCardBackend backend;
    backend.enabled = [&memory] { return memory.isEnabled(); };
    backend.slots = [&memory](const std::string &subject, const std::string &prefix)
    { return memory.subjectSlots(kGroupCardOwner, subject, prefix); };
    backend.set = [&memory](const SubjectSlotWrite &write) { return memory.setSubjectSlot(kGroupCardOwner, write); };
    backend.clear = [&memory](const std::string &subject) { return memory.clearSubject(kGroupCardOwner, subject); };
    backend.generation = [&memory] { return memory.cardGeneration(); };
    backend.namesInUse = [&memory](const std::string &prefix)
    { return memory.predicatesInUse(kGroupCardOwner, "group:", prefix); };
    return backend;
}

InboundMessage groupMessage(std::uint64_t user, const std::string &nickname, const std::string &text,
                            std::int64_t timestamp)
{
    InboundMessage message;
    message.post_type = "message";
    message.message_type = "group";
    message.group_id = kSceneGroup;
    message.user_id = user;
    message.nickname = nickname;
    message.plain_text = text;
    message.raw_message = text;
    message.payload_size_bytes = text.size();
    message.message_timestamp = timestamp;
    return message;
}

// 群里先前说过的话：别人的经 observe 入库，她自己的经 recordOutbound 入库，都是线上的入口。
// now 是场景时钟的当前时刻，逐行拨到说话的时候，最后停在被 @ 那一刻。turn 是第几轮，只用来给没写编号的行编号
void replayGroupLines(const json &scene, std::int64_t triggerTime, std::int64_t &now,
                      GroupContextService &groupContext, PerceptionChannel &perception, std::size_t turn = 0)
{
    std::int64_t offset = kEarliestOffset;
    int index = 0;
    for (const json &line : listOf(scene, "lines"))
    {
        ++index;
        const std::string text = requiredText(line, "text", "lines 每一行");
        offset = offsetOf(line, offset, "lines 每一行");
        const std::int64_t saidAt = triggerTime + offset;
        now = saidAt; // recordOutbound 用当前时间记她说话的时刻
        if (line.value("self", false))
        {
            groupContext.recordOutbound(kSceneGroup, TextMessage{text});
            continue;
        }
        InboundMessage message =
            groupMessage(userOf(line), requiredText(line, "nickname", "lines 里别人说的每一行"), text, saidAt);
        message.message_id_raw = textOf(line, "id", "line-" + (turn == 0 ? std::string() : std::to_string(turn) + "-") + std::to_string(index));
        message.reply_to_message_id_raw = textOf(line, "reply_to");
        const bool mentionsBot = line.value("mentions_bot", false);
        if (mentionsBot)
            message.mentioned_ids.push_back(kSceneBot);
        groupContext.observe(message);
        perception.observe(message);
    }
    now = triggerTime;
}

// 每一轮离上一轮多久
std::int64_t secondsAfterPrevious(const json &turn)
{
    const auto found = turn.find("after");
    if (found == turn.end() || !found->is_number_integer() || found->get<std::int64_t>() <= 0)
        throw DumpError("later_turns 的每一轮都要有正整数 after（离上一轮多少秒）");
    return found->get<std::int64_t>();
}

json dumpWith(const json &scene, const std::string &workDir, bool splitConversations, bool continuous)
{
    ReplyStage stage(scene, workDir, splitConversations);
    const json at = scene.value("at", json::object());
    const Live<BotIdentity> &identity = stage.identity;
    PersonCards &personCards = stage.personCards;
    ChatService &chat = stage.chat;
    const WallClock &clock = stage.clock;
    std::int64_t &now = stage.now;

    // ---- 卡片与部署者事实 ----
    GroupCards groupCards(groupCardBackend(stage.memory));
    writeGroupCard(scene, groupCards);
    const affect::DeployerFacts facts(stage.files.facts);

    // ---- 群这一侧 ----
    OfflineJoinedGroups joinedGroups;
    GroupListService groupList(stage.files.db, joinedGroups);
    groupList.setFeatureEnabled(true);
    groupList.setMonitored(kSceneGroup, scene.value("group_monitored", true));
    GroupContextStore groupStore(stage.files.db);
    PerceptionChannel perception(&groupList, clock);
    GroupContextService groupContext(&groupList, identity, &groupStore, nullptr, clock);
    bool groupSummaryNeeded = false;
    groupContext.setSummarizer(
        [&groupSummaryNeeded](const std::string &, const std::string &, std::uint64_t)
        {
            groupSummaryNeeded = true;
            return std::string{};
        });

    // ---- 入口 ----
    const Live<AffectOptions> affectOptions{AffectOptions{true}}; // 开着、影子期：与线上一致
    Message message(stage.sessions, chat, stage.sender, stage.images, stage.commands, stage.liveMessage,
                    affectOptions, nullptr, &perception, &groupContext, nullptr, nullptr, nullptr, &facts, nullptr,
                    clock, splitConversations);
    message.setConversationIdOf(conversationIdOf);
    message.setConversationKindOf(onebot::conversationKindOf);
    message.setPersonCards(&personCards);
    message.setGroupCards(&groupCards);

    // ---- 连续上下文：被 @ 与主动接话用同一个，接法同组合根 ----
    GroupContinuity continuity(groupStore);
    const DigestWorker noDigest = [](const std::string &, const std::string &, const std::string &) { return std::string{}; };
    EngagementService engagement(identity, &groupStore, affectOptions, &stage.sender, clock, &continuity);
    if (continuous)
    {
        message.setContinuity(&continuity, identity, noDigest);
        groupContext.setEngagement(&engagement);
        engagement.setPersonCards(&personCards);
        engagement.setGroupCards(&groupCards);
        engagement.setDeployerFacts(&facts);
        engagement.setCardNotesOf([](std::uint64_t group)
                                  { return cardNotesForOthers(onebot::conversationKindOf,
                                                              conversationIdOf(ConversationKind::Multi, group)); });
        engagement.setSubmitTurn([](std::uint64_t) { return true; });
        engagement.setWorker(noDigest);
        engagement.setMainAgent([&chat, manager = stage.messageOptions.bot.managerId](const std::string &systemNote,
                                                                const std::vector<ChatMessage> &history,
                                                                const std::vector<std::string> &toolSchemas,
                                                                const std::string &)
                                { return chat.requestInCharacter(manager, systemNote, history, toolSchemas); });
    }

    // ---- 群里先说着话，然后有人 @ 她：入库、过滤、处理的顺序与 main.cpp 的 workingThread 相同 ----
    const auto askHer = [&](const json &who, const json &what, const std::string &defaultId)
    {
        InboundMessage trigger = groupMessage(userOf(who), requiredText(who, "nickname", "asker"), atTextOf(what), now);
        trigger.message_id_raw = textOf(what, "id", defaultId);
        trigger.reply_to_message_id_raw = textOf(what, "reply_to");
        trigger.mentioned_ids.push_back(kSceneBot);
        if (!message.messageFilter(trigger))
            throw DumpError("这一句没有通过消息过滤");
        groupContext.observe(trigger);
        perception.observe(trigger);
        message.handleMessage(trigger);
    };
    replayGroupLines(scene, stage.triggerTime, now, groupContext, perception);
    askHer(stage.asker, at, "at-trigger");

    if (continuous)
    {
        json turns = json::array();
        json lastAt;     // 上一次被 @ 的请求
        json lastJoined; // 上一次主动接话的请求
        const auto collect = [&](const std::string &turnTrigger)
        {
            if (stage.captured.size() != turns.size() + 1)
                throw DumpError("第 " + std::to_string(turns.size() + 1) + " 轮没有正好产生一次请求");
            json turn = requestJson(stage.captured.back().request);
            json &last = turnTrigger == "at" ? lastAt : lastJoined;
            turn["trigger"] = turnTrigger;
            turn["continues_same_kind"] = !last.is_null() && continues(last, turn);
            last = turn;
            turns.push_back(std::move(turn));
        };
        collect("at");
        for (const json &later : listOf(scene, "later_turns"))
        {
            const std::string laterTrigger = textOf(later, "trigger");
            if (laterTrigger != "at" && laterTrigger != "join")
                throw DumpError("later_turns 的 trigger 只能是 at / join");
            replayGroupLines(later, now + secondsAfterPrevious(later), now, groupContext, perception, turns.size());
            if (laterTrigger == "at")
                askHer(later.value("asker", json::object()), later.value("at", json::object()),
                       "at-trigger-" + std::to_string(turns.size()));
            else
            {
                engagement.onAtActivated(kSceneGroup, {}); // 会话早已在跟，和会话轮导出同一种做法
                engagement.runTurn(kSceneGroup);
            }
            collect(laterTrigger);
        }
        return json{{"scene_id", stage.sceneId},
                    {"kind", "at_reply_continuous"},
                    {"turns", turns},
                    {"notes",
                     {"每一轮只导出第一次发给主模型的请求；模型没有真的回答，她说过的话写成场景里 self 的行",
                      "被 @ 的几轮只接了 recall_conversation 与 read_person_card，主动接话的几轮只有会话轮自己的动词",
                      "认识账本、判定器没有接；导出不调模型，长到要收摘要时按“摘要没做成”处理",
                      "采样参数是代码默认值，线上的以配置为准"}}};
    }
    if (groupSummaryNeeded)
        throw DumpError("群聊材料长到要先压成摘要，导出还不支持：把 lines 写短一些");
    // 拆分打开后群里不读提问者的个人会话
    return stage.firstRequest(
        "at_reply", !splitConversations,
        {"只导出第一次发给主模型的请求；模型没有真的回答，之后的工具轮与落库的回答不在里面",
         splitConversations ? "注册表里的工具只接了 recall_conversation 与 read_person_card，其余的定义与使用说明没有接"
                            : "注册表里的工具只接了 recall_conversation，其余的定义与使用说明没有接",
         "认识账本没有接，她学来的认识不在请求里",
         "判定器没有接（线上是影子期，不影响请求）；话题会话没有接（它不改这条路的请求）",
         splitConversations
             ? "按会话拆分打开装配：history、由它整理出的 memories、人物卡上的称呼与备注按 venue 记了来源，个人会话不进请求"
             : "history 的 venue 只留在场景文件里：现在的代码不区分场合，全部当成提问者的个人会话",
         "历史存活时间与采样参数是代码默认值，线上的以配置为准"});
}
} // namespace

json dumpAtReplyScene(const json &scene, const std::string &workDir, bool splitConversations)
{
    return dumpWith(scene, workDir, splitConversations, false);
}

json dumpContinuousAtReplyScene(const json &scene, const std::string &workDir)
{
    return dumpWith(scene, workDir, true, true);
}
} // namespace replay
