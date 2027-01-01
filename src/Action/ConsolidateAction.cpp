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
        "整理你自己记下的认识：说的是同一件事的几条合成一条；早先写的、还挂在某个群上或没写成“当…时，我…”的"
        "做法，改写成对哪里都算的一条；改写不成一个做法的放下。部署者教你的，和关于某个群、某个人的条目不动。"
        "整理不会自动进行，分几步，由参数 step 选：\n"
        "- propose（不填就是它）：出一份整理方案。在后台进行，账本不动。\n"
        "- show：把现在的方案原样发给部署者看（这一步的结果直接发出去，不用你转述）。\n"
        "- apply：执行方案，写进账本。只有方案已经给部署者看过、并且他看完之后回了话，才能执行；"
        "同一轮里 show 完接着 apply 会被挡下。\n"
        "- discard：方案作废，账本不动。\n"
        "- undo：把上一次执行的整理撤回，被并掉、放下的条目恢复原样。只能撤最近一次。\n"
        "被并掉和放下的条目记录都留着。",
        {{"type", "object"},
         {"properties",
          {{"step",
            {{"type", "string"},
             {"enum", {"propose", "show", "apply", "discard", "undo"}},
             {"description", "做哪一步；不填 = propose"}}}}}},
        true,
        true};
    return value;
}

bool ConsolidateAction::available() const
{
    return service != nullptr && options.get()->enabled;
}

ActionResult ConsolidateAction::execute(const nlohmann::json &raw, const ActionContext &context)
{
    if (service == nullptr || !options.get()->enabled)
        return failedActionResult("功能未开启");
    std::string step = "propose";
    if (raw.is_object())
        if (const auto it = raw.find("step"); it != raw.end() && it->is_string() && !it->get<std::string>().empty())
            step = it->get<std::string>();

    if (step == "propose")
    {
        const affect::ConsolidationRequest request = service->requestConsolidation();
        if (request.unavailable)
            return failedActionResult("整理眼下用不了，这次没安排。");
        if (request.busy)
            return textResult("已经有一次整理在出方案，不用再安排；出来之后用 show 给部署者看。");
        return textResult("安排了一次整理，正在后台出方案，账本没有动；出来之后用 show 给部署者看。");
    }
    if (step == "show")
    {
        const affect::ProposalView view = service->showProposal(context.user_message_id);
        switch (view.state)
        {
        case affect::ProposalView::State::Ready:
            // 原样发给部署者（terminal）：方案是什么样他看到的就是什么样，不经她转述
            return {view.text, {}, {}, true};
        case affect::ProposalView::State::Running:
            return textResult("方案还在出，等一会儿再看。");
        case affect::ProposalView::State::Failed:
            return textResult("上一次没出成方案：" + view.text + "。可以再出一次。");
        case affect::ProposalView::State::None:
            break;
        }
        return textResult("现在没有整理方案。");
    }
    if (step == "apply")
    {
        const affect::ConsolidationReport report = service->applyProposal(context.user_message_id);
        if (report.skipped == "没有整理方案")
            return failedActionResult("现在没有整理方案，没有执行。");
        if (report.skipped == "方案还没给部署者看过")
            return failedActionResult("方案还没给部署者看过，先用 show 给他看。这次没有执行。");
        if (report.skipped == "方案是这一轮才给部署者看的")
            return failedActionResult("方案是这一轮才给部署者看的，要等他看过、回了话才能执行。这次没有执行。");
        if (!report.skipped.empty())
            return failedActionResult("没有执行：" + report.skipped + "。");
        return textResult("执行了：合并或改写出 " + std::to_string(report.merged) + " 条，放下旧的 " +
                          std::to_string(report.retired) + " 条，没收 " + std::to_string(report.rejected) + " 处。");
    }
    if (step == "discard")
        return textResult(service->discardProposal() ? "方案作废了，账本没有动。" : "现在没有整理方案。");
    if (step == "undo")
    {
        const affect::ConsolidationUndo undo = service->undoLastConsolidation();
        if (!undo.found)
            return failedActionResult("没有可以撤回的整理。");
        return textResult("上一次整理撤回了，" + std::to_string(undo.changed) + " 条恢复成整理之前的样子。");
    }
    return failedActionResult("step 只能是 propose / show / apply / discard / undo。");
}
