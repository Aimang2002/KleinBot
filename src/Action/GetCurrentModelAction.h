#ifndef GET_CURRENT_MODEL_ACTION_H
#define GET_CURRENT_MODEL_ACTION_H

#include "Action.h"
#include "GuidanceOrder.h"
#include "../Port/ToolNames.h"
#include <functional>

class GetCurrentModelAction : public Action
{
public:
    explicit GetCurrentModelAction(std::function<std::string(uint64_t)> getter)
        : getter(std::move(getter)) {}

    const ActionDescriptor &descriptor() const override
    {
        static const ActionDescriptor value{
            KleinGetCurrentModelToolName,
            "查询当前用户正在使用的聊天模型。用户询问当前模型、正在使用哪个模型时调用。",
            {{"type", "object"}, {"properties", nlohmann::json::object()}},
            true,
            false};
        return value;
    }

    std::string usageGuidance(GuidanceScene scene, const GuidanceContext &) const override
    {
        return scene == GuidanceScene::Conversation ? "当用户询问当前模型时调用 get_current_model；" : "";
    }
    std::optional<GuidancePlace> guidancePlace(GuidanceScene scene) const override
    {
        return placeInConversation(scene, conversation_order::kGetCurrentModel);
    }

    ActionResult execute(const nlohmann::json &, const ActionContext &context) override
    {
        // 对话里报这次实际用的：它不一定是说话人自己选的那个。命令没有“这次回复”，报他选的
        const std::string model = context.model_name.empty() ? getter(context.user_id) : context.model_name;
        return {"当前模型：" + model, {}, {}, true};
    }

private:
    std::function<std::string(uint64_t)> getter;
};

#endif // GET_CURRENT_MODEL_ACTION_H
