#ifndef FRIEND_REQUEST_NOTIFIER_H
#define FRIEND_REQUEST_NOTIFIER_H

#include "../Application/EventRouter.h"

#include <cstdint>
#include <functional>
#include <string>

class OneBotApiChannel;

// 好友申请通知（T6）：转告管理员（QQ 号、验证语、flag），绝不代为处理
// ——set_friend_add_request 属 v2.4.4，本版本只做观察与通报。
//
// 投递走注入的 Notify（组合根接到主动消息出口）：这里的 flag 就是出口的去重键
// （topic），同一 flag 的冷却由出口按来源声明的 cooldownSeconds 管，本类不再自己
// 记一份 seen_——两处各记一份迟早会漂。Notify 只收“主题 + 文字”，收件人、去重、
// 合并、限额都由出口决定。
// 附带 echo 地基的首个 get_* 实战：get_stranger_info 取申请人昵称，失败则省略
class FriendRequestNotifier : public EventHandler
{
public:
    // 这个功能在主动消息出口注册的来源 id（组合根注册与投递都用它）
    static constexpr const char *kOutreachSourceId = "friend_request";

    // 投递一条通报：topic 是去重键，text 是最终文字
    using Notify = std::function<void(const std::string &topic, const std::string &text)>;

    FriendRequestNotifier(OneBotApiChannel &api, Notify notify, std::uint64_t managerId);

    void handle(const InboundMessage &event) override;

private:
    OneBotApiChannel &api_;
    Notify notify_;
    std::uint64_t managerId_;
};

#endif // FRIEND_REQUEST_NOTIFIER_H
