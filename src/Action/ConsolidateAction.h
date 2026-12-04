#ifndef CONSOLIDATE_ACTION_H
#define CONSOLIDATE_ACTION_H

#include "Action.h"
#include "../Affect/AffectOptions.h"
#include "../utils/Live.h"

namespace affect
{
class ReflectionService;
}

// 手动整理（经历层 S5，ADR-041）：tidy_guidance。
// 部署者在管理员私聊里让她把记下的认识整理一遍，她觉得是在叫她整理就调它。整理没有自动调度，分几步
//（参数 step）：propose 出方案（后台线程，和回想共用那一条，账本不动）→ show 把方案原样发给部署者
//（terminal，不经她转述）→ apply 执行 / discard 作废；执行过的那一次可以 undo 撤回。
// apply 的护栏在回想服务里，不靠她自觉：方案没给部署者看过、或就是给他看的那一轮，一律不执行。
// 与账本工具同一开放规则：只在管理员私聊里出现（managerPrivateOnly + requires_admin），affect.enabled
// 当前为假时不可用。描述只写机制。回复是给模型看的短句，由她自己用自己的话说
class ConsolidateAction : public Action
{
public:
    explicit ConsolidateAction(const Live<AffectOptions> &options);

    // 回想服务由组合根在接线后 bind（它构造得比工具表晚）；未 bind 时工具不可用
    void bind(affect::ReflectionService *service) { this->service = service; }

    const ActionDescriptor &descriptor() const override;
    bool available() const override;
    bool managerPrivateOnly() const override { return true; }
    ActionResult execute(const nlohmann::json &arguments, const ActionContext &context) override;

private:
    const Live<AffectOptions> &options;
    affect::ReflectionService *service = nullptr;
};

#endif // CONSOLIDATE_ACTION_H
