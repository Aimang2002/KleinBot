#include "OneBotJoinedGroups.h"
#include "../../utils/JsonRead.h"

#include <chrono>
#include <utility>

OneBotJoinedGroups::OneBotJoinedGroups(OneBotApiChannel &api) : api(api)
{
}

std::optional<std::vector<JoinedGroup>> OneBotJoinedGroups::fetch()
{
    const OneBotApiResult result = api.call("get_group_list", nlohmann::json::object(),
                                            std::chrono::seconds(5));
    if (result.networkError || result.retcode != 0 || !result.data.is_array())
        return std::nullopt; // OneBot 未就绪/不支持

    std::vector<JoinedGroup> groups;
    for (const auto &item : result.data)
    {
        JoinedGroup group;
        group.groupId = json_read::valueOr(item, "group_id", 0ULL);
        if (group.groupId == 0)
            continue; // 没有群号或群号不是数字：认不出是哪个群
        group.name = json_read::valueOr(item, "group_name", "");
        group.memberCount = json_read::valueOr(item, "member_count", 0L);
        groups.push_back(std::move(group));
    }
    return groups;
}

std::string OneBotJoinedGroups::avatarUrl(std::uint64_t groupId) const
{
    // qlogo 群头像规则 URL（各实现端 get_group_list 不返回头像，构造是通行做法）。
    // 用 /100 而非 /640：面板展示尺寸只有 20~28px，640 原图约 9KB、100 约 1.6KB
    return "https://p.qlogo.cn/gh/" + std::to_string(groupId) + "/" +
           std::to_string(groupId) + "/100";
}
