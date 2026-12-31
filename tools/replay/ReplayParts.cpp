#include "ReplayParts.h"

#include "Port/OutboundDelivery.h"

#include <algorithm>
#include <fstream>

namespace replay
{
using nlohmann::json;

ChatResponse RecordingPort::request_chat(const ChatModel &, const std::string &modelName, const ChatRequest &request)
{
    captured->push_back({modelName, request});
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "stop";
    return response;
}

VisionResponse RecordingPort::request_vision(const ChatModel &, const std::string &, const std::string &,
                                             const std::string &)
{
    return {};
}

ImageResponse RecordingPort::request_image(const ChatModel &, const std::string &, const std::string &)
{
    return {};
}

std::string textOf(const json &object, const char *key, const std::string &fallback)
{
    const auto found = object.find(key);
    if (found == object.end() || found->is_null())
        return fallback;
    if (!found->is_string())
        throw DumpError(std::string("字段 ") + key + " 要是字符串");
    return found->get<std::string>();
}

std::uint64_t userOf(const json &object)
{
    const auto found = object.find("user");
    if (found == object.end() || !found->is_number_integer() || found->get<std::int64_t>() <= 0)
        throw DumpError("每一行、每个人都要有 user（正整数，虚构的）");
    return static_cast<std::uint64_t>(found->get<std::int64_t>());
}

void writeFile(const std::string &path, const std::string &text)
{
    std::ofstream out(path, std::ios::binary);
    out << text;
    if (!out)
        throw DumpError("写不了临时文件：" + path);
}

void writeGroupCard(const json &scene, GroupCards &cards)
{
    const auto found = scene.find("group_card");
    if (found == scene.end() || !found->is_array())
        return;
    for (const json &item : *found)
    {
        const GroupCards::WriteResult written =
            cards.write(kSceneGroup, textOf(item, "attribute"), textOf(item, "value"));
        if (!written.ok)
            throw DumpError("群卡写不进去：" + written.error);
    }
}

namespace
{
OthersMayKnow othersMayKnowOf(const json &entry)
{
    const auto found = entry.find("others_may_know");
    if (found == entry.end())
        return OthersMayKnow::Unmarked;
    if (!found->is_boolean())
        throw DumpError("others_may_know 要是 true 或 false；不写算拆分打开之前记的");
    return found->get<bool>() ? OthersMayKnow::Yes : OthersMayKnow::No;
}

void writeEntry(PersonCards &cards, std::uint64_t user, const std::string &slot, const json &entry,
                const EntryOriginOf &originOf)
{
    CardWriteRound round;
    if (entry.is_object() && originOf)
        round.origin = originOf(entry, user);
    if (entry.is_object())
        round.othersMayKnow = othersMayKnowOf(entry);
    const std::string text = entry.is_string() ? entry.get<std::string>() : textOf(entry, "text");
    const PersonCards::WriteResult written = cards.write(user, slot, text, 0, round);
    if (!written.ok)
        throw DumpError("人物卡写不进去：" + written.error);
}
} // namespace

void writePersonCard(const json &person, PersonCards &cards, const EntryOriginOf &originOf)
{
    const std::uint64_t user = userOf(person);
    if (const auto names = person.find("names"); names != person.end() && names->is_array())
        for (const json &name : *names)
            writeEntry(cards, user, textOf(name, "slot"), name, originOf);
    if (const auto notes = person.find("notes"); notes != person.end() && notes->is_array())
        for (const json &note : *notes)
            writeEntry(cards, user, "note", note, originOf);
}

json messagesJson(const ChatRequest &request)
{
    json messages = json::array();
    for (const ChatMessage &message : request.history)
        messages.push_back({{"role", message.role}, {"content", message.content}});
    return messages;
}

json toolsJson(const std::vector<std::string> &schemas)
{
    json tools = json::array();
    for (const std::string &schema : schemas)
    {
        json parsed = json::parse(schema, nullptr, false);
        tools.push_back(parsed.is_discarded() ? json(schema) : parsed);
    }
    return tools;
}

json samplingJson(const ChatRequest &request)
{
    return {{"temperature", request.temperature},
            {"frequency_penalty", request.frequency_penalty},
            {"presence_penalty", request.presence_penalty}};
}

json requestJson(const ChatRequest &request)
{
    return {{"system", request.system_prompt},
            {"messages", messagesJson(request)},
            {"tools", toolsJson(request.tools)},
            {"sampling", samplingJson(request)}};
}

bool continues(const json &previous, const json &next)
{
    const json &before = previous.at("messages");
    const json &after = next.at("messages");
    return previous.at("system") == next.at("system") && previous.at("tools") == next.at("tools") &&
           before.size() <= after.size() && std::equal(before.begin(), before.end(), after.begin());
}
} // namespace replay
