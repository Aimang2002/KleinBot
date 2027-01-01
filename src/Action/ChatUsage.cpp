#include "ChatUsage.h"

#include "../Port/UsageLabels.h"
#include "../utils/LocalDate.h"

RecentChatUsage recentChatUsage(ModelUsageStore &store, std::time_t now, int days)
{
    RecentChatUsage usage;
    usage.firstDate = localDateBefore(now, days - 1);
    usage.lastDate = localDateBefore(now, 0);
    usage.privateChat = store.totalsByDate(usage.firstDate, usage.lastDate, privateChatUsageLabels());
    usage.groupChat = store.totalsByDate(usage.firstDate, usage.lastDate, groupChatUsageLabels());
    return usage;
}
