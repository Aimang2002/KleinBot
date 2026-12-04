#include "ConsolidateAction.h"

#include "../Perception/ReflectionService.h"

#include <string>

namespace
{
// 结果只回灌模型、不结束工具轮（terminal=false）：短句是给她看的，回复由她自己说
ActionResult textResult(std::string text)
{
    return {std::move(text), {}, {}, false};
}
} // namespace

ConsolidateAction::ConsolidateAction(const Live<AffectOptions> &options) : options(options) {}

const ActionDescriptor &ConsolidateAction::descriptor() const
{
    static const ActionDescriptor value{
        "tidy_guidance",
        "让你现在把自己记下的认识整理一遍：说的是同一件事的几条合成一条；早先写的、还挂在某个群上或没写成"
        "“当…时，我…”的做法，改写成对哪里都算的一条；改写不成一个做法的放下。部署者教你的，和关于某个群、"
        "某个人的条目不动。整理不会自动进行，部署者让你整理时用这个。整理在后台进行，这个工具只是安排上，"
        "结果之后用 review_guidance 翻看；被并掉和放下的条目记录都留着。没有参数。",
        {{"type", "object"}, {"properties", nlohmann::json::object()}},
        true,
        true};
    return value;
}

bool ConsolidateAction::available() const
{
    return service != nullptr && options.get()->enabled;
}

ActionResult ConsolidateAction::execute(const nlohmann::json &, const ActionContext &)
{
    if (service == nullptr || !options.get()->enabled)
        return textResult("功能未开启");
    const affect::ConsolidationRequest request = service->requestConsolidation();
    if (request.unavailable)
        return textResult("整理眼下用不了，这次没安排。");
    if (request.busy)
        return textResult("已经有一次整理排着或正在进行，不用再安排；结果之后用 review_guidance 翻看。");
    return textResult("安排了一次整理，在后台进行；结果之后用 review_guidance 翻看。");
}
