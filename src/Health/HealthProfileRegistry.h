#ifndef HEALTH_PROFILE_REGISTRY_H
#define HEALTH_PROFILE_REGISTRY_H

#include "HealthTypes.h"

#include <mutex>
#include <optional>
#include <string>
#include <vector>

// 健康敏感度档案注册表：上报来源在启动期注册自己的档案，之后只读。
// 与 OutreachSourceRegistry 同形：核心只按档案里的数值判断，不认识来源业务。
class HealthProfileRegistry
{
public:
    // 注册档案。id 为空或重复时返回 false（重复时记一条 WARNING）。
    bool registerProfile(HealthProfile profile);

    // 取一份档案副本；未注册返回 nullopt。
    std::optional<HealthProfile> find(const std::string &id) const;

    // 已注册档案的 id，按注册顺序（启动日志用）。
    std::vector<std::string> ids() const;

private:
    mutable std::mutex mutex_;
    std::vector<HealthProfile> profiles_;
};

#endif // HEALTH_PROFILE_REGISTRY_H
