#include "AtReplyDump.h"

#include "ReplayParts.h"

#include "Affect/AffectOptions.h"
#include "Affect/FactsCard.h"
#include "Asset/ImageAssetStore.h"
#include "ChatService/ChatService.h"
#include "Command/CommandRegistry.h"
#include "Memory/MemoryService.h"
#include "Memory/MemoryStore.h"
#include "Message/ConversationReach.h"
#include "Message/Message.h"
#include "ModelApiCaller/Dock.hpp"
#include "Network/OneBotApiChannel.h"
#include "Perception/EngagementService.h"
#include "Perception/GroupContextService.h"
#include "Perception/GroupContextStore.h"
#include "Perception/GroupContinuity.h"
#include "Perception/GroupListService.h"
#include "Perception/PerceptionChannel.h"
#include "Perception/PerceptionStore.h"
#include "Persistence/ConversationStore.h"
#include "Port/BotIdentity.h"
#include "Protocol/OneBot/OneBotEventTranslator.h"
#include "Tool/ReadPersonCardTool.h"
#include "Tool/RecallConversationTool.h"
#include "Tool/ToolRegistry.h"
#include "UserSession/UserSessionService.h"
#include "utils/Live.h"
#include "utils/WallClock.h"

#include <memory>
#include <vector>

namespace replay
{
namespace
{
using nlohmann::json;

constexpr std::int64_t kSecondsPerDay = 86400;
constexpr std::int64_t kDefaultClock = 20 * 3600; // sceneBaseTime() 就是当天 20:00
constexpr const char *kDefaultModel = "replay-model";

// 群列表服务要一个协议端通道；导出不连协议端
class OfflineApiChannel final : public OneBotApiChannel
{
public:
    OneBotApiResult call(const std::string &, json, std::chrono::milliseconds) override { return {}; }
};

// 场景里可以不写的数组：没写就当空数组
json listOf(const json &object, const char *key)
{
    const auto found = object.find(key);
    if (found == object.end())
        return json::array();
    if (!found->is_array())
        throw DumpError(std::string("字段 ") + key + " 要是数组");
    return *found;
}

std::string requiredText(const json &object, const char *key, const std::string &where)
{
    const std::string text = textOf(object, key);
    if (text.empty())
        throw DumpError(where + " 要有非空的 " + key);
    return text;
}

// @ 她时说的这一句。只发一个 @ 时是空串，但要写出来，免得漏写了看不出
std::string atTextOf(const json &at)
{
    const auto found = at.find("text");
    if (found == at.end() || !found->is_string())
        throw DumpError("at 要有 text；只发了一个 @ 时写空串");
    return found->get<std::string>();
}

// ts 是相对“她被 @ 那一刻”的秒数，所以不能大于 0；同一个数组里从早到晚排
std::int64_t offsetOf(const json &row, std::int64_t previous, const std::string &where)
{
    const auto found = row.find("ts");
    if (found == row.end() || !found->is_number_integer())
        throw DumpError(where + " 要有整数 ts");
    const std::int64_t offset = found->get<std::int64_t>();
    if (offset > 0 || offset < previous)
        throw DumpError(where + " 的 ts 要不大于 0，并且从早到晚排");
    return offset;
}

constexpr std::int64_t kEarliestOffset = INT64_MIN;

std::int64_t triggerTimeOf(const json &scene)
{
    const auto found = scene.find("end_clock");
    if (found == scene.end())
        return sceneBaseTime();
    if (!found->is_number_integer() || found->get<std::int64_t>() < 0 ||
        found->get<std::int64_t>() >= kSecondsPerDay)
        throw DumpError("end_clock 要是 0 到 86399 之间的整数（当天第几秒）");
    return sceneBaseTime() - kDefaultClock + found->get<std::int64_t>();
}

// 会话标识的写法与线上相同
std::string conversationIdOf(ConversationKind kind, std::uint64_t number)
{
    return number == 0 ? std::string() : onebot::conversationId({kind, number});
}

// 这一行是和 person 在哪个会话里说的，随行存进库；拆分关着时它不影响请求
std::string originOf(const json &row, std::uint64_t person, const std::string &where)
{
    const std::string venue = textOf(row, "venue");
    const bool hasGroup = row.contains("group");
    if (venue == "private" && !hasGroup)
        return conversationIdOf(ConversationKind::Direct, person);
    if (venue == "group" && hasGroup && row.at("group").is_number_integer())
        return conversationIdOf(ConversationKind::Multi, row.at("group").get<std::uint64_t>());
    throw DumpError(where + " 的 venue 要是 private，或 group 再加 group（群号）");
}

// 人物卡上的一条是在哪记的；没标 venue 的当不知道，和线上的旧记录一样
std::string entryOriginOf(const json &entry, std::uint64_t person)
{
    return entry.contains("venue") ? originOf(entry, person, "names 与 notes 每一条") : std::string();
}

std::string historyTextOf(const json &row)
{
    const std::string text = requiredText(row, "text", "history 每一行");
    const auto found = row.find("repeat");
    if (found == row.end())
        return text;
    if (!found->is_number_integer() || found->get<int>() < 1)
        throw DumpError("repeat 要是正整数");
    std::string repeated;
    for (int count = found->get<int>(); count > 0; --count)
        repeated += text;
    return repeated;
}

struct SeededLine
{
    std::int64_t id = 0;
    std::string origin;
};

// 把提问者以前的会话行写进会话库；返回每一行的编号与来源，长期记忆的来源要用
std::vector<SeededLine> seedHistory(const json &scene, std::uint64_t asker, std::int64_t triggerTime,
                                      ConversationStore &conversations)
{
    std::vector<SeededLine> lines;
    std::int64_t offset = kEarliestOffset;
    for (const json &row : listOf(scene, "history"))
    {
        const std::string role = textOf(row, "role");
        if (role != "user" && role != "assistant")
            throw DumpError("history 的 role 只能是 user / assistant");
        const std::string origin = originOf(row, asker, "history 每一行");
        offset = offsetOf(row, offset, "history 每一行");
        const std::int64_t id = conversations.append(asker, role, historyTextOf(row),
                                                     static_cast<std::time_t>(triggerTime + offset), origin);
        lines.push_back({id, origin});
    }
    return lines;
}

void seedMemories(const json &scene, std::uint64_t asker, const std::vector<SeededLine> &history,
                  const std::string &dbPath, const WallClock &clock)
{
    MemoryStore store(dbPath, clock);
    int index = 0;
    for (const json &memory : listOf(scene, "memories"))
    {
        MemoryItem item;
        item.user_id = asker;
        item.memory_key = "scene_" + std::to_string(++index);
        item.memory_type = textOf(memory, "type", "preference");
        item.canonical_text = requiredText(memory, "text", "memories 每一条");
        item.search_text = textOf(memory, "search_text", item.canonical_text);
        item.importance = 0.8;
        item.confidence = 0.9;
        // source_line：这条记忆是从 history 的第几行（从 1 数）整理出来的
        const std::int64_t sourceLine = memory.value("source_line", std::int64_t{0});
        if (sourceLine < 0 || sourceLine > static_cast<std::int64_t>(history.size()))
            throw DumpError("memories 的 source_line 要指向 history 里的一行");
        if (sourceLine > 0)
        {
            const SeededLine &line = history[static_cast<std::size_t>(sourceLine - 1)];
            item.source_start_id = line.id;
            item.source_end_id = line.id;
            item.origin = line.origin;
        }
        if (const auto fact = memory.find("fact"); fact != memory.end())
        {
            item.subject_key = requiredText(*fact, "subject_key", "fact");
            item.subject_type = requiredText(*fact, "subject_type", "fact");
            item.subject_name = requiredText(*fact, "subject_name", "fact");
            item.predicate = requiredText(*fact, "predicate", "fact");
            item.value_text = requiredText(*fact, "value", "fact");
            for (const json &alias : listOf(*fact, "aliases"))
                item.subject_aliases.push_back(alias.get<std::string>());
        }
        store.upsert(item);
    }
}

// 与组合根同样的接法：两种卡片都存在长期记忆的事实表里
PersonCardBackend personCardBackend(MemoryService &memory)
{
    PersonCardBackend backend;
    backend.enabled = [&memory] { return memory.isEnabled(); };
    backend.slots = [&memory](std::uint64_t user) { return memory.cardSlots(user); };
    backend.set = [&memory](std::uint64_t user, const std::string &predicate, const std::string &value,
                            const std::string &canonical, std::int64_t source, const std::string &origin,
                            bool hasSourceRows)
    { return memory.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows); };
    backend.generation = [&memory] { return memory.cardGeneration(); };
    return backend;
}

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
        if (mentionsBot)
            perception.observeInteraction(message);
        else
            perception.observeMessage(message);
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
    if (!scene.is_object())
        throw DumpError("场景要是一个 JSON 对象");
    const std::string sceneId = requiredText(scene, "id", "场景");
    requiredText(scene, "pins", "场景");
    const json asker = scene.value("asker", json::object());
    const std::uint64_t askerId = userOf(asker);
    const json at = scene.value("at", json::object());
    const std::int64_t triggerTime = triggerTimeOf(scene);
    std::int64_t now = triggerTime;
    const WallClock clock = [&now] { return now; };

    MessageOptions messageOptions;
    BotIdentity &bot = messageOptions.bot;
    bot.id = kSceneBot;
    bot.managerId = kSceneManager;
    if (const auto found = scene.find("bot"); found != scene.end())
    {
        bot.name = textOf(*found, "name", bot.name);
        bot.aliases = textOf(*found, "aliases");
    }
    const Live<BotIdentity> identity{bot};
    const Live<MessageOptions> liveMessage{messageOptions};

    // ---- 库里已有的东西：先写好再起服务，和线上重启后读库是同一条路 ----
    const std::string dbPath = workDir + "/conversation.db";
    const std::string soulPath = workDir + "/soul.md";
    const std::string factsPath = workDir + "/facts.md";
    writeFile(soulPath, textOf(scene, "soul"));
    writeFile(factsPath, textOf(scene, "facts"));
    ConversationStore conversations(dbPath);
    const std::vector<SeededLine> history = seedHistory(scene, askerId, triggerTime, conversations);
    seedMemories(scene, askerId, history, dbPath, clock);
    if (const std::string persona = textOf(asker, "persona"); !persona.empty())
        conversations.savePersona(askerId, persona);

    // ---- 模型出口：只记录，不发出 ----
    const std::string askerModel = textOf(asker, "model");
    json modelNames = json::array({kDefaultModel});
    if (!askerModel.empty())
        modelNames.push_back(askerModel);
    const json model = {{"ModelName", modelNames},
                        {"api_key", "none"},
                        {"api_endpoint", "https://replay.invalid/chat"},
                        {"APIStandard", "Replay"}};
    const std::string modelsPath = workDir + "/models.json";
    writeFile(modelsPath, json{{"Models", json::array({model})}}.dump());
    ModelRegistry registry(modelsPath);
    const Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    std::vector<CapturedRequest> captured;
    dock.registerStandard("Replay", std::make_unique<RecordingPort>(&captured));

    // ---- 会话、长期记忆、对话 ----
    MemoryOptions memoryOptions;
    memoryOptions.model = kDefaultModel;
    const Live<MemoryOptions> liveMemory{memoryOptions};
    MemoryService memory(dbPath, conversations, dock, registry, liveMemory, {}, nullptr, conversationIdOf, clock,
                         splitConversations ? splitMemoryHandling(onebot::conversationKindOf) : MemoryHandling{});
    ChatOptions chatOptions;
    chatOptions.defaultModel = kDefaultModel;
    const Live<ChatOptions> liveChat{chatOptions};
    UserSessionService sessions(registry, conversations, identity, liveChat, soulPath, clock);
    if (!askerModel.empty())
        sessions.switchModel(askerId, askerModel);
    PersonCards personCards(personCardBackend(memory), identity);
    ToolRegistry tools;
    tools.registerTool(std::make_unique<RecallConversationTool>(memory));
    ChatService chat(dock, sessions, registry, tools, memory, liveChat, bot.managerId, clock);
    // 合并摘要的模型调用换成场景里写好的回答；要它合并的材料记下来一起导出，里面也有个人会话的原文
    const std::string digestAnswer = textOf(scene, "context_digest");
    json digestRequests = json::array();
    chat.setContextDigestWorker(
        [&digestRequests, &digestAnswer](const std::string &systemPrompt, const std::string &material, const std::string &)
        {
            digestRequests.push_back({{"system", systemPrompt}, {"user", material}});
            return digestAnswer;
        });

    // ---- 卡片与部署者事实 ----
    // 看卡片的工具接法同组合根：拆分打开时才注册
    if (splitConversations)
        tools.registerTool(std::make_unique<ReadPersonCardTool>(personCards));
    GroupCards groupCards(groupCardBackend(memory));
    writeGroupCard(scene, groupCards);
    for (const json &person : listOf(scene, "people"))
        writePersonCard(person, personCards, entryOriginOf);
    const affect::DeployerFacts facts(factsPath);

    // ---- 群这一侧 ----
    OfflineApiChannel api;
    GroupListService groupList(dbPath, api);
    groupList.setFeatureEnabled(true);
    groupList.setMonitored(kSceneGroup, scene.value("group_monitored", true));
    GroupContextStore groupStore(dbPath);
    PerceptionStore perceptionStore(dbPath);
    PerceptionChannel perception(&groupList, &perceptionStore, clock);
    GroupContextService groupContext(&groupList, identity, &groupStore, nullptr, clock);
    bool groupSummaryNeeded = false;
    groupContext.setSummarizer(
        [&groupSummaryNeeded](const std::string &, const std::string &, std::uint64_t)
        {
            groupSummaryNeeded = true;
            return std::string{};
        });

    // ---- 入口 ----
    NullSender sender;
    ImageAssetStore images(dbPath, workDir + "/images");
    CommandRegistry commands(bot.managerId);
    const Live<AffectOptions> affectOptions{AffectOptions{true}}; // 开着、影子期：与线上一致
    Message message(sessions, chat, sender, images, commands, liveMessage, affectOptions, nullptr, &perception,
                    &groupContext, nullptr, nullptr, nullptr, &facts, nullptr, clock, splitConversations);
    message.setConversationIdOf(conversationIdOf);
    message.setConversationKindOf(onebot::conversationKindOf);
    message.setPersonCards(&personCards);
    message.setGroupCards(&groupCards);

    // ---- 连续上下文：被 @ 与主动接话用同一个，接法同组合根 ----
    GroupContinuity continuity(groupStore);
    const DigestWorker noDigest = [](const std::string &, const std::string &, const std::string &) { return std::string{}; };
    EngagementService engagement(identity, &groupStore, affectOptions, &sender, clock, &continuity);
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
        engagement.setSubmitTurn([](std::uint64_t) {});
        engagement.setWorker(noDigest);
        engagement.setMainAgent([&chat, manager = bot.managerId](const std::string &systemNote,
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
        perception.observeInteraction(trigger);
        message.handleMessage(trigger);
    };
    replayGroupLines(scene, triggerTime, now, groupContext, perception);
    askHer(asker, at, "at-trigger");

    if (continuous)
    {
        json turns = json::array();
        json lastAt;     // 上一次被 @ 的请求
        json lastJoined; // 上一次主动接话的请求
        const auto collect = [&](const std::string &turnTrigger)
        {
            if (captured.size() != turns.size() + 1)
                throw DumpError("第 " + std::to_string(turns.size() + 1) + " 轮没有正好产生一次请求");
            json turn = requestJson(captured.back().request);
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
        memory.shutdown();
        return json{{"scene_id", sceneId},
                    {"kind", "at_reply_continuous"},
                    {"turns", turns},
                    {"notes",
                     {"每一轮只导出第一次发给主模型的请求；模型没有真的回答，她说过的话写成场景里 self 的行",
                      "被 @ 的几轮只接了 recall_conversation 与 read_person_card，主动接话的几轮只有会话轮自己的动词",
                      "认识账本、判定器没有接；导出不调模型，长到要收摘要时按“摘要没做成”处理",
                      "采样参数是代码默认值，线上的以配置为准"}}};
    }
    memory.shutdown();

    if (captured.empty())
        throw DumpError("这一句没有产生请求");
    if (groupSummaryNeeded)
        throw DumpError("群聊材料长到要先压成摘要，导出还不支持：把 lines 写短一些");
    if (splitConversations && !digestRequests.empty())
        throw DumpError("拆分打开后不该再合并个人会话的摘要");
    if (!splitConversations && digestRequests.empty() != digestAnswer.empty())
        throw DumpError(digestAnswer.empty() ? "历史长到触发了滚动摘要，场景要写 context_digest"
                                             : "写了 context_digest，但历史没有长到触发滚动摘要");
    const CapturedRequest &first = captured.front();
    return json{
        {"scene_id", sceneId},
        {"kind", "at_reply"},
        {"model", first.modelName},
        {"system", first.request.system_prompt},
        {"messages", messagesJson(first.request)},
        {"tools", toolsJson(first.request.tools)},
        {"sampling", samplingJson(first.request)},
        {"digest_requests", digestRequests},
        {"notes",
         {"只导出第一次发给主模型的请求；模型没有真的回答，之后的工具轮与落库的回答不在里面",
          splitConversations ? "注册表里的工具只接了 recall_conversation 与 read_person_card，其余的定义与使用说明没有接"
                             : "注册表里的工具只接了 recall_conversation，其余的定义与使用说明没有接",
          "认识账本没有接：它的对照分组按真实日期算，接了导出会随日期变",
          "判定器没有接（线上是影子期，不影响请求）；话题会话没有接（它不改这条路的请求）",
          splitConversations
              ? "按会话拆分打开装配：history、由它整理出的 memories、人物卡上的称呼与备注按 venue 记了来源，个人会话不进请求"
              : "history 的 venue 只留在场景文件里：现在的代码不区分场合，全部当成提问者的个人会话",
          "历史存活时间与采样参数是代码默认值，线上的以配置为准"}}};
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
