#include "Consolidation.h"

#include "../../Library/nlohmann/json.hpp"

#include <algorithm>

namespace affect
{
namespace
{
const char *const kSystemPrompt =
    "你替她整理她记下的认识：下面是她现在记着的做法，一条一个编号。有的几条说的是同一件事；"
    "有的是早先写的，还挂在某个群上，或者没写成固定的格式。用她的第一人称把它们理一遍。"
    "她是谁见用户消息里对应的段落。\n\n"
    "输出：只输出一个 JSON 对象，不要代码围栏，不要任何解释。格式固定为：\n"
    "{\"merges\":[{\"from\":[0],\"text\":\"当…时，我…。\",\"search_text\":\"…\",\"why\":\"…\"}],"
    "\"retires\":[{\"id\":0,\"why\":\"…\"}]}\n\n"
    "merges（合并与改写，可以为空数组）：\n"
    "- from 是被并掉的条目的编号，只能取自“待整理的认识”，至多 12 个；一个编号只能出现在一条 merges 里。\n"
    "- 说的是同一件事的几条合成一条。单独一条、但没写成下面的格式或标着“只在某个群”的，也用 merges 改写它"
    "（from 里只填它自己）。\n"
    "- text 是合成之后的那一条，固定写成“当<一类情况>时，我<怎么做>。”，后面可以再接一句“例：<一句例子>”。"
    "情况写成一类，不写哪个群、哪个人、哪天，不写群号、QQ 号和任何人的昵称；一条只写一个做法；"
    "“例：”之前不超过 80 个字，例子不超过 40 个字。\n"
    "- 合成之后的一条对哪里都算。原来只在某个群里成立的做法，把那种场合的特点写进“当…时”里，不写是哪个群。\n"
    "- search_text 是这类情况的检索词：关键词和常见的说法（同义词、口语），空格分隔；必须有。\n"
    "- 互相矛盾的几条不能都留：参考各自的检验记录，合成说得通的一条，或者把站不住的那条放下。\n"
    "- 已经写成这个格式、也没有和别的重复的，不要动；不要为了改而改。\n"
    "- why 一句理由，只进记录。\n\n"
    "retires（放下，可以为空数组）：\n"
    "- id 是要放下的条目的编号，只能取自“待整理的认识”。\n"
    "- 改写不成一个做法的才放下：说不清在什么情况下怎么做的，或者其实只是在描述某个群、某个人的。"
    "拿不准的不要放下，留着不动。\n\n"
    "“部署者教的”几条不参与整理，只供对照：不要把它们写进 from 或 retires，也不要写出和它们相反的做法。\n"
    "被并掉和放下的条目不会删，记录都留着。";

std::string jsonPayload(const std::string &content)
{
    const std::size_t start = content.find('{');
    const std::size_t end = content.rfind('}');
    if (start == std::string::npos || end == std::string::npos || end < start)
        return {};
    return content.substr(start, end - start + 1);
}

std::string stringOf(const nlohmann::json &object, const char *field)
{
    const auto it = object.find(field);
    if (it == object.end() || !it->is_string())
        return {};
    return it->get<std::string>();
}

// 编号：正整数，或只含数字的字符串；别的算 0
std::int64_t idOf(const nlohmann::json &value)
{
    if (value.is_number_integer())
        return std::max<std::int64_t>(0, value.get<std::int64_t>());
    if (value.is_string())
    {
        const std::string text = value.get<std::string>();
        if (text.empty() || text.size() > 18 ||
            !std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
            return 0;
        return std::stoll(text);
    }
    return 0;
}
} // namespace

std::string consolidationProposalText(const std::vector<ProposalItem> &items)
{
    std::size_t merges = 0;
    std::size_t rewrites = 0;
    std::size_t retires = 0;
    for (const ProposalItem &item : items)
        ++(item.retire ? retires : item.sources.size() > 1 ? merges : rewrites);
    std::string text = "整理方案，共 " + std::to_string(items.size()) + " 处（合并 " + std::to_string(merges) +
                       "、改写 " + std::to_string(rewrites) + "、放下 " + std::to_string(retires) +
                       "）。还没有执行，账本没有动。\n";
    std::size_t number = 0;
    for (const ProposalItem &item : items)
    {
        text += "\n" + std::to_string(++number) + ". ";
        if (item.retire)
        {
            for (const auto &[id, source] : item.sources)
                text += "放下 #" + std::to_string(id) + "：" + source;
            if (!item.why.empty())
                text += "（" + item.why + "）";
            continue;
        }
        text += item.sources.size() > 1 ? "合并" : "改写";
        for (const auto &source : item.sources)
            text += " #" + std::to_string(source.first);
        text += " → " + item.text;
        for (const auto &[id, source] : item.sources)
            text += "\n   #" + std::to_string(id) + "：" + source;
    }
    text += "\n\n要执行就告诉我执行；不要就告诉我作废。执行之后觉得不对，还可以把这一次整理撤回。";
    return text;
}

std::string consolidationSystemPrompt()
{
    return kSystemPrompt;
}

std::string consolidationUserPrompt(const ConsolidationInput &input)
{
    std::string prompt;
    if (!input.soul.empty())
        prompt += "她是谁（她的人格，原文）：\n" + input.soul + "\n\n";
    prompt += "待整理的认识（其中的“我”指她）：\n";
    for (const ConsolidationEntry &entry : input.entries)
    {
        prompt += "#" + std::to_string(entry.id) + "｜" + (entry.scoped ? "只在某个群" : "到处都算");
        if (entry.held > 0 || entry.failed > 0)
            prompt += "｜成立 " + std::to_string(entry.held) + " 次、不成立 " + std::to_string(entry.failed) + " 次";
        prompt += "：" + entry.text + "\n";
    }
    if (!input.taught.empty())
    {
        prompt += "\n部署者教的（不参与整理，只供对照）：\n";
        for (const auto &[id, text] : input.taught)
            prompt += "#" + std::to_string(id) + "：" + text + "\n";
    }
    return prompt;
}

std::optional<ConsolidationOutput> parseConsolidation(const std::string &raw, std::string &error)
{
    nlohmann::json root;
    try
    {
        root = nlohmann::json::parse(jsonPayload(raw));
    }
    catch (const std::exception &exception)
    {
        error = std::string("json:") + exception.what();
        return std::nullopt;
    }
    if (!root.is_object())
    {
        error = "not_object";
        return std::nullopt;
    }
    if (!root.contains("merges") && !root.contains("retires"))
    {
        error = "no_fields";
        return std::nullopt;
    }
    ConsolidationOutput output;
    if (const auto merges = root.find("merges"); merges != root.end() && merges->is_array())
    {
        for (const nlohmann::json &item : *merges)
        {
            if (!item.is_object())
                continue;
            if (output.merges.size() >= ConsolidationRules::kMaxMerges)
                break;
            ConsolidationMerge merge;
            if (const auto from = item.find("from"); from != item.end() && from->is_array())
                for (const nlohmann::json &id : *from)
                    if (const std::int64_t value = idOf(id); value > 0)
                        merge.from.push_back(value);
            merge.text = stringOf(item, "text");
            merge.searchText = stringOf(item, "search_text");
            merge.why = stringOf(item, "why");
            output.merges.push_back(std::move(merge));
        }
    }
    if (const auto retires = root.find("retires"); retires != root.end() && retires->is_array())
    {
        for (const nlohmann::json &item : *retires)
        {
            if (!item.is_object())
                continue;
            if (output.retires.size() >= ConsolidationRules::kMaxRetires)
                break;
            const auto id = item.find("id");
            const std::int64_t value = id != item.end() ? idOf(*id) : 0;
            if (value <= 0)
                continue;
            output.retires.push_back({value, stringOf(item, "why")});
        }
    }
    return output;
}
} // namespace affect
