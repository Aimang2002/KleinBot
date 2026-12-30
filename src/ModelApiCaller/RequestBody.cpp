#include "RequestBody.h"

#include "../Log/Log.h"
#include "../utils/Encoding.h"
#include "../utils/JsonRead.h"

#include <map>

namespace
{
int brokenTexts(const nlohmann::json &node)
{
    if (node.is_string())
        return utils::isValidUtf8(node.get_ref<const std::string &>()) ? 0 : 1;
    int count = 0;
    if (node.is_structured())
        for (const nlohmann::json &child : node)
            count += brokenTexts(child);
    return count;
}

// 哪一类内容、几处，不写原文
std::string brokenPlaces(const nlohmann::json &payload)
{
    std::map<std::string, int> counts;
    for (const auto &[key, value] : payload.items())
    {
        if (key != "messages")
        {
            counts[key] += brokenTexts(value);
            continue;
        }
        for (const nlohmann::json &message : value)
            counts[utils::toValidUtf8(json_read::valueOr(message, "role", "?")) + " 消息"] +=
                brokenTexts(message);
    }

    std::string places;
    for (const auto &[place, count] : counts)
        if (count > 0)
            places += (places.empty() ? "" : "、") + place + " " + std::to_string(count) + " 处";
    return places;
}
} // namespace

std::string request_body::serialize(const nlohmann::json &payload)
{
    try
    {
        return payload.dump();
    }
    catch (const nlohmann::json::type_error &) // dump 只在遇到不合法的 UTF-8 时抛
    {
        LOG_WARNING("模型请求里有不合法的 UTF-8，已换成替换符：" + brokenPlaces(payload));
        return payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }
}
