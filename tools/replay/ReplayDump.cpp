#include "ReplayDump.h"
#include "ReplayParts.h"

#include "Action/WebFetchAction.h"
#include "Action/WebSearchAction.h"
#include "Affect/AffectOptions.h"
#include "Affect/FactsCard.h"
#include "Affect/KnowledgeLedger.h"
#include "Port/BotIdentity.h"
#include "ChatService/ChatService.h"
#include "Memory/GroupCard.h"
#include "Memory/MemoryService.h"
#include "Memory/MemoryStore.h"
#include "Memory/PersonCard.h"
#include "ModelApiCaller/Dock.hpp"
#include "Perception/EngagementService.h"
#include "Perception/GroupContextStore.h"
#include "Perception/GroupContinuity.h"
#include "Persistence/ConversationStore.h"
#include "Port/OutboundDelivery.h"
#include "Port/ToolNames.h"
#include "Tool/ActionTool.h"
#include "Tool/ToolRegistry.h"
#include "UserSession/UserSessionService.h"
#include "utils/Live.h"

// 账本按指定强度种条目、群卡接记忆库：与测试用同一份，不复制
#include "../../tests/GroupCardFixture.h"
#include "../../tests/LegacyKnowledgeSeed.h"

#include <algorithm>
#include <ctime>
#include <memory>
#include <optional>
#include <vector>

namespace replay
{
namespace
{
using nlohmann::json;

// 只让真实 Action 提供定义与使用说明；误走到执行端也不能访问网络。
class OfflineSearchProvider final : public SearchProvider
{
public:
    SearchResponse search(const SearchRequest &) override
    {
        throw DumpError("离线导出不执行联网搜索");
    }
};

json requestJson(const ChatRequest &request)
{
    return {{"system", request.system_prompt},
            {"messages", messagesJson(request)},
            {"tools", toolsJson(request.tools)},
            {"sampling", samplingJson(request)}};
}

// 这一轮是不是原样接着上一轮：system 与工具表一字不差，消息以上一轮的全部消息开头
bool continues(const json &previous, const json &next)
{
    const json &before = previous.at("messages");
    const json &after = next.at("messages");
    return previous.at("system") == next.at("system") && previous.at("tools") == next.at("tools") &&
           before.size() <= after.size() && std::equal(before.begin(), before.end(), after.begin());
}
} // namespace

// 这一天对 kSceneGroup 的对照分组是“照常”（认识照常带），分组测试钉着这个结果
std::int64_t sceneBaseTime()
{
    std::tm local{};
    local.tm_year = 2026 - 1900;
    local.tm_mon = 11;
    local.tm_mday = 8;
    local.tm_hour = 20;
    local.tm_isdst = -1;
    return static_cast<std::int64_t>(std::mktime(&local));
}

json dumpScene(const json &scene, const std::string &workDir, DumpOptions options)
{
    if (!scene.is_object())
        throw DumpError("场景要是一个 JSON 对象");
    const std::string sceneId = textOf(scene, "id");
    if (sceneId.empty())
        throw DumpError("场景要有 id");
    const std::string trigger = textOf(scene, "trigger", "lull");
    if (trigger != "lull" && trigger != "mention" && trigger != "address")
        throw DumpError("trigger 只能是 lull / mention / address（cold_start 还没有支持）");
    const auto linesFound = scene.find("lines");
    if (linesFound == scene.end() || !linesFound->is_array() || linesFound->empty())
        throw DumpError("场景要有 lines（至少一行）");

    BotIdentity bot;
    bot.id = kSceneBot;
    bot.managerId = kSceneManager;
    if (const auto found = scene.find("bot"); found != scene.end() && found->is_object())
    {
        bot.name = textOf(*found, "name", bot.name);
        bot.aliases = textOf(*found, "aliases");
    }
    const Live<BotIdentity> identity{bot};
    // end_clock（可选）：最后一行落在当天的第几秒。真实对话导出的场景用它保住“几点钟说的”，
    // 日期仍是固定的那一天（对照分组不变）
    std::int64_t base = sceneBaseTime();
    if (const auto found = scene.find("end_clock"); found != scene.end())
    {
        if (!found->is_number_integer() || found->get<std::int64_t>() < 0 || found->get<std::int64_t>() > 86400 - 120)
            throw DumpError("end_clock 要是 0 到 86280 之间的整数（当天第几秒）");
        const json &lastLine = linesFound->back();
        const std::int64_t span = lastLine.is_object() ? lastLine.value("ts", std::int64_t{0}) : 0;
        base = base - 20 * 3600 + found->get<std::int64_t>() - span;
    }
    std::int64_t now = base;
    const std::function<std::int64_t()> clock = [&now] { return now; };

    // ---- 人格、事实：与线上一样从文件现读 ----
    const std::string soulPath = workDir + "/soul.md";
    const std::string factsPath = workDir + "/facts.md";
    writeFile(soulPath, textOf(scene, "soul"));
    writeFile(factsPath, textOf(scene, "facts"));
    const affect::DeployerFacts facts(factsPath);

    // ---- 主模型这一侧：真实的 ChatService，出口换成只记录的假件 ----
    const std::string conversationDb = workDir + "/conversation.db";
    const std::string modelsPath = workDir + "/models.json";
    writeFile(modelsPath, R"({"Models":[{"ModelName":["replay-model"],"api_key":"none",)"
                          R"("api_endpoint":"https://replay.invalid/chat","APIStandard":"Replay"}]})");
    ConversationStore conversations(conversationDb);
    ModelRegistry registry(modelsPath);
    const Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    std::vector<CapturedRequest> captured;
    dock.registerStandard("Replay", std::make_unique<RecordingPort>(&captured));
    MemoryOptions memoryOptions;
    memoryOptions.enabled = false; // 长期记忆服务不参与会话轮；卡片直接接记忆库
    memoryOptions.model = "replay-model";
    const Live<MemoryOptions> liveMemory{memoryOptions};
    MemoryService memory(conversationDb, conversations, dock, registry, liveMemory);
    ChatOptions chatOptions;
    chatOptions.defaultModel = "replay-model";
    const Live<ChatOptions> liveChat{chatOptions};
    UserSessionService sessions(registry, conversations, identity, liveChat, soulPath);
    const Live<WebSearchOptions> webSearchOptions{WebSearchOptions{true}};
    const Live<WebFetchOptions> webFetchOptions{WebFetchOptions{true}};
    OfflineSearchProvider webSearchProvider;
    WebSearchAction webSearchAction(webSearchProvider, webSearchOptions);
    WebFetchAction webFetchAction(webFetchOptions, nullptr,
                                 [](const std::string &) -> PageHttpResponse
                                 { throw DumpError("离线导出不执行网页抓取"); });
    ToolRegistry tools;
    if (options.webTools)
    {
        tools.registerTool(std::make_unique<ActionTool>(webSearchAction));
        tools.registerTool(std::make_unique<ActionTool>(webFetchAction));
    }
    ChatService chat(dock, sessions, registry, tools, memory, liveChat, bot.managerId);

    // ---- 群聊这一侧：真实的会话服务、账本、群卡、人物卡 ----
    GroupContextStore groups(conversationDb);
    affect::KnowledgeLedger ledger(conversationDb, clock);
    if (!ledger.open())
        throw DumpError("认识账本打不开");
    if (const auto found = scene.find("knowledge"); found != scene.end() && found->is_array())
    {
        int index = 0;
        for (const json &item : *found)
        {
            const std::string text = textOf(item, "text");
            if (text.empty())
                throw DumpError("knowledge 的每一条都要有 text");
            const bool teaching = item.value("teaching", false);
            const double strength = item.value("strength", teaching ? 1.0 : 0.6);
            // kind / here / user（可选）：线上还留着挂在群上、人上的旧条目，真实场景要原样带得进来
            const std::string kind = textOf(item, "kind", "habit");
            if (kind != "habit" && kind != "style" && kind != "group" && kind != "person")
                throw DumpError("knowledge 的 kind 只能是 habit / style / group / person");
            const std::uint64_t scopeGroup = item.value("here", kind == "group") ? kSceneGroup : 0;
            const std::uint64_t scopeUser = kind == "person" ? userOf(item) : 0;
            // 说话方式（ADR-044）只能是全局的；带不带由这一轮现场里群友说的话决定，种法与 habit 相同
            if (kind == "style" && (scopeGroup != 0 || scopeUser != 0))
                throw DumpError("style 只能是全局的，不能挂在群上或人上");
            if (seedLegacyKnowledge(conversationDb, kind, scopeGroup, scopeUser, "scene_" + std::to_string(++index), text, base,
                                    strength, teaching ? "teaching" : "reflection") == 0)
                throw DumpError("认识种不进账本：" + text);
        }
    }

    GroupCardFixture groupCardStore(workDir + "/memory.db");
    writeGroupCard(scene, groupCardStore.cards);

    std::uint64_t cardGeneration = 0;
    PersonCardBackend personBackend;
    personBackend.enabled = [] { return true; };
    personBackend.slots = [&groupCardStore](std::uint64_t user) { return groupCardStore.store.cardSlots(user); };
    personBackend.set = [&groupCardStore, &cardGeneration](std::uint64_t user, const std::string &predicate,
                                                           const std::string &value, const std::string &canonical,
                                                           std::int64_t source, const std::string &origin,
                                                           bool hasSourceRows)
    {
        ++cardGeneration;
        return groupCardStore.store.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows);
    };
    personBackend.generation = [&cardGeneration] { return cardGeneration; };
    PersonCards personCards(personBackend, identity);
    if (const auto found = scene.find("people"); found != scene.end() && found->is_array())
        for (const json &person : *found)
        {
            const std::uint64_t user = userOf(person);
            writePersonCard(person, personCards);
            // slots（可选）：整张卡按库里的样子原样放进去（真实场景用；谓词须是人物卡自己的）
            if (const auto slots = person.find("slots"); slots != person.end() && slots->is_array())
                for (const json &slot : *slots)
                {
                    const std::string predicate = textOf(slot, "predicate");
                    const std::string value = textOf(slot, "value");
                    if (!isPersonCardPredicate(predicate) || value.empty())
                        throw DumpError("slots 的每一项要有人物卡的谓词与非空的值");
                    ++cardGeneration;
                    if (!groupCardStore.store.setCardSlot(user, predicate, value, value, 0))
                        throw DumpError("人物卡写不进去：" + predicate);
                }
        }

    const Live<AffectOptions> affectOptions{AffectOptions{true}}; // 开着、影子期：与线上一致
    NullSender sender;
    GroupContinuity continuity(groups);
    EngagementService service(identity, &groups, affectOptions, &sender, clock,
                              options.continuous ? &continuity : nullptr);
    if (options.webTools)
        service.setTools(&tools, {KleinWebSearchToolName, KleinWebFetchToolName});
    service.setSubmitTurn([](std::uint64_t) {});
    service.setOutboundRecorder([](std::uint64_t, const OutboundMessage &, const std::string &) {});
    service.setWorker([](const std::string &, const std::string &, const std::string &) { return std::string{}; });
    service.setDeployerFacts(&facts);
    service.setKnowledgeLedger(&ledger);
    service.setPersonCards(&personCards);
    service.setGroupCards(&groupCardStore.cards);
    service.setMainAgent([&chat, managerId = bot.managerId](const std::string &systemNote,
                                                            const std::vector<ChatMessage> &history,
                                                            const std::vector<std::string> &toolSchemas, const std::string &)
                         { return chat.requestInCharacter(managerId, systemNote, history, toolSchemas); });

    // ---- 把现场喂进去 ----
    std::int64_t lastOffset = 0;
    const auto playTurn = [&](const json &lines, const std::string &trigger)
    {
        // lull / address：会话早已在跟（先按 @ 激活过一次）；mention：没有会话，最后一行提到她的名字才开
        if (trigger != "mention")
            service.onAtActivated(kSceneGroup, {});
        const std::size_t lineCount = lines.size();
        for (std::size_t index = 0; index < lineCount; ++index)
        {
            const json &line = lines[index];
            GroupMessageRecord record;
            record.groupId = kSceneGroup;
            record.isSelf = line.value("self", false);
            record.userId = record.isSelf ? bot.id : userOf(line);
            record.nickname = record.isSelf ? bot.name : textOf(line, "nickname");
            record.text = textOf(line, "text");
            if (record.text.empty() || (!record.isSelf && record.nickname.empty()))
                throw DumpError("每一行都要有 text；别人说的还要有 nickname");
            const std::int64_t offset = line.value("ts", lastOffset);
            if (offset < lastOffset)
                throw DumpError("lines 的 ts 要从小到大（相对秒数）");
            lastOffset = offset;
            record.timestamp = base + offset;
            record.messageId = textOf(line, "id");
            record.replyToMessageId = textOf(line, "reply_to");
            record.mentionsBot =
                !record.isSelf && line.value("mentions_bot", mentionsBotName(bot, record.text));
            const bool last = index + 1 == lineCount;
            if (last && trigger != "lull" && !record.mentionsBot)
                throw DumpError("trigger 是 " + trigger + " 时，最后一行要提到她的名字");
            now = record.timestamp;
            groups.append(record);
            if (!record.isSelf)
                service.onGroupMessage(record, false);
        }
        now = base + lastOffset + (trigger == "lull" ? 90 : 2);

        service.runTurn(kSceneGroup);
    };
    playTurn(*linesFound, trigger);

    json turns = json::array();
    if (options.continuous)
    {
        const auto collect = [&turns, &captured](const std::string &turnTrigger)
        {
            if (captured.size() != turns.size() + 1)
                throw DumpError("第 " + std::to_string(turns.size() + 1) + " 轮没有正好产生一次请求");
            json turn = requestJson(captured.back().request);
            turn["trigger"] = turnTrigger;
            turn["continues_previous"] = !turns.empty() && continues(turns.back(), turn);
            turns.push_back(std::move(turn));
        };
        collect(trigger);
        for (const json &later : scene.value("later_turns", json::array()))
        {
            const std::string laterTrigger = textOf(later, "trigger", "lull");
            if (laterTrigger != "lull" && laterTrigger != "address")
                throw DumpError("later_turns 的 trigger 只能是 lull / address");
            if (!later.contains("lines") || !later["lines"].is_array() || later["lines"].empty())
                throw DumpError("later_turns 的每一轮都要有 lines（至少一行）");
            for (const json &person : later.value("people", json::array()))
                writePersonCard(person, personCards);
            playTurn(later["lines"], laterTrigger);
            collect(laterTrigger);
        }
    }
    memory.shutdown();
    if (captured.empty())
        throw DumpError("这一轮没有产生请求（会话没有开起来，或材料是空的）");
    const json notes = {options.webTools ? "注册表里只接联网搜索与抓取，只导出定义与使用说明，不会执行；其余工具没有接"
                                         : "只带会话轮自己的动词，注册表里的工具没有接",
                        "判定器没有接（线上是影子期）", "采样参数是代码默认值，线上的以配置为准"};
    if (options.continuous)
        return json{{"scene_id", sceneId}, {"turns", turns}, {"notes", notes}};
    json result = requestJson(captured.back().request);
    result["scene_id"] = sceneId;
    result["trigger"] = trigger;
    result["expect"] = textOf(scene, "expect");
    result["notes"] = notes;
    return result;
}
} // namespace replay
