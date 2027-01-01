#include "ModelUsageAction.h"

#include "ChatUsage.h"
#include "../Persistence/ModelUsageStore.h"
#include "../Port/ToolNames.h"
#include "../Port/UsageLabels.h"
#include "../UserSession/UserSessionService.h"
#include "../utils/LocalDate.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <optional>
#include <utility>
#include <vector>

namespace
{
// 与面板“用量”页的三档一致，都含今天
struct TimeRange
{
    const char *name;
    const char *words;
    int days;
};
constexpr TimeRange kTimeRanges[] = {
    {"today", "今天", 1},
    {"last_7_days", "最近 7 天", 7},
    {"last_30_days", "最近 30 天", 30},
};

// 结果只回灌模型、不结束工具轮：这是给她看的，回复由她自己说
ActionResult textResult(std::string text)
{
    return {std::move(text), {}, {}, false};
}

// 没给就是今天；给了但不在三档里返回空
const TimeRange *timeRangeOf(const nlohmann::json &arguments)
{
    const auto given = arguments.find("range");
    if (given == arguments.end() || given->is_null())
        return &kTimeRanges[0];
    for (const TimeRange &range : kTimeRanges)
        if (*given == range.name)
            return &range;
    return nullptr;
}

std::string minuteText(std::time_t at)
{
    const std::tm local = localTimeOf(at);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local);
    return buffer;
}

ModelUsageTotal sumOf(const std::vector<ModelUsageTotal> &totals)
{
    ModelUsageTotal sum;
    for (const ModelUsageTotal &total : totals)
    {
        sum.calls += total.calls;
        sum.input_tokens += total.input_tokens;
        sum.cached_input_tokens += total.cached_input_tokens;
        sum.output_tokens += total.output_tokens;
    }
    return sum;
}

// 命中率 = 命中 / 输入，一位小数，与面板相同。供应商没给用量时输入是 0，这时没有命中率可言，不能说成 0%
std::string hitRateText(const ModelUsageTotal &total)
{
    if (total.input_tokens == 0)
        return "没有记录";
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.1f%%",
                  static_cast<double>(total.cached_input_tokens) / static_cast<double>(total.input_tokens) * 100);
    return buffer;
}

std::string usageText(const std::optional<std::vector<ModelUsageTotal>> &totals)
{
    if (!totals)
        return "读不出来。";
    const ModelUsageTotal sum = sumOf(*totals);
    if (sum.calls == 0)
        return "没有记录。";
    return "请求 " + std::to_string(sum.calls) + " 次，输入 " + std::to_string(sum.input_tokens) +
           " token，其中命中缓存 " + std::to_string(sum.cached_input_tokens) + " token，输出 " +
           std::to_string(sum.output_tokens) + " token，命中率 " + hitRateText(sum) + "。";
}

// 这段会话里的后台工作（如记忆提取）也带着它的标识，只留对话的
void keepChatOnly(std::vector<ModelUsageTotal> &totals)
{
    const std::vector<std::string> labels = privateChatUsageLabels();
    totals.erase(std::remove_if(totals.begin(), totals.end(),
                                [&labels](const ModelUsageTotal &total)
                                { return std::find(labels.begin(), labels.end(), total.name) == labels.end(); }),
                 totals.end());
}

std::string overallText(const RecentChatUsage &recent, const TimeRange &range)
{
    const std::string dates =
        range.days == 1 ? recent.lastDate : recent.firstDate + " 至 " + recent.lastDate;
    return "全部会话，" + std::string(range.words) + "（" + dates + "）：\n私聊合计：" +
           usageText(recent.privateChat) + "\n群聊合计：" + usageText(recent.groupChat);
}
} // namespace

ModelUsageAction::ModelUsageAction(UserSessionService &session, ModelUsageStore *usage, WallClock clock)
    : session(session), usage(usage), clock(orSystemClock(std::move(clock)))
{
}

const ActionDescriptor &ModelUsageAction::descriptor() const
{
    static const ActionDescriptor value{
        KleinQueryModelUsageToolName,
        "查模型用量。对方问用了多少 token、缓存命中率多少时用。返回两部分：当前这段私聊从上次重置之后的用量；"
        "全部私聊、全部群聊在 range 这段时间里的合计。每部分有请求次数、输入 token、其中命中缓存的、输出 token、"
        "命中率。请求次数是调用模型的次数，一次回复可能不止一次。只算对话，不算后台调用。",
        {{"type", "object"},
         {"properties",
          {{"range",
            {{"type", "string"},
             {"enum", {"today", "last_7_days", "last_30_days"}},
             {"description", "全部会话的合计算哪段时间，都含今天；不填 = today。不影响当前这段私聊"}}}}}},
        true,
        true};
    return value;
}

ActionResult ModelUsageAction::execute(const nlohmann::json &arguments, const ActionContext &context)
{
    if (usage == nullptr)
        return failedActionResult("用量统计没有接上，查不了。");
    if (!arguments.is_object())
        return failedActionResult("错误：参数必须是对象。");
    const TimeRange *range = timeRangeOf(arguments);
    if (range == nullptr)
        return failedActionResult("错误：range 只能是 today、last_7_days 或 last_30_days。");

    const std::int64_t now = clock();
    return textResult(currentConversationText(context, now) + "\n" +
                      overallText(recentChatUsage(*usage, static_cast<std::time_t>(now), range->days), *range) +
                      "\n以上只算对话，记忆提取、判定这类后台调用没算在内。");
}

// 一次模型请求结束时才记账：决定来查用量的那次请求已经记上了，接下来写回答的这次还没有，不在数里
std::string ModelUsageAction::currentConversationText(const ActionContext &context, std::int64_t now) const
{
    const std::optional<std::time_t> start = session.contextStartTime(context.user_id);
    if (!start || context.conversation_id.empty())
        return "当前这段私聊：不知道从什么时候开始的，没法统计。";

    std::string heading = "当前这段私聊，从 " + minuteText(*start) + " 开始";
    const std::int64_t keptSince = now - ModelUsageStore::kCallKeepSeconds;
    if (*start < keptSince)
        heading += "，但逐次记录只留 " + std::to_string(ModelUsageStore::kCallKeepSeconds / (24 * 3600)) +
                   " 天，更早的不在内，只统计了最近这些天";

    // 止点不含在内，加一秒才算得上这一秒里刚记下的
    std::optional<std::vector<ModelUsageTotal>> totals = usage->conversationTotals(
        context.conversation_id, std::max<std::int64_t>(*start, keptSince), now + 1);
    if (totals)
        keepChatOnly(*totals);
    return heading + "：" + usageText(totals);
}
