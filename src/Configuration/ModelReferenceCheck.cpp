#include "ModelReferenceCheck.h"

#include <algorithm>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
using ModelNameSet = std::unordered_set<std::string>;

bool isRegistered(const ModelNameSet &registered, const std::string &modelName)
{
    return modelName.empty() || registered.count(modelName) != 0;
}

// 硬引用缺模型时，它是怎么缺的：决定 Error/Warning 与措辞
enum class HardReferenceOrigin
{
    NoBaseline,    // 启动/热重载：没有“保存”这个动作，缺模型就是错
    RemovedBySave, // 保存注册表：保存前在表里、保存后没有
    ChangedBySave, // 保存配置：这个键被改成未注册的名字（含从空到有）
    AlreadyBroken  // 保存前就已失效（配置没动这个键 / 注册表里原本就没有）
};

// changed：这次保存是否动了这一项（保存配置比同一个键的旧值，保存注册表看保存前的名字集合）
HardReferenceOrigin originOf(bool changed, const ModelReferenceBaseline &baseline)
{
    if (baseline.registeredModels != nullptr)
        return changed ? HardReferenceOrigin::RemovedBySave
                       : HardReferenceOrigin::AlreadyBroken;
    if (baseline.config != nullptr)
        return changed ? HardReferenceOrigin::ChangedBySave
                       : HardReferenceOrigin::AlreadyBroken;
    return HardReferenceOrigin::NoBaseline;
}

void addHardReference(std::vector<ConfigDiagnostic> &diagnostics,
                      const ModelNameSet &registered,
                      const ModelReferenceBaseline &baseline, const char *path,
                      const std::string &modelName, bool changed,
                      const std::string &consequence)
{
    if (isRegistered(registered, modelName))
        return;

    const HardReferenceOrigin origin = originOf(changed, baseline);
    std::string message = std::string(path) + " 引用的模型 " + modelName;
    if (origin == HardReferenceOrigin::AlreadyBroken)
    {
        // 旧的故障不挡住修复：提示照常给出，但不拒绝保存
        message += " 在本次保存前就已失效，本次保存没有修复它：" + consequence +
                   "。改法：先把可用模型加进注册表（保存后即可用），再到配置页把 " +
                   path + " 改成它";
        diagnostics.push_back({ConfigSeverity::Warning, ConfigErrorCategory::Dependency,
                               path, std::move(message), true});
        return;
    }
    switch (origin)
    {
    case HardReferenceOrigin::RemovedBySave:
        message += " 不在保存后的注册表中（本次保存把它删掉了）：" + consequence;
        break;
    case HardReferenceOrigin::ChangedBySave:
        message += " 不在注册表中（本次保存改动了它）：" + consequence;
        break;
    default:
        message += " 不在注册表中：" + consequence;
        break;
    }
    message += std::string("。请把 ") + path + " 改成注册表里的模型，或把这个模型加回注册表";
    diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Dependency,
                           path, std::move(message), true});
}

void addSoftReference(std::vector<ConfigDiagnostic> &diagnostics,
                      const ModelNameSet &registered, const char *path,
                      const std::string &modelName, std::string message)
{
    if (isRegistered(registered, modelName))
        return;
    diagnostics.push_back({ConfigSeverity::Warning, ConfigErrorCategory::Dependency,
                           path, std::move(message), true});
}

std::vector<ConfigDiagnostic> checkReferences(const SchemaConfig &config,
                                              const ModelNameSet &registered,
                                              const ModelReferenceBaseline &baseline)
{
    std::vector<ConfigDiagnostic> diagnostics;
    const SchemaConfig *previous = baseline.config;

    // 保存注册表时“变了”= 保存前这个名字还在表里；保存配置时 = 旧值与新值不同
    const bool defaultModelChanged =
        baseline.registeredModels != nullptr
            ? std::find(baseline.registeredModels->begin(),
                        baseline.registeredModels->end(),
                        config.chat.defaultModel) != baseline.registeredModels->end()
            : previous != nullptr &&
                  previous->chat.defaultModel != config.chat.defaultModel;
    addHardReference(
        diagnostics, registered, baseline, "chat.default_model", config.chat.defaultModel,
        defaultModelChanged,
        "没手动选过模型的用户都会收到“当前模型未注册”，后台杂务也会失败");

    // 没写 memory.model 时加载阶段把它填成 chat.default_model；同名时由上面那条
    // 硬引用报一次即可，不再按软引用重复报同一个名字。用到它的有两处：长期记忆
    // （memory.enabled）与回想（经同一条模型顺序，是否运行看 affect.enabled），
    // 两个都关着才不查
    if ((config.memory.enabled || config.affect.enabled) &&
        config.memory.model != config.chat.defaultModel)
    {
        addSoftReference(
            diagnostics, registered, "memory.model", config.memory.model,
            "memory.model 引用的模型 " + config.memory.model +
                " 不在注册表中：长期记忆提取与回想会跳过它，改用 chat.default_model"
                "（默认模型也不可用时再改用 models.worker）。"
                "请把 memory.model 改成注册表里的模型，或把这个模型加回注册表");
    }

    // judge 只在 affect 打开且策略选 judge 时才调用；空串与 baseline 策略都不使用它，
    // 与组合根解析调用目标的条件一致
    if (config.affect.enabled && config.affect.policy == "judge")
    {
        addSoftReference(
            diagnostics, registered, "affect.judge_model", config.affect.judgeModel,
            "affect.judge_model 引用的模型 " + config.affect.judgeModel +
                " 不在注册表中：启用 judge 时会改用 models.worker（worker 也没配置时改用默认对话模型），"
                "决策记录里的模型名会记成实际使用的那个。请把 affect.judge_model 改成注册表里的模型"
                "（留空即使用 models.worker），或把这个模型加回注册表");
    }

    // 三个专用端点只填模型名时走注册表解析；显式填了 endpoint 的直连旧形态不看注册表
    if (config.models.worker.endpoint.empty())
    {
        addSoftReference(
            diagnostics, registered, "models.worker.model", config.models.worker.model,
            "models.worker.model 引用的模型 " + config.models.worker.model +
                " 不在注册表中：上下文摘要、群聊压缩等后台杂务会改用 chat.default_model，"
                "judge 也会跳过它。请把 models.worker.model 改成注册表里的模型，"
                "或把这个模型加回注册表");
    }

    // 专用端点的“变了”：模型名变了，或从直连形态（有 endpoint）改成注册表形态
    // （endpoint 清空）——后者同样让原来能用的功能改看注册表。
    // old 为空（没有保存前参照）时返回 false；不能在外面先解引用再判空
    const auto endpointChanged = [](const ModelEndpointSchema &current,
                                    const ModelEndpointSchema *old)
    {
        if (old == nullptr)
            return false;
        return old->model != current.model ||
               (!old->endpoint.empty() && current.endpoint.empty());
    };
    const bool visionChanged =
        baseline.registeredModels != nullptr
            ? std::find(baseline.registeredModels->begin(),
                        baseline.registeredModels->end(),
                        config.models.vision.model) != baseline.registeredModels->end()
            : endpointChanged(config.models.vision,
                              previous != nullptr ? &previous->models.vision : nullptr);
    const bool drawingChanged =
        baseline.registeredModels != nullptr
            ? std::find(baseline.registeredModels->begin(),
                        baseline.registeredModels->end(),
                        config.models.drawing.model) != baseline.registeredModels->end()
            : endpointChanged(config.models.drawing,
                              previous != nullptr ? &previous->models.drawing : nullptr);

    if (config.models.vision.endpoint.empty())
    {
        addHardReference(
            diagnostics, registered, baseline, "models.vision.model",
            config.models.vision.model, visionChanged,
            "看图与群图瞥视没有可用的模型，相关功能会不可用"
            "（直接填写 endpoint 与 api_key 的直连形态不受注册表限制）");
    }

    if (config.models.drawing.endpoint.empty())
    {
        addHardReference(
            diagnostics, registered, baseline, "models.drawing.model",
            config.models.drawing.model, drawingChanged,
            "生图没有可用的模型，相关功能会不可用"
            "（直接填写 endpoint 与 api_key 的直连形态不受注册表限制）");
    }

    return diagnostics;
}
}

std::vector<ConfigDiagnostic> checkModelReferences(
    const SchemaConfig &config, const std::vector<std::string> &registeredModels,
    const ModelReferenceBaseline &baseline)
{
    const ModelNameSet registered(registeredModels.begin(), registeredModels.end());
    return checkReferences(config, registered, baseline);
}
