#include "ReflectionDump.h"

#include "Affect/FactsCard.h"
#include "Affect/Reflection.h"
#include "Application/BotIdentity.h"
#include "Perception/GroupLineFormat.h"

#include <algorithm>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace replay
{
namespace
{
using nlohmann::json;

struct ParsedExperience
{
    affect::ReflectionExperience value;
    std::vector<GroupMessageRecord> aftermath;
};

const json *field(const json &object, const char *name)
{
    const auto it = object.find(name);
    return it == object.end() ? nullptr : &*it;
}

std::string stringField(const json &object, const char *name, const std::string &fallback = {})
{
    const json *value = field(object, name);
    if (value == nullptr || value->is_null())
        return fallback;
    if (!value->is_string())
        throw DumpError(std::string("字段 ") + name + " 要是字符串");
    return value->get<std::string>();
}

bool boolField(const json &object, const char *name, bool fallback = false)
{
    const json *value = field(object, name);
    if (value == nullptr || value->is_null())
        return fallback;
    if (!value->is_boolean())
        throw DumpError(std::string("字段 ") + name + " 要是布尔值");
    return value->get<bool>();
}

std::int64_t timeField(const json &object, const char *name)
{
    const json *value = field(object, name);
    if (value == nullptr || !value->is_number_integer())
        throw DumpError(std::string("字段 ") + name + " 要是整数");
    return value->get<std::int64_t>();
}

std::uint64_t userField(const json &object, const char *context = "现场行")
{
    const json *value = field(object, "user");
    if (value == nullptr || !value->is_number_integer() || value->get<std::int64_t>() <= 0)
        throw DumpError(std::string(context) + " 要有正整数 user");
    return static_cast<std::uint64_t>(value->get<std::int64_t>());
}

GroupMessageRecord recordOf(const json &value, std::int64_t base, const BotIdentity &bot)
{
    if (!value.is_object())
        throw DumpError("现场行要是对象");
    GroupMessageRecord record;
    const bool self = boolField(value, "self");
    record.groupId = kSceneGroup;
    record.isSelf = self;
    record.userId = self ? bot.id : userField(value);
    if (!self && record.userId == bot.id)
        throw DumpError("非 self 行的 user 不能是机器人号");
    record.nickname = self ? bot.name : stringField(value, "nickname");
    if (!self && record.nickname.empty())
        throw DumpError("现场行的 nickname 不能为空");
    record.text = stringField(value, "text");
    if (record.text.empty())
        throw DumpError("现场行的 text 不能为空");
    record.timestamp = base + timeField(value, "ts");
    record.messageId = stringField(value, "id");
    record.replyToMessageId = stringField(value, "reply_to");
    // 与线上 GroupContextService 的标记同义：显式 @ 或正文点到名字/别名。
    record.mentionsBot = !self && (boolField(value, "mentions_bot") || mentionsBotName(bot, record.text));
    return record;
}

std::vector<GroupMessageRecord> recordsOf(const json &array, const char *context, std::int64_t base,
                                         const BotIdentity &bot)
{
    if (!array.is_array())
        throw DumpError(std::string(context) + " 要是数组");
    std::vector<GroupMessageRecord> records;
    for (const json &item : array)
        records.push_back(recordOf(item, base, bot));
    return records;
}

std::vector<affect::ReflectionLine> linesOf(const std::vector<GroupMessageRecord> &records,
                                            const BotIdentity &bot, const GroupReplyIndex &replies)
{
    std::vector<affect::ReflectionLine> result;
    for (const GroupMessageRecord &record : records)
        result.push_back({formatGroupLine(bot, record, replies), record.text});
    return result;
}

std::vector<affect::ReflectionKnowledge> knowledgeOf(const json &scene)
{
    std::vector<affect::ReflectionKnowledge> result;
    const json *knowledge = field(scene, "knowledge");
    if (knowledge == nullptr)
        return result;
    if (!knowledge->is_array())
        throw DumpError("knowledge 要是数组");
    std::set<std::int64_t> seen;
    for (const json &item : *knowledge)
    {
        if (!item.is_object())
            throw DumpError("knowledge 的每一项要是对象");
        if (item.contains("scope_group") || item.contains("scope_user"))
            throw DumpError("knowledge 的范围用 kind / here / user 写，不要写 scope_group / scope_user");
        affect::ReflectionKnowledge value;
        value.id = field(item, "id") == nullptr
                       ? (seen.empty() ? 1 : *seen.rbegin() + 1)
                       : timeField(item, "id");
        if (value.id <= 0)
            throw DumpError("knowledge 的 id 要是正整数");
        if (!seen.insert(value.id).second)
            throw DumpError("knowledge 的 id 不能重复");
        value.kind = stringField(item, "kind", "habit");
        if (value.kind != "habit" && value.kind != "style" && value.kind != "group" && value.kind != "person")
            throw DumpError("knowledge 的 kind 只能是 habit / style / group / person");
        // 与 tools/replay/ReplayDump.cpp 的主回放完全同一套：kind / here / user。
        const bool here = boolField(item, "here", value.kind == "group");
        if (value.kind == "style" && here)
            throw DumpError("说话方式（style）只能是全局的，不能写 here");
        value.scopeGroup = here ? kSceneGroup : 0;
        value.scopeUser = value.kind == "person" ? userField(item, "knowledge 的 person 项") : 0;
        value.text = stringField(item, "text");
        if (value.text.empty())
            throw DumpError("knowledge 的 text 不能为空");
        value.teaching = boolField(item, "teaching");
        if (field(item, "strength") != nullptr && !field(item, "strength")->is_number())
            throw DumpError("knowledge 的 strength 要是数字");
        if (field(item, "held") != nullptr && !field(item, "held")->is_number_integer())
            throw DumpError("knowledge 的 held 要是整数");
        if (field(item, "failed") != nullptr && !field(item, "failed")->is_number_integer())
            throw DumpError("knowledge 的 failed 要是整数");
        value.strength = field(item, "strength") == nullptr ? 0.6 : field(item, "strength")->get<double>();
        value.held = field(item, "held") == nullptr ? 0 : field(item, "held")->get<int>();
        value.failed = field(item, "failed") == nullptr ? 0 : field(item, "failed")->get<int>();
        result.push_back(std::move(value));
    }
    return result;
}

std::vector<std::string> stringsOf(const json &scene, const char *name)
{
    std::vector<std::string> result;
    const json *value = field(scene, name);
    if (value == nullptr)
        return result;
    if (!value->is_array())
        throw DumpError(std::string(name) + " 要是字符串数组");
    for (const json &item : *value)
    {
        if (!item.is_string())
            throw DumpError(std::string(name) + " 要是字符串数组");
        result.push_back(item.get<std::string>());
    }
    return result;
}

// 线上这个判断在 ReflectionService.cpp 的私有实现里；这里照同一规则另算，改线上时要同步。
bool windowIntact(const std::vector<GroupMessageRecord> &records, std::int64_t at)
{
    if (records.empty())
        return false;
    std::int64_t earliest = records.front().timestamp;
    for (const GroupMessageRecord &record : records)
        earliest = std::min(earliest, record.timestamp);
    return earliest <= at;
}

void rejectField(const json &object, const char *name, const std::string &message)
{
    if (object.contains(name))
        throw DumpError(message);
}
} // namespace

json dumpReflectionScene(const json &scene)
{
    if (!scene.is_object())
        throw DumpError("场景要是一个 JSON 对象");
    rejectField(scene, "people", "场景不再支持 people：在场的人从 lines 时间线推出来");
    rejectField(scene, "before", "场景不再支持 before：较早的现场行直接写在 lines 里");
    rejectField(scene, "aftermath", "场景不再支持 aftermath：由导出器按线上规则从 lines 切出来");
    rejectField(scene, "bystander", "场景不再支持 bystander：由导出器按线上规则从 lines 切出来");

    const std::string sceneId = stringField(scene, "id");
    if (sceneId.empty())
        throw DumpError("场景要有 id");

    BotIdentity bot;
    bot.id = kSceneBot;
    bot.managerId = kSceneManager;
    bot.name.clear();
    if (const json *value = field(scene, "bot"))
    {
        if (!value->is_object())
            throw DumpError("bot 要是对象");
        bot.name = stringField(*value, "name");
        bot.aliases = stringField(*value, "aliases");
    }
    if (bot.name.empty())
        throw DumpError("bot.name 不能为空");

    const std::int64_t base = sceneBaseTime();
    affect::ReflectionInput input;
    input.groupId = kSceneGroup;
    input.botName = bot.name;
    input.soul = stringField(scene, "soul");
    input.deployerFacts = stringField(scene, "facts");

    if (const json *cards = field(scene, "group_card"))
    {
        if (!cards->is_array())
            throw DumpError("group_card 要是数组");
        std::set<std::string> seen;
        for (const json &item : *cards)
        {
            if (!item.is_object())
                throw DumpError("group_card 的每一项要是对象");
            const std::string attribute = stringField(item, "attribute");
            if (attribute.empty())
                throw DumpError("group_card 的 attribute 不能为空");
            if (!seen.insert(attribute).second)
                throw DumpError("group_card 的 attribute 不能重复");
            input.groupCard.emplace_back(attribute, stringField(item, "value"));
        }
    }
    input.groupCardNamesElsewhere = stringsOf(scene, "group_card_names_elsewhere");

    input.knowledge = knowledgeOf(scene);
    std::set<std::int64_t> knownIds;
    for (const affect::ReflectionKnowledge &item : input.knowledge)
        knownIds.insert(item.id);

    const json *linesJson = field(scene, "lines");
    if (linesJson == nullptr || !linesJson->is_array() || linesJson->empty())
        throw DumpError("场景要有 lines（至少一行）");
    std::vector<GroupMessageRecord> records = recordsOf(*linesJson, "lines", base, bot);
    std::map<std::string, const GroupMessageRecord *> byId;
    for (std::size_t index = 0; index < records.size(); ++index)
    {
        const GroupMessageRecord &record = records[index];
        if (index > 0 && record.timestamp < records[index - 1].timestamp)
            throw DumpError("lines 的 ts 必须非递减");
        if (!record.messageId.empty() && !byId.emplace(record.messageId, &record).second)
            throw DumpError("lines 的消息 id 不能重复");
    }

    const json *experiences = field(scene, "experiences");
    if (experiences == nullptr)
        throw DumpError("缺少 experiences");
    if (!experiences->is_array())
        throw DumpError("experiences 要是数组");
    if (experiences->empty() || experiences->size() > affect::ReflectionRules::kExperiencesPerRun)
        throw DumpError("experiences 要有 1 到 " +
                        std::to_string(affect::ReflectionRules::kExperiencesPerRun) + " 次");

    std::vector<ParsedExperience> parsed;
    std::set<std::string> decisionIds;
    std::set<std::string> referencedSelfLines;
    for (const json &item : *experiences)
    {
        if (!item.is_object())
            throw DumpError("experience 要是对象");
        rejectField(item, "spoken", "experience 不再支持 spoken：开口经历用 line 指向时间线里的 self 行");
        rejectField(item, "spoke", "experience 不再支持 spoke：开口与否由是否带 line 决定");
        rejectField(item, "aftermath", "experience 不再支持 aftermath：由导出器按线上规则从 lines 切出来");
        rejectField(item, "after_known", "experience 不再支持 after_known：由导出器按线上规则计算");
        rejectField(item, "called_after", "experience 不再支持 called_after：由导出器按线上规则计算");
        ParsedExperience current;
        affect::ReflectionExperience &value = current.value;
        value.decisionId = stringField(item, "id");
        if (value.decisionId.empty())
            throw DumpError("每段 experience 都要有 id");
        if (!decisionIds.insert(value.decisionId).second)
            throw DumpError("experience 的 id 不能重复");
        value.at = base + timeField(item, "ts");
        if (!parsed.empty() && value.at <= parsed.back().value.at)
            throw DumpError("experience 的 ts 要递增");
        value.timeText = groupClock(value.at);
        value.source = stringField(item, "source");
        value.action = stringField(item, "action");
        if (value.source.empty() || value.action.empty())
            throw DumpError("experience 的 source 与 action 不能为空");
        value.occasion = stringField(item, "occasion");
        value.move = stringField(item, "move");
        value.shadow = boolField(item, "shadow");
        if (const json *line = field(item, "line"))
        {
            if (!line->is_string() || line->get<std::string>().empty())
                throw DumpError("experience 的 line 要指向时间线里的一个消息 id");
            const std::string lineId = line->get<std::string>();
            const auto found = byId.find(lineId);
            if (found == byId.end())
                throw DumpError("experience 的 line 找不到消息：" + lineId);
            if (!found->second->isSelf)
                throw DumpError("experience 的 line 必须指向 self 行：" + lineId);
            if (found->second->timestamp != value.at)
                throw DumpError("experience 的 line 时间必须与经历 ts 一致：" + lineId);
            value.spoke = true;
            value.spoken = found->second->text;
            referencedSelfLines.insert(lineId);
        }
        if (const json *readings = field(item, "readings"))
        {
            if (!readings->is_array())
                throw DumpError("readings 要是数组");
            for (const json &reading : *readings)
            {
                if (!reading.is_object())
                    throw DumpError("readings 的每一项要是对象");
                value.readings.emplace_back(stringField(reading, "feedback_id"),
                                            stringField(reading, "reading"));
            }
        }
        if (const json *ids = field(item, "knowledge_ids"))
        {
            if (!ids->is_array())
                throw DumpError("knowledge_ids 要是数组");
            std::set<std::int64_t> listed;
            for (const json &id : *ids)
            {
                if (!id.is_number_integer() || id.get<std::int64_t>() <= 0)
                    throw DumpError("knowledge_ids 只能是正整数");
                if (knownIds.count(id.get<std::int64_t>()) != 0)
                    listed.insert(id.get<std::int64_t>());
            }
            // 与线上装配相同：丢掉现在已经不在认识列表里的编号，去重、升序。
            value.knowledgeIds.assign(listed.begin(), listed.end());
        }
        parsed.push_back(std::move(current));
    }

    const std::int64_t firstAt = parsed.front().value.at;
    for (const GroupMessageRecord &record : records)
    {
        if (!record.isSelf || record.timestamp < firstAt)
            continue;
        if (record.messageId.empty() || referencedSelfLines.count(record.messageId) == 0)
            throw DumpError("时间线上的 self 行必须被开口经历引用" +
                            (record.messageId.empty() ? std::string() : "：" + record.messageId));
    }

    const GroupReplyIndex replies(records);
    input.managerNickname.clear();
    std::set<std::string> selfMessageIds;
    for (const GroupMessageRecord &record : records)
    {
        if (bot.managerId != 0 && record.userId == bot.managerId && !record.isSelf)
            input.managerNickname = record.nickname;
        if (record.isSelf && !record.messageId.empty())
            selfMessageIds.insert(record.messageId);
    }

    // 以下 aftermath / afterKnown / calledAfter / bystander / people 的切分逐行照
    // ReflectionService.cpp 的装配；线上那段是私有实现，改线上时要同步改这里。
    std::map<std::uint64_t, std::string> people;
    std::int64_t shownUpTo = 0;
    for (ParsedExperience &parsedExperience : parsed)
    {
        affect::ReflectionExperience &experience = parsedExperience.value;
        if (!experience.spoke && windowIntact(records, experience.at))
        {
            experience.afterKnown = true;
            for (const GroupMessageRecord &record : records)
            {
                if (record.isSelf || record.timestamp <= experience.at ||
                    record.timestamp > experience.at + affect::ReflectionRules::kAftermathSeconds)
                    continue;
                if (record.mentionsBot ||
                    (!record.replyToMessageId.empty() && selfMessageIds.count(record.replyToMessageId) != 0))
                    ++experience.calledAfter;
            }
        }
        std::size_t taken = 0;
        for (const GroupMessageRecord &record : records)
        {
            if (record.timestamp <= experience.at)
                continue;
            if (taken >= affect::ReflectionRules::kAftermathMessages)
                break;
            parsedExperience.aftermath.push_back(record);
            shownUpTo = std::max(shownUpTo, record.timestamp);
            if (!record.isSelf && record.userId != 0)
                people[record.userId] = record.nickname;
            ++taken;
        }
        shownUpTo = std::max(shownUpTo, experience.at);
    }

    std::vector<const GroupMessageRecord *> bystander;
    for (const GroupMessageRecord &record : records)
        if (record.timestamp > shownUpTo && !record.isSelf)
            bystander.push_back(&record);
    if (bystander.size() > affect::ReflectionRules::kBystanderMessages)
        bystander.erase(bystander.begin(),
                        bystander.begin() + static_cast<std::ptrdiff_t>(
                                                 bystander.size() - affect::ReflectionRules::kBystanderMessages));
    for (const GroupMessageRecord *record : bystander)
    {
        input.bystander.push_back({formatGroupLine(bot, *record, replies), record->text});
        if (record->userId != 0)
            people[record->userId] = record->nickname;
    }
    for (const auto &[userId, nickname] : people)
        input.people.push_back({userId, nickname});

    for (ParsedExperience &parsedExperience : parsed)
    {
        parsedExperience.value.aftermath = linesOf(parsedExperience.aftermath, bot, replies);
        input.experiences.push_back(parsedExperience.value);
    }
    const std::int64_t noteFrom = std::max(records.back().timestamp, parsed.back().value.at);
    input.sceneNote = affect::sceneFactsNote(static_cast<std::time_t>(
        noteFrom + affect::ReflectionRules::kAftermathSeconds));

    std::vector<std::string> decisionIdsOut;
    for (const auto &experience : input.experiences)
        decisionIdsOut.push_back(experience.decisionId);
    const std::string user = affect::reflectionUserPrompt(input);
    return json{{"scene_id", sceneId},
                {"kind", "reflection"},
                {"system", affect::reflectionSystemPrompt()},
                {"messages", json::array({{{"role", "user"}, {"content", user}}})},
                {"decision_ids", decisionIdsOut},
                {"notes", json::array({
                    "材料是编的；群号、机器人和编号是固定的虚构值",
                    "只导出请求，不调用模型；KnowledgeGuard、读法校验与账本写入没有运行",
                    "知识、群卡、读法与现场直接来自场景，不读线上账本或群卡库；knowledge_ids 只保留场景仍列出的编号",
                    "aftermath、bystander、afterKnown 与沉默计数按线上规则从 lines 时间线切分；时间线是人工截取的片段，不等于线上完整群聊缓冲区",
                    "线上她那句话入库的时间可能比决策时间晚（跨秒、语音、分条发送）；那时她的话会出现在自己的 aftermath 开头，场景要求 line 行 ts 与经历 ts 相同，一律按不出现处理",
                    "一次开口分成多条消息的情况场景不能表达",
                    "她的消息号与回复关系来自整条 lines；较早的行也可以作为 reply_to 的目标",
                    std::string("此刻取时间线最晚一行和最后一次经历中较晚者加 ") +
                        std::to_string(affect::ReflectionRules::kAftermathSeconds / 60) +
                        " 分钟，不是导出时的本机时间",
                    "题目里的期望字段只供脚本和人工阅读，不进入 system 或 user",
                })}};
}
} // namespace replay
