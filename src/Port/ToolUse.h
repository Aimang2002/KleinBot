#ifndef TOOL_USE_H
#define TOOL_USE_H

/*
 * 一次回应里她用了哪些工具（#5）：按先后，调一次记一条，同一个工具连着调几次就是几条。
 * 只有名字和结果。参数与返回的内容可能带着私聊和网页原文，所以这里没有放它们的地方，不要加。
 *
 * 工具循环填（Application/ToolLoop），随执行记录存成 tools_json。
 */
#include "../../Library/nlohmann/json.hpp"

#include <optional>
#include <string>
#include <vector>

enum class ToolUseResult
{
    Ok,         // 办成了；查了但没查到也算
    Failed,     // 没办成
    Denied,     // 说话的人没有权限
    NotOffered, // 有这个工具，这一轮没给她用
    Cancelled,  // 程序正在停止，做到一半
};

struct ToolUse
{
    std::string name;
    ToolUseResult result = ToolUseResult::Ok;
};

inline std::string wordOf(ToolUseResult result)
{
    switch (result)
    {
    case ToolUseResult::Ok:
        return "ok";
    case ToolUseResult::Failed:
        return "failed";
    case ToolUseResult::Denied:
        return "denied";
    case ToolUseResult::NotOffered:
        return "not_offered";
    case ToolUseResult::Cancelled:
        return "cancelled";
    }
    return {};
}

inline std::optional<ToolUseResult> toolUseResultFrom(const std::string &word)
{
    for (const ToolUseResult result : {ToolUseResult::Ok, ToolUseResult::Failed, ToolUseResult::Denied,
                                       ToolUseResult::NotOffered, ToolUseResult::Cancelled})
        if (wordOf(result) == word)
            return result;
    return std::nullopt;
}

// [{"name":"…","result":"ok"},…]；一个都没用是 "[]"
inline std::string toolsJson(const std::vector<ToolUse> &uses)
{
    nlohmann::json out = nlohmann::json::array();
    for (const ToolUse &use : uses)
        out.push_back({{"name", use.name}, {"result", wordOf(use.result)}});
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// toolsJson 的反向。有一处读不懂就整份当作不知道：少报一个会被当成没用过
inline std::optional<std::vector<ToolUse>> toolsFromJson(const std::string &text)
{
    const nlohmann::json in = nlohmann::json::parse(text, nullptr, false);
    if (!in.is_array())
        return std::nullopt;
    std::vector<ToolUse> uses;
    for (const nlohmann::json &item : in)
    {
        if (!item.is_object() || !item.contains("name") || !item["name"].is_string() || !item.contains("result") ||
            !item["result"].is_string())
            return std::nullopt;
        const std::optional<ToolUseResult> result = toolUseResultFrom(item["result"].get<std::string>());
        if (!result)
            return std::nullopt;
        uses.push_back({item["name"].get<std::string>(), *result});
    }
    return uses;
}

#endif // TOOL_USE_H
