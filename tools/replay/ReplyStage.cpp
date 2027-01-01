#include "ReplyStage.h"

#include "Memory/MemoryStore.h"
#include "Message/ConversationReach.h"
#include "ModelRegistry/ModelRegistry.h"
#include "Protocol/OneBot/OneBotEventTranslator.h"
#include "Tool/ReadPersonCardTool.h"
#include "Tool/RecallConversationTool.h"

#include <memory>

namespace replay
{
using nlohmann::json;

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

std::string conversationIdOf(ConversationKind kind, std::uint64_t number)
{
    return number == 0 ? std::string() : onebot::conversationId({kind, number});
}

namespace
{
constexpr std::int64_t kSecondsPerDay = 86400;
constexpr std::int64_t kDefaultClock = 20 * 3600; // sceneBaseTime() 就是当天 20:00
constexpr const char *kDefaultModel = "replay-model";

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

// 与组合根同样的接法：人物卡存在长期记忆的事实表里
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

const json &checkedScene(const json &scene)
{
    if (!scene.is_object())
        throw DumpError("场景要是一个 JSON 对象");
    requiredText(scene, "pins", "场景");
    return scene;
}

MessageOptions messageOptionsOf(const json &scene)
{
    MessageOptions options;
    options.bot.id = kSceneBot;
    options.bot.managerId = kSceneManager;
    if (const auto found = scene.find("bot"); found != scene.end())
    {
        options.bot.name = textOf(*found, "name", options.bot.name);
        options.bot.aliases = textOf(*found, "aliases");
    }
    return options;
}

std::string modelsJson(const std::string &askerModel)
{
    json names = json::array({kDefaultModel});
    if (!askerModel.empty())
        names.push_back(askerModel);
    const json model = {{"ModelName", names},
                        {"api_key", "none"},
                        {"api_endpoint", "https://replay.invalid/chat"},
                        {"APIStandard", "Replay"}};
    return json{{"Models", json::array({model})}}.dump();
}

MemoryOptions memoryOptions()
{
    MemoryOptions options;
    options.model = kDefaultModel;
    return options;
}

ChatOptions chatOptions()
{
    ChatOptions options;
    options.defaultModel = kDefaultModel;
    return options;
}
} // namespace

ReplyStage::Files::Files(const json &scene, const ReplyStage &stage, const std::string &workDir)
    : db(workDir + "/conversation.db"), soul(workDir + "/soul.md"), facts(workDir + "/facts.md"),
      models(workDir + "/models.json"), images(workDir + "/images")
{
    writeFile(soul, textOf(scene, "soul"));
    writeFile(facts, textOf(scene, "facts"));
    writeFile(models, modelsJson(textOf(stage.asker, "model")));
    ConversationStore conversations(db);
    const std::vector<SeededLine> history = seedHistory(scene, stage.askerId, stage.triggerTime, conversations);
    seedMemories(scene, stage.askerId, history, db, stage.clock);
    if (const std::string persona = textOf(stage.asker, "persona"); !persona.empty())
        conversations.savePersona(stage.askerId, persona);
}

ReplyStage::ReplyStage(const json &scene, const std::string &workDir, bool splitConversations)
    : sceneId(requiredText(checkedScene(scene), "id", "场景")), asker(scene.value("asker", json::object())),
      askerId(userOf(asker)), triggerTime(triggerTimeOf(scene)), messageOptions(messageOptionsOf(scene)),
      files(scene, *this, workDir), identity(messageOptions.bot), liveMessage(messageOptions),
      network(DockOptions{}), registry(files.models), dock(network), conversations(files.db),
      liveMemory(memoryOptions()),
      memory(files.db, conversations, dock, registry, liveMemory, {}, nullptr, conversationIdOf, clock,
             splitConversations ? splitMemoryHandling(onebot::conversationKindOf) : MemoryHandling{}),
      liveChat(chatOptions()), defaultPersona(files.soul, identity),
      sessions(registry, conversations, identity, liveChat, defaultPersona, clock),
      personCards(personCardBackend(memory), identity),
      chat(dock, sessions, registry, tools, memory, liveChat, messageOptions.bot.managerId, clock),
      images(files.db, files.images), commands(messageOptions.bot.managerId),
      digestAnswer(textOf(scene, "context_digest"))
{
    dock.registerStandard("Replay", std::make_unique<RecordingPort>(&captured));
    if (const std::string model = textOf(asker, "model"); !model.empty())
        sessions.switchModel(askerId, model);
    tools.registerTool(std::make_unique<RecallConversationTool>(memory));
    // 看卡片的工具接法同组合根：拆分打开时才注册
    if (splitConversations)
        tools.registerTool(std::make_unique<ReadPersonCardTool>(personCards));
    chat.setContextDigestWorker(
        [this](const std::string &systemPrompt, const std::string &material, const std::string &)
        {
            digestRequests.push_back({{"system", systemPrompt}, {"user", material}});
            return digestAnswer;
        });
    for (const json &person : listOf(scene, "people"))
        writePersonCard(person, personCards, entryOriginOf);
}

json ReplyStage::firstRequest(const std::string &kind, bool usesDigest, const json &notes)
{
    memory.shutdown();
    if (captured.empty())
        throw DumpError("这一句没有产生请求");
    if (!usesDigest && !digestRequests.empty())
        throw DumpError("拆分打开后不该再合并个人会话的摘要");
    if (usesDigest && digestRequests.empty() != digestAnswer.empty())
        throw DumpError(digestAnswer.empty() ? "历史长到触发了滚动摘要，场景要写 context_digest"
                                             : "写了 context_digest，但历史没有长到触发滚动摘要");
    const CapturedRequest &first = captured.front();
    json exported = requestJson(first.request);
    exported["scene_id"] = sceneId;
    exported["kind"] = kind;
    exported["model"] = first.modelName;
    exported["digest_requests"] = digestRequests;
    exported["notes"] = notes;
    return exported;
}
} // namespace replay
