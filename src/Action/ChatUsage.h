#ifndef CHAT_USAGE_H
#define CHAT_USAGE_H

#include "../Persistence/ModelUsageStore.h"

#include <ctime>
#include <optional>
#include <string>
#include <vector>

// 最近几天全部私聊、全部群聊每天的用量。只算对话，不算后台工作（名单见 Port/UsageLabels.h）。
// 网页面板与 query_model_usage 工具都从这里取，两边的数才对得上
struct RecentChatUsage
{
    std::string firstDate; // YYYY-MM-DD，首尾两天都算在内
    std::string lastDate;
    // 每天一条，没有记录的日子不在里面；nullopt = 没读出来
    std::optional<std::vector<ModelUsageTotal>> privateChat;
    std::optional<std::vector<ModelUsageTotal>> groupChat;
};

// 到 now 那天为止的 days 天，含那一天
RecentChatUsage recentChatUsage(ModelUsageStore &store, std::time_t now, int days);

#endif // CHAT_USAGE_H
