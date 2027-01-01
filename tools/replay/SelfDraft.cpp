#include "SelfDraft.h"

#include "SelfMaterialExport.h"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <utility>

namespace replay
{
namespace
{
using nlohmann::json;

void allowOnly(const json &object, const std::string &what, const std::set<std::string> &fields)
{
    if (!object.is_object())
        throw DumpError(what + " 要是对象");
    for (const auto &item : object.items())
        if (fields.count(item.key()) == 0)
            throw DumpError(what + " 里有不认识的字段：" + item.key());
}

std::string textAt(const json &object, const char *name)
{
    const auto value = object.find(name);
    if (value == object.end() || !value->is_string() || value->get<std::string>().empty())
        throw DumpError(std::string(name) + " 要是不空的字符串");
    return value->get<std::string>();
}

std::int64_t countAt(const json &object, const char *name)
{
    const auto value = object.find(name);
    if (value == object.end() || !value->is_number_integer() || value->get<std::int64_t>() < 0)
        throw DumpError(std::string(name) + " 要是不小于 0 的整数");
    return value->get<std::int64_t>();
}

// 没写和 null 都是“数不出来”
std::optional<std::int64_t> countOrUnknown(const json &object, const char *name)
{
    const auto value = object.find(name);
    if (value == object.end() || value->is_null())
        return std::nullopt;
    return countAt(object, name);
}

// 编号，同一组里不重复
std::int64_t newIdAt(const json &object, const char *name, std::set<std::int64_t> &seen)
{
    const std::int64_t id = countAt(object, name);
    if (id == 0 || !seen.insert(id).second)
        throw DumpError(std::string(name) + " 要是正整数，不能重复：" + std::to_string(id));
    return id;
}

const json &listAt(const json &object, const char *name)
{
    static const json kNone = json::array();
    const auto value = object.find(name);
    if (value == object.end())
        return kNone;
    if (!value->is_array())
        throw DumpError(std::string(name) + " 要是数组");
    return *value;
}

std::vector<std::string> textsAt(const json &object, const char *name)
{
    std::vector<std::string> texts;
    for (const json &item : listAt(object, name))
    {
        if (!item.is_string())
            throw DumpError(std::string(name) + " 要是字符串数组");
        texts.push_back(item.get<std::string>());
    }
    return texts;
}

std::vector<affect::SelfEntry> selfFrom(const json &list)
{
    if (list.size() > affect::SelfPortraitRules::kMaxEntries)
        throw DumpError("self 至多 " + std::to_string(affect::SelfPortraitRules::kMaxEntries) + " 条");
    std::vector<affect::SelfEntry> entries;
    std::set<std::int64_t> seen;
    for (const json &item : list)
    {
        allowOnly(item, "self 的一条", {"id", "text", "age_days", "from"});
        entries.push_back({newIdAt(item, "id", seen), textAt(item, "text"), countAt(item, "age_days"),
                           textsAt(item, "from")});
    }
    return entries;
}

std::vector<affect::SpeechPlace> placesFrom(const json &list)
{
    std::vector<affect::SpeechPlace> places;
    std::set<std::int64_t> seen;
    for (const json &item : list)
    {
        allowOnly(item, "places 的一处", {"place", "said", "days", "speech"});
        affect::SpeechPlace place;
        place.number = static_cast<int>(newIdAt(item, "place", seen));
        place.said = countOrUnknown(item, "said");
        place.days = countOrUnknown(item, "days");
        for (const json &shape : listAt(item, "speech"))
        {
            allowOnly(shape, "speech 的一项", {"attribute", "value"});
            place.shapes.push_back({textAt(shape, "attribute"), textAt(shape, "value")});
        }
        if (place.shapes.empty())
            throw DumpError("places 的每一处都要有 speech");
        places.push_back(std::move(place));
    }
    return places;
}

json selfJson(const std::vector<affect::SelfEntry> &entries)
{
    json list = json::array();
    for (const affect::SelfEntry &entry : entries)
        list.push_back({{"id", entry.id}, {"text", entry.text}, {"age_days", entry.ageDays}, {"from", entry.from}});
    return list;
}

json placeJson(const affect::SpeechPlace &place)
{
    json speech = json::array();
    for (const affect::SpeechShape &shape : place.shapes)
        speech.push_back({{"attribute", shape.attribute}, {"value", shape.value}});
    return {{"place", place.number},
            {"said", place.said ? json(*place.said) : json()},
            {"days", place.days ? json(*place.days) : json()},
            {"speech", speech}};
}

json changeJson(const affect::SelfChange &change)
{
    json item{{"op", change.op}};
    if (change.op != "add")
        item["target"] = change.target;
    if (change.op != "drop")
    {
        item["text"] = change.text;
        item["from"] = change.from;
    }
    return item;
}

std::string readFile(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (!input)
        throw DumpError("读不了文件：" + path);
    return text;
}

json readJson(const std::string &path)
{
    json value = json::parse(readFile(path), nullptr, false);
    if (value.is_discarded())
        throw DumpError("不是合法的 JSON：" + path);
    return value;
}

void writeJson(const std::string &path, const json &value)
{
    std::ofstream output(path, std::ios::binary);
    output << value.dump(2) << "\n";
    output.close();
    if (!output)
        throw DumpError("写不了输出文件：" + path);
}

// “1,3” → {1, 3}
std::set<int> placeNumbers(const std::string &list)
{
    std::set<int> numbers;
    std::istringstream parts(list);
    for (std::string part; std::getline(parts, part, ',');)
    {
        constexpr std::size_t kLongest = 4;
        if (part.empty() || part.size() > kLongest || part.find_first_not_of("0123456789") != std::string::npos)
            throw DumpError("--places 要写成用逗号隔开的序号，例如 1,3");
        numbers.insert(std::stoi(part));
    }
    if (numbers.empty())
        throw DumpError("--places 后面要有序号");
    return numbers;
}

// 取出 --places 和它的值，剩下的都是路径
std::set<int> takePlaces(std::vector<std::string> &args)
{
    const auto option = std::find(args.begin(), args.end(), "--places");
    if (option == args.end())
        return {};
    if (option + 1 == args.end())
        throw DumpError("--places 后面要有序号");
    const std::set<int> numbers = placeNumbers(*(option + 1));
    args.erase(option, option + 2);
    return numbers;
}

void writeMaterial(const std::vector<std::string> &paths, const std::set<int> &places)
{
    const ExportedSelfMaterial exported = exportSelfMaterial(paths[0], readFile(paths[1]), places);
    writeJson(paths[2], selfMaterialJson(exported.material, exported.notes));
    for (const std::string &note : exported.notes)
        std::cerr << note << std::endl;
}
} // namespace

json selfMaterialJson(const affect::SelfPortraitMaterial &material, const std::vector<std::string> &notes)
{
    json places = json::array();
    for (const affect::SpeechPlace &place : material.places)
        places.push_back(placeJson(place));
    json practices = json::array();
    for (const affect::OwnPractice &each : material.practices)
        practices.push_back({{"id", each.id}, {"text", each.text}, {"held", each.held}, {"failed", each.failed}});
    json taught = json::array();
    for (const affect::TaughtPractice &each : material.taught)
        taught.push_back({{"id", each.id}, {"text", each.text}});
    return {{"kind", "self_material"}, {"soul", material.soul}, {"self", selfJson(material.self)},
            {"places", places},        {"practices", practices}, {"taught", taught},
            {"notes", notes}};
}

affect::SelfPortraitMaterial selfMaterialFrom(const json &value)
{
    allowOnly(value, "材料", {"kind", "soul", "self", "places", "practices", "taught", "notes"});
    if (value.find("kind") == value.end() || value["kind"] != "self_material")
        throw DumpError("材料的 kind 要是 self_material");
    affect::SelfPortraitMaterial material;
    if (const auto soul = value.find("soul"); soul != value.end())
    {
        if (!soul->is_string())
            throw DumpError("soul 要是字符串");
        material.soul = soul->get<std::string>();
    }
    material.self = selfFrom(listAt(value, "self"));
    material.places = placesFrom(listAt(value, "places"));
    std::set<std::int64_t> ledgerIds; // 做法和教导在同一个账本里，编号不会一样
    for (const json &item : listAt(value, "practices"))
    {
        allowOnly(item, "practices 的一条", {"id", "text", "held", "failed"});
        material.practices.push_back({newIdAt(item, "id", ledgerIds), textAt(item, "text"),
                                      static_cast<int>(countAt(item, "held")),
                                      static_cast<int>(countAt(item, "failed"))});
    }
    for (const json &item : listAt(value, "taught"))
    {
        allowOnly(item, "taught 的一条", {"id", "text"});
        material.taught.push_back({newIdAt(item, "id", ledgerIds), textAt(item, "text")});
    }
    return material;
}

json selfDraftRequest(const json &material)
{
    const std::string user = affect::selfPortraitUserPrompt(selfMaterialFrom(material));
    return {{"kind", "self_draft"},
            {"system", affect::selfPortraitSystemPrompt()},
            {"messages", json::array({{{"role", "user"}, {"content", user}}})}};
}

json checkSelfDraft(const json &material, const std::string &answer)
{
    std::string error;
    const auto changes = affect::parseSelfChanges(answer, error);
    if (!changes)
        throw DumpError("回答读不出来（" + error + "），不能当成什么都不改");
    const affect::SelfPortraitOutcome outcome = affect::applySelfChanges(selfMaterialFrom(material), *changes);
    json accepted = json::array();
    for (const affect::SelfChange &change : outcome.accepted)
        accepted.push_back(changeJson(change));
    json refused = json::array();
    for (const affect::RefusedSelfChange &each : outcome.refused)
    {
        json item = changeJson(each.change);
        item["reason"] = each.reason;
        refused.push_back(std::move(item));
    }
    return {{"kind", "self_draft_result"}, {"accepted", accepted}, {"refused", refused}, {"self", selfJson(outcome.self)}};
}

bool isSelfDraftCommand(const std::vector<std::string> &args)
{
    return !args.empty() && (args[0] == "--self-material" || args[0] == "--self-request" || args[0] == "--self-check");
}

int runSelfDraftCommand(const std::vector<std::string> &args)
{
    try
    {
        const std::string command = args.at(0);
        std::vector<std::string> paths(args.begin() + 1, args.end());
        const std::set<int> places = command == "--self-material" ? takePlaces(paths) : std::set<int>{};
        const std::size_t expected = command == "--self-request" ? 2 : 3;
        if (paths.size() != expected)
        {
            std::cerr << "用法：kleinbot_replay_dump --self-material [--places 1,3] <数据库> <人格文件> <材料.json>\n"
                         "      kleinbot_replay_dump --self-request <材料.json> <请求.json>\n"
                         "      kleinbot_replay_dump --self-check <材料.json> <回答.txt> <结果.json>"
                      << std::endl;
            return 2;
        }
        if (command == "--self-material")
            writeMaterial(paths, places);
        else if (command == "--self-request")
            writeJson(paths[1], selfDraftRequest(readJson(paths[0])));
        else
            writeJson(paths[2], checkSelfDraft(readJson(paths[0]), readFile(paths[1])));
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "没做成：" << error.what() << std::endl;
        return 1;
    }
}
} // namespace replay
