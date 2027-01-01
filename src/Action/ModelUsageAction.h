#ifndef MODEL_USAGE_ACTION_H
#define MODEL_USAGE_ACTION_H

#include "Action.h"
#include "../utils/WallClock.h"

#include <cstdint>
#include <string>

class ModelUsageStore;
class UserSessionService;

// 查模型用量（query_model_usage）：当前这段私聊用了多少，以及全部私聊、全部群聊的合计。
// 只在管理员私聊里开放，requires_admin 再挡一道。问的是哪段会话由代码从 ActionContext 取，
// 参数里只有时间范围：模型填什么都看不到别的会话。结果是给模型看的短文本，由她自己转述
class ModelUsageAction : public Action
{
public:
    // usage 可空：没接上统计库时工具不出现。clock 空 = 系统时钟
    ModelUsageAction(UserSessionService &session, ModelUsageStore *usage, WallClock clock = {});

    const ActionDescriptor &descriptor() const override;
    bool available() const override { return usage != nullptr; }
    bool managerPrivateOnly() const override { return true; }
    ActionResult execute(const nlohmann::json &arguments, const ActionContext &context) override;

private:
    std::string currentConversationText(const ActionContext &context, std::int64_t now) const;

    UserSessionService &session;
    ModelUsageStore *const usage;
    const WallClock clock;
};

#endif // MODEL_USAGE_ACTION_H
