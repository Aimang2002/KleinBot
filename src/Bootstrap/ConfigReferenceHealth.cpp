#include "ConfigReferenceHealth.h"

#include "../Configuration/ModelReferenceCheck.h"

#include <map>
#include <utility>

ConfigReferenceHealth::ConfigReferenceHealth(HealthReporter &reporter) : reporter_(reporter)
{
}

void ConfigReferenceHealth::poll(const SchemaConfig &config,
                                 const std::vector<std::string> &registeredModels)
{
    // 注册表为空：没有可对照的名字，跳过整轮（与启动检查同一口径）。
    // 记住的失败键保持不动：注册表恢复后如果还坏着，会重新报失败。
    if (registeredModels.empty())
        return;

    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, registeredModels);

    // 只有 Error 算坏；Warning（软引用）不算
    std::map<std::string, const ConfigDiagnostic *> errors;
    for (const ConfigDiagnostic &diagnostic : diagnostics)
    {
        if (diagnostic.severity == ConfigSeverity::Error)
            errors[diagnostic.path] = &diagnostic;
    }

    // 本周期的失败：逐键上报；记住它们
    for (const auto &entry : errors)
    {
        if (failingKeys_.find(entry.first) == failingKeys_.end() &&
            failingKeys_.size() >= kMaxTrackedKeys)
        {
            // 表满：丢掉一个旧键（下一轮如果还坏会再报一次失败，不会漏掉现状）
            failingKeys_.erase(failingKeys_.begin());
        }
        failingKeys_.insert(entry.first);

        HealthSignal signal;
        signal.sourceId = kSourceId;
        signal.subject = entry.first;
        signal.ok = false;
        signal.severity = HealthSeverity::NeedsAttention;
        signal.detail = entry.second->message;
        reporter_.report(std::move(signal));
    }

    // 上一轮报过失败、这一轮没有 Error 的键：报一次 ok（汇总器据此发“已恢复”）
    for (auto it = failingKeys_.begin(); it != failingKeys_.end();)
    {
        if (errors.find(*it) != errors.end())
        {
            ++it;
            continue;
        }
        HealthSignal signal;
        signal.sourceId = kSourceId;
        signal.subject = *it;
        signal.ok = true;
        reporter_.report(std::move(signal));
        it = failingKeys_.erase(it);
    }
}

std::size_t ConfigReferenceHealth::trackedFailureCount() const
{
    return failingKeys_.size();
}
