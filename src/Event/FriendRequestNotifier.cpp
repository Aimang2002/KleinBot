#include "FriendRequestNotifier.h"

#include "../Log/Log.h"
#include "../Network/OneBotApiChannel.h"
#include "../utils/JsonRead.h"

#include <utility>

FriendRequestNotifier::FriendRequestNotifier(OneBotApiChannel &api, Notify notify,
                                             std::uint64_t managerId)
    : api_(api), notify_(std::move(notify)), managerId_(managerId)
{
}

void FriendRequestNotifier::handle(const InboundMessage &event)
{
    if (managerId_ == 0)
    {
        LOG_INFO("收到好友申请：user_id=" + std::to_string(event.user_id) +
                 "，未配置管理员，无法通报");
        return;
    }
    if (!notify_)
        return;

    // 申请人昵称尽力而为：查询失败省略，不影响通报主链路
    std::string nickname;
    nlohmann::json probe;
    probe["user_id"] = event.user_id;
    const OneBotApiResult info = api_.call("get_stranger_info", std::move(probe),
                                           std::chrono::seconds(3));
    if (!info.networkError && info.retcode == 0)
        nickname = json_read::valueOr(info.data, "nickname", "");

    std::string text = "收到好友申请：QQ " + std::to_string(event.user_id) +
                       (nickname.empty() ? "" : "（" + nickname + "）") +
                       "，验证语：" + (event.comment.empty() ? "（无）" : event.comment) +
                       "，处理令牌：" + event.flag +
                       "。自动处理将在后续版本提供，请手动处理。";
    // 如实说“交给出口”：实际发不发、发几条由出口的去重与限额决定
    LOG_INFO("好友申请已交给主动消息出口：user_id=" + std::to_string(event.user_id) +
             "，flag=" + event.flag);
    // 同一 flag 一小时内只通报一次由出口的来源声明负责（topic = flag）
    notify_(event.flag, text);
}
