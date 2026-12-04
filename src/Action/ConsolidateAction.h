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
// 部署者在管理员私聊里让她把记下的认识整理一遍，她觉得是在叫她整理就调它；工具只是往回想服务的队列里
// 排一次整理，整理在后台线程上跑（和回想共用那一条），结果之后用 review_guidance 翻看。整理没有自动调度：
// 什么时候理由部署者定。回复如实区分：这次排上了、已经有一次排着或正在进行、整理用不了。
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
